/*
 * ntsync-android-bionic - wait engine.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Structure, mirroring the kernel's ntsync_wait_any / ntsync_wait_all:
 *
 *   1. Fast path: validate every handle and try to acquire with lock-free
 *      CAS. A wait on an already-signaled object costs no syscall and no
 *      lock, which is the common case for a frame-pacing wait and for any
 *      mutex that is not contended.
 *   2. Blocking path, in a loop:
 *        take the region lock
 *        re-validate handles (a close may have raced the fast path)
 *        allocate nodes on first block, register one per object
 *        SeqCst fence: make the registration visible before re-checking
 *        re-attempt the acquire under the lock
 *        compute the remaining timeout, sample the head seq, drop the lock
 *        optional bounded spin, optional deadline spin tail
 *        FUTEX_WAIT on the head node's seq
 *        detach whatever is still registered and loop
 *
 * The ordering in step 2 is the whole correctness argument and it is easy
 * to get backwards. Signalers do: CAS the object state, *then* walk the
 * waiter list. A waiter must therefore register *before* it checks the
 * state. Check-then-register would let a signal land in the window between
 * the check and the registration and be lost forever. Register-then-check
 * cannot: a signal that landed before the check is observed by it, and one
 * that lands after finds the node on the list, because registration and
 * wake walks are mutually exclusive under the region lock.
 *
 * The SeqCst fence is not decorative either. Registration writes are
 * plain stores under the lock, but the signaler reads waiter_head *without*
 * the lock (that is the point of the lock-free fast check). An Acquire load
 * on the waiter side does not stop the registration stores from sitting in
 * the store buffer past the state load (StoreLoad reordering), so the
 * signaler's CAS-then-read could still see NIL. The fence orders the two.
 */
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ntsync_internal.h"

/* Absolute deadline on the clock the wait uses. */
typedef struct deadline {
    bool set;
    uint64_t at_ns;
    int clock_id;
} deadline;

static uint64_t clock_now(int clock_id)
{
    return ntsync_now_ns(clock_id);
}

static int64_t remaining_ns(const deadline *dl)
{
    if (!dl->set) {
        return -1;
    }
    uint64_t now = clock_now(dl->clock_id);
    if (now >= dl->at_ns) {
        return 0;
    }
    return (int64_t)(dl->at_ns - now);
}

static int futex_wait_seq(uint32_t *addr, uint32_t expected, int64_t timeout_ns)
{
    struct timespec ts;
    struct timespec *tsp = NULL;

    if (timeout_ns >= 0) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000LL);
        ts.tv_nsec = (long)(timeout_ns % 1000000000LL);
        tsp = &ts;
    }
    long ret = syscall(SYS_futex, addr, FUTEX_WAIT, expected, tsp, NULL, 0);
    if (ret == 0) {
        return 0;
    }
    return errno;
}

/* Fixed-capacity stack set of node indices: one per object plus the alert
 * node. Replaces a per-wait heap allocation, so a wait never calls malloc. */
typedef struct node_set {
    uint32_t idx[NTSYNC_MAX_WAIT_COUNT + 1];
    uint32_t len;
} node_set;

static void nodes_cleanup(ntsync_region *r, node_set *set)
{
    for (uint32_t i = 0; i < set->len; i++) {
        ntsync_node_detach(r, set->idx[i]);
    }
    for (uint32_t i = 0; i < set->len; i++) {
        ntsync_node_free(r, set->idx[i]);
    }
    set->len = 0;
}

/*
 * Try to satisfy the wait right now. Returns true and fills *out when the
 * wait is done; false means "not satisfiable at this instant". Handles must
 * have been validated by the caller.
 *
 * nodes_idx (NIL entry or NULL array = "not registered") carries the
 * waiter's own node per object: a pulse delivered to this waiter is an
 * acquire of that event, and the mark is consumed here. A caller in the
 * unregistered fast pass passes NULL and simply cannot see pulses that
 * landed before it joined the queue - exactly the kernel's rule, where a
 * pulse wakes the waiters that were queued at pulse time and nothing else.
 */
static bool waiter_pulsed(ntsync_region *r, const uint32_t *nodes_idx, uint32_t i, bool consume)
{
    if (nodes_idx == NULL || nodes_idx[i] == NIL) {
        return false;
    }
    ntsync_node *n = ntsync_node_at(r, nodes_idx[i]);
    if (!n->pulse) {
        return false;
    }
    if (consume) {
        n->pulse = 0;
    }
    return true;
}

static bool try_satisfy(ntsync_region *r, const uint32_t *handles, uint32_t count,
                        uint32_t owner, bool all, bool locked,
                        const uint32_t *nodes_idx, ntsync_wait_result *out)
{
    if (!all) {
        for (uint32_t i = 0; i < count; i++) {
            ntsync_slot *slot = ntsync_slot_at(r, handles[i] & INDEX_MASK);
            if (slot->obj_type == TYPE_EVENT &&
                waiter_pulsed(r, nodes_idx, i, true)) {
                out->kind = NTSYNC_WAIT_SIGNALED;
                out->index = i;
                out->owner_dead = false;
                return true;
            }
            bool dead = false;
            if (ntsync_try_acquire(slot, owner, &dead)) {
                out->kind = NTSYNC_WAIT_SIGNALED;
                out->index = i;
                out->owner_dead = dead;
                return true;
            }
        }
        return false;
    }

    /* WAIT_ALL: acquire one by one and roll back if any object is busy.
     * This is not the kernel's single atomic commit under wait_all_lock;
     * the rollback is what makes it equivalent from the caller's side,
     * because a waiter only ever observes either all objects taken by it
     * or none of them. */
    uint32_t acquired_index[NTSYNC_MAX_WAIT_COUNT];
    bool acquired_dead[NTSYNC_MAX_WAIT_COUNT];
    bool acquired_pulse[NTSYNC_MAX_WAIT_COUNT];
    uint32_t n_acquired = 0;
    bool owner_dead = false;

    for (uint32_t i = 0; i < count; i++) {
        ntsync_slot *slot = ntsync_slot_at(r, handles[i] & INDEX_MASK);
        bool pulsed = slot->obj_type == TYPE_EVENT &&
                      waiter_pulsed(r, nodes_idx, i, true);
        bool dead = false;
        if (pulsed || ntsync_try_acquire(slot, owner, &dead)) {
            owner_dead = owner_dead || (!pulsed && dead);
            acquired_index[n_acquired] = i;
            acquired_dead[n_acquired] = !pulsed && dead;
            acquired_pulse[n_acquired] = pulsed;
            n_acquired++;
        } else {
            /* Roll back, then announce the restored edges. A rollback puts
             * each object back into the state that satisfies a wait, and a
             * waiter may well have registered on it between our acquire and
             * the failure below: without this walk - exactly the lost
             * wakeup every other signal path avoids by contract - such a
             * waiter sleeps until its timeout. The kernel has no rollback
             * fast path at all (wait_all_lock covers the whole commit), so
             * this is the userspace equivalent of "only commit when all are
             * ready, and wake whoever the un-commit freed". */
            for (uint32_t k = 0; k < n_acquired; k++) {
                uint32_t i2 = acquired_index[k];
                if (acquired_pulse[k]) {
                    /* The delivery belongs to this waiter; it was consumed
                     * speculatively, so put it back and tell nobody. */
                    ntsync_node *n = ntsync_node_at(r, nodes_idx[i2]);
                    n->pulse = 1;
                    continue;
                }
                uint32_t idx = handles[i2] & INDEX_MASK;
                ntsync_slot *prev = ntsync_slot_at(r, idx);
                ntsync_rollback_acquire(prev, owner, acquired_dead[k]);
                ntsync_doorbell(r, idx);
                if (locked) {
                    ntsync_wake_object(r, idx);
                } else {
                    ntsync_wake_waiters_if_any(r, idx);
                }
            }
            return false;
        }
    }

    out->kind = NTSYNC_WAIT_SIGNALED;
    out->index = 0;
    out->owner_dead = owner_dead;
    return true;
}

/* Validate handles exist and are waitable. Lock-free. */
static bool fast_validate(ntsync_region *r, const uint32_t *handles, uint32_t count,
                          uint32_t alert)
{
    for (uint32_t i = 0; i < count; i++) {
        ntsync_slot *slot = ntsync_slot_by_handle(r, handles[i]);
        if (slot == NULL) {
            return false;
        }
        if (slot->obj_type != TYPE_SEM && slot->obj_type != TYPE_MUTEX &&
            slot->obj_type != TYPE_EVENT) {
            return false;
        }
    }
    if (alert != 0) {
        ntsync_slot *slot = ntsync_slot_by_handle(r, alert);
        if (slot == NULL || slot->obj_type != TYPE_EVENT) {
            return false;
        }
    }
    return true;
}

/*
 * Adaptive spin credit, per thread.
 *
 * Spinning only pays off for waiters whose waits are usually satisfied
 * quickly (mutex handoffs, fine-grained job dispatch). Threads whose waits
 * routinely time out (a 1 ms vsync poll) would burn CPU for nothing, so
 * credit is tracked JVM-style: a win adds credit, an exhausted spin costs
 * double, and a thread out of credit only probes every 8th wait with a
 * small budget. Starts at 1 so every thread gets one chance to prove it
 * wins. Purely thread-local, so the cost is a TLS access.
 */
static _Thread_local int32_t t_spin_credit = 1;
static _Thread_local uint32_t t_spin_probe;

static uint32_t spin_budget(void)
{
    uint32_t max = ntsync_spin_max_iters();
    if (max == 0) {
        return 0;
    }
    if (t_spin_credit > 0) {
        return max;
    }
    uint32_t n = ++t_spin_probe;
    if (n % 8 != 0) {
        return 0;
    }
    uint32_t probe = max / 8;
    if (probe < 8) {
        probe = 8;
    }
    if (probe > 64) {
        probe = 64;
    }
    return probe;
}

static void spin_credit_reward(void)
{
    if (t_spin_credit < 16) {
        t_spin_credit++;
    }
}

static void spin_credit_penalize(void)
{
    if (t_spin_credit > -8) {
        t_spin_credit -= 2;
    }
}

/*
 * Deadline spin tail budget: a per-thread token bucket refilled at
 * NTSYNC_SPIN_TAIL_BUDGET_PCT of one core. A pacing thread wakes every
 * frame, so spinning 150 us of each 1 ms frame is 15% of a core; the
 * allowance is enforced rather than trusted. The bucket only holds the
 * allowance for 10 ms, so a thread spending faster than it refills is
 * throttled within a few frames instead of after seconds.
 */
static _Thread_local uint64_t t_tail_tokens;
static _Thread_local uint64_t t_tail_last_ns;

static bool tail_budget(uint64_t want_ns, bool charge)
{
    uint64_t budget = ntsync_spin_tail_budget_ns();
    if (budget == 0) {
        return true; /* unlimited */
    }
    uint64_t cap = budget / 100;
    if (cap < 1) {
        cap = 1;
    }
    uint64_t now = ntsync_now_ns(CLOCK_MONOTONIC);

    if (t_tail_last_ns == 0) {
        t_tail_tokens = cap;
    } else {
        uint64_t elapsed = now - t_tail_last_ns;
        uint64_t refill = (elapsed * budget) / 1000000000ULL;
        uint64_t sum = t_tail_tokens + refill;
        t_tail_tokens = sum < cap ? sum : cap;
    }
    t_tail_last_ns = now;

    if (t_tail_tokens < want_ns) {
        return false;
    }
    if (charge) {
        t_tail_tokens -= want_ns;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* The wait                                                            */
/* ------------------------------------------------------------------ */

static ntsync_wait_result wait_common(const uint32_t *handles, uint32_t count, uint32_t owner,
                                      bool has_timeout, int64_t timeout_ns, bool realtime,
                                      uint32_t alert, bool all)
{
    ntsync_wait_result out = { NTSYNC_WAIT_INVALID, 0, false };
    node_set nodes = { .len = 0 };

    if (owner == 0 || count > NTSYNC_MAX_WAIT_COUNT) {
        return out;
    }
    /* Only wait-all rejects duplicates, like the kernel's setup_wait: a
     * wait-any list may repeat an object and simply takes the lowest
     * matching index, which the ordered scan below does anyway. NT
     * WaitForMultipleObjects passes repeats through. */
    if (all) {
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t j = 0; j < i; j++) {
                if (handles[j] == handles[i]) {
                    return out;
                }
            }
        }
    }

    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return out;
    }
    ntsync_stat_bump(0); /* wait_calls */

    if (count == 0) {
        /* Kernel: wait-all on an empty set is trivially satisfied; wait-any
         * sleeps to its timeout (alert is the normal path below and keeps
         * its own node). An infinite timeout with nothing to wait for would
         * be a permanent park nobody can wake, including the stuck-wait
         * dumper; Wine ntdll never builds such a wait (NtWaitForMultiple
         * Objects requires count >= 1), so it is bounded to a timeout
         * instead of faithfully hanging. */
        if (all) {
            out.kind = NTSYNC_WAIT_SIGNALED;
            out.index = 0;
            out.owner_dead = false;
            return out;
        }
        if (alert == 0) {
            if (has_timeout && timeout_ns > 0) {
                uint32_t park = 0;
                futex_wait_seq(&park, 0, timeout_ns);
            }
            out.kind = NTSYNC_WAIT_TIMEOUT;
            return out;
        }
    }

    deadline dl;
    dl.set = has_timeout;
    dl.clock_id = realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    dl.at_ns = 0;
    if (has_timeout) {
        uint64_t now = clock_now(dl.clock_id);
        dl.at_ns = now + (uint64_t)(timeout_ns > 0 ? timeout_ns : 0);
    }

    uint32_t n_nodes = count + (alert != 0 ? 1u : 0u);

    /* ---- Fast path: no lock, no syscall when already signaled. ---- */
    if (fast_validate(r, handles, count, alert)) {
        /* Kernel order: the objects are tried first and the alert loses a
         * simultaneous race. Reporting an APC when the waited-for object was
         * actually ready reorders completion against delivery for every
         * caller that shares an alertable wait with real work. */
        if (try_satisfy(r, handles, count, owner, all, false, NULL, &out)) {
            ntsync_stat_bump(1); /* wait_fast_ok */
            return out;
        }
        if (alert != 0) {
            ntsync_slot *as = ntsync_slot_by_handle(r, alert);
            if ((uint32_t)ld64(&as->w0) != 0) {
                out.kind = NTSYNC_WAIT_SIGNALED;
                out.index = count;
                out.owner_dead = false;
                return out;
            }
        }
        if (has_timeout && timeout_ns <= 0) {
            out.kind = NTSYNC_WAIT_TIMEOUT;
            return out;
        }
    }
    /* Fall through: the locked section re-validates authoritatively, so a
     * close that raced the fast path fails the wait there. */

    bool debug = ntsync_debug_enabled();
    uint64_t start_ns = ntsync_now_ns(CLOCK_MONOTONIC);
    uint64_t last_dump_ns = start_ns;

    for (;;) {
        int err = ntsync_lock_acquire(r);
        if (err != 0) {
            /* Best effort cleanup: if the lock cannot be taken at all the
             * region is unusable, and leaving nodes registered would
             * starve the pool for everyone. */
            if (ntsync_lock_acquire(r) == 0) {
                nodes_cleanup(r, &nodes);
                ntsync_lock_release(r);
            }
            out.kind = NTSYNC_WAIT_INVALID;
            return out;
        }

        /* Authoritative validation; also catches objects closed mid-wait. */
        bool valid = true;
        for (uint32_t i = 0; i < count; i++) {
            ntsync_slot *slot = ntsync_slot_by_handle(r, handles[i]);
            if (slot == NULL) {
                valid = false;
                break;
            }
            if (slot->obj_type != TYPE_SEM && slot->obj_type != TYPE_MUTEX &&
                slot->obj_type != TYPE_EVENT) {
                valid = false;
                break;
            }
        }
        if (valid && alert != 0) {
            ntsync_slot *as = ntsync_slot_by_handle(r, alert);
            valid = (as != NULL && as->obj_type == TYPE_EVENT);
        }
        if (!valid) {
            nodes_cleanup(r, &nodes);
            ntsync_lock_release(r);
            out.kind = NTSYNC_WAIT_INVALID;
            return out;
        }

        /* Allocate nodes on first block, then (re)register one per object
         * before the acquire attempt below. See the file header for why
         * registration must precede the check. */
        if (nodes.len == 0) {
            bool ok = true;
            for (uint32_t i = 0; i < n_nodes; i++) {
                uint32_t idx = ntsync_node_alloc(r);
                if (idx == NIL) {
                    ok = false;
                    break;
                }
                nodes.idx[nodes.len++] = idx;
            }
            if (!ok) {
                nodes_cleanup(r, &nodes);
                ntsync_lock_release(r);
                out.kind = NTSYNC_WAIT_INVALID; /* waiter pool exhausted */
                return out;
            }
        }

        uint32_t head = nodes.idx[0];
        for (uint32_t i = 0; i < count; i++) {
            ntsync_node *node = ntsync_node_at(r, nodes.idx[i]);
            if (node->registered == 0) {
                ntsync_node_register(r, nodes.idx[i], handles[i] & INDEX_MASK, head);
            }
        }
        if (alert != 0) {
            ntsync_node *an = ntsync_node_at(r, nodes.idx[count]);
            if (an->registered == 0) {
                ntsync_node_register(r, nodes.idx[count], alert & INDEX_MASK, head);
            }
        }

        /* Make the registration globally visible before checking state. */
        fence_seqcst();

        if (try_satisfy(r, handles, count, owner, all, true, nodes.idx, &out)) {
            nodes_cleanup(r, &nodes);
            ntsync_lock_release(r);
            return out;
        }

        /* Alertable wait: the alert event wins if signaled, after the
         * objects (kernel order). It is only tested, never acquired -
         * wineserver resets it when the APC queue empties. This is the
         * kernel's ntsync_wait_args.alert contract: success with
         * index == count. */
        if (alert != 0) {
            ntsync_slot *as = ntsync_slot_by_handle(r, alert);
            if ((uint32_t)ld64(&as->w0) != 0) {
                nodes_cleanup(r, &nodes);
                ntsync_lock_release(r);
                out.kind = NTSYNC_WAIT_SIGNALED;
                out.index = count;
                out.owner_dead = false;
                return out;
            }
        }

        int64_t left = remaining_ns(&dl);
        if (dl.set && left <= 0) {
            nodes_cleanup(r, &nodes);
            ntsync_lock_release(r);
            out.kind = NTSYNC_WAIT_TIMEOUT;
            return out;
        }

        ntsync_stat_bump(2); /* wait_blocked */
        ntsync_stat_add(9, n_nodes); /* nodes_registered */

        /* Sample the head seq under the lock: any signaler that detaches
         * us after this point bumps the seq, so the futex_wait below
         * either blocks or fails immediately with EAGAIN - never a missed
         * wakeup. */
        uint32_t seq = __atomic_load_n(&ntsync_node_at(r, head)->seq, __ATOMIC_ACQUIRE);
        ntsync_lock_release(r);

        /* ---- Optional bounded spin before sleeping. ---- */
        uint32_t spin = spin_budget();
        if (spin > 0) {
            bool neutral = false;
            for (uint32_t it = 0; it < spin; it++) {
                /* Read-only peek first: a failed try_satisfy still CASes
                 * the object words, and N spinners CASing one word turn
                 * the cache line into a ping-pong that slows down the very
                 * owner they are waiting for. Only attempt the real
                 * acquire when the load-only check says it could succeed:
                 * any object for WAIT_ANY, all of them for WAIT_ALL. */
                bool peek;
                if (all) {
                    peek = true;
                    for (uint32_t i = 0; i < count; i++) {
                        if (!ntsync_is_locked(ntsync_slot_at(r, handles[i] & INDEX_MASK),
                                              owner)) {
                            peek = false;
                            break;
                        }
                    }
                } else {
                    peek = false;
                    for (uint32_t i = 0; i < count; i++) {
                        if (ntsync_is_locked(ntsync_slot_at(r, handles[i] & INDEX_MASK),
                                             owner)) {
                            peek = true;
                            break;
                        }
                    }
                }
                if (peek) {
                    if (try_satisfy(r, handles, count, owner, all, false, nodes.idx, &out)) {
                        ntsync_stat_bump(13); /* spin_wins */
                        spin_credit_reward();
                        if (ntsync_lock_acquire(r) == 0) {
                            nodes_cleanup(r, &nodes);
                            ntsync_lock_release(r);
                        }
                        return out;
                    }
                }

                /* Objects were checked first; the alert only wins a spin if
                 * nothing else became ready (kernel priority). */
                if (alert != 0) {
                    ntsync_slot *as = ntsync_slot_by_handle(r, alert);
                    if (as != NULL && (uint32_t)ld64(&as->w0) != 0) {
                        ntsync_stat_bump(13); /* spin_wins */
                        spin_credit_reward();
                        if (ntsync_lock_acquire(r) == 0) {
                            nodes_cleanup(r, &nodes);
                            ntsync_lock_release(r);
                        }
                        out.kind = NTSYNC_WAIT_SIGNALED;
                        out.index = count;
                        out.owner_dead = false;
                        return out;
                    }
                }

                /* A signaler detached us mid-spin: the wake was aimed at us
                 * but the state went elsewhere. Stop spinning; the next
                 * futex_wait returns EAGAIN and the locked section
                 * re-registers or fails validation. */
                if (ld32(&ntsync_node_at(r, head)->registered) == 0) {
                    neutral = true;
                    break;
                }
                sched_yield();
            }
            if (!neutral) {
                ntsync_stat_bump(14); /* spin_exhausted */
                spin_credit_penalize();
            }
        }

        /* Going to sleep: a thread with slack, so this is the right place
         * for the rate-limited dead-process sweep. Deliberately not hooked
         * into the signal ops, so a scan never lands on a latency-critical
         * signaler such as a render thread's SetEvent. */
        ntsync_auto_sweep(r);

        /* With NTSYNC_DEBUG=1, cap each futex wait so a stuck wait dumps
         * object state periodically instead of hanging silently. */
        int64_t slice = left;
        if (debug) {
            int64_t cap = 5000000000LL; /* 5 s */
            if (slice < 0 || slice > cap) {
                slice = cap;
            }
        }

        /* Deadline spin tail: a futex timeout cannot fire closer than the
         * process's timer slack (50 us under bionic), which is exactly what
         * a frame-pacing wait is measured against. Hand the last stretch of
         * the wait to a spin instead of parking it. Only shorten the park
         * when this thread will be allowed to spin the tail it is parked
         * short of, otherwise the wait costs two parks for nothing. */
        int64_t tail_ns = ntsync_spin_tail_ns();
        if (tail_ns > 0 && slice > 0) {
            if (slice > tail_ns) {
                if (tail_budget((uint64_t)tail_ns, false)) {
                    slice = slice - tail_ns;
                }
            } else if (tail_budget((uint64_t)slice, true)) {
                uint32_t *word = &ntsync_node_at(r, head)->seq;
                uint64_t end = ntsync_now_ns(CLOCK_MONOTONIC) + (uint64_t)slice;
                while (ntsync_now_ns(CLOCK_MONOTONIC) < end) {
                    if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != seq) {
                        break;
                    }
                    sched_yield();
                }
                continue;
            }
        }

        ntsync_stat_bump(3); /* futex_sleeps */
        int ferr = futex_wait_seq(&ntsync_node_at(r, head)->seq, seq, slice);

        if (ferr == 0 && debug) {
            ntsync_node *hn = ntsync_node_at(r, head);
            uint64_t ts = hn->wake_ts;
            if (ts != 0) {
                uint64_t now = ntsync_now_ns(CLOCK_MONOTONIC);
                uint64_t lat_us = now > ts ? (now - ts) / 1000 : 0;
                ntsync_stat_bump(10); /* wake_lat_cnt */
                ntsync_stat_add(11, lat_us); /* wake_lat_us_sum */
                ntsync_stat_max(12, lat_us); /* wake_lat_us_max */
            }
        }

        if (ferr == ETIMEDOUT) {
            /* A signal may have landed just as the deadline expired; do
             * not decide here. Detach and loop, where the locked section
             * re-attempts the acquire before the deadline check returns
             * Timeout.
             *
             * Also a good moment for an opportunistic sweep: a wait that
             * keeps timing out may be blocked on an object whose creator
             * died. */
            ntsync_auto_sweep(r);
            if (debug) {
                uint64_t now = ntsync_now_ns(CLOCK_MONOTONIC);
                if ((!dl.set || now < dl.at_ns) && now - last_dump_ns >= 5000000000ULL) {
                    ntsync_debug_dump_stuck_wait(r, handles, count, owner, alert, all,
                                                 (now - start_ns) / 1000000ULL);
                    last_dump_ns = now;
                }
            }
        }

        /* Detach nodes that are still registered (timeout or EINTR wake);
         * signalers already detached the ones they woke. Peek lock-free
         * first: on the normal signal-wake path nothing is registered, so
         * the lock round is skipped entirely. A stale 1 just costs a
         * harmless extra lock; a detached node's 0 is stable, because only
         * this waiter ever re-registers its own nodes. */
        bool any_registered = false;
        for (uint32_t i = 0; i < nodes.len; i++) {
            if (ld32(&ntsync_node_at(r, nodes.idx[i])->registered) != 0) {
                any_registered = true;
                break;
            }
        }
        if (any_registered && ntsync_lock_acquire(r) == 0) {
            for (uint32_t i = 0; i < nodes.len; i++) {
                ntsync_node_detach(r, nodes.idx[i]);
            }
            ntsync_lock_release(r);
        }
    }
}

ntsync_wait_result ntsync_engine_wait_any(const uint32_t *handles, uint32_t count,
                                          uint32_t owner, bool has_timeout, int64_t timeout_ns,
                                          bool realtime, uint32_t alert)
{
    return wait_common(handles, count, owner, has_timeout, timeout_ns, realtime, alert, false);
}

ntsync_wait_result ntsync_engine_wait_all(const uint32_t *handles, uint32_t count,
                                          uint32_t owner, bool has_timeout, int64_t timeout_ns,
                                          bool realtime, uint32_t alert)
{
    return wait_common(handles, count, owner, has_timeout, timeout_ns, realtime, alert, true);
}

/*
 * Non-blocking attempt against current state, for the poll-then-acquire
 * consumer (a wineserver select loop): validate, then commit atomically
 * with rollback exactly as the fast path does. Pulses are deliberately not
 * visible here - a pulse belongs to the waiters that were registered when
 * it landed, which is the kernel rule, and seeing one is the armed-wait
 * API's job.
 */
ntsync_wait_result ntsync_engine_try(const uint32_t *handles, uint32_t count, uint32_t owner,
                                     bool all)
{
    ntsync_wait_result out = { NTSYNC_WAIT_INVALID, 0, false };

    if (owner == 0 || count > NTSYNC_MAX_WAIT_COUNT) {
        return out;
    }
    if (count == 0) {
        out.kind = all ? NTSYNC_WAIT_SIGNALED : NTSYNC_WAIT_TIMEOUT;
        out.index = 0;
        return out;
    }
    if (all) {
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t j = 0; j < i; j++) {
                if (handles[j] == handles[i]) {
                    return out;
                }
            }
        }
    }

    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return out;
    }
    if (!fast_validate(r, handles, count, 0)) {
        return out;
    }

    if (try_satisfy(r, handles, count, owner, all, false, NULL, &out)) {
        return out;
    }
    out.kind = NTSYNC_WAIT_TIMEOUT;
    return out;
}

/* ------------------------------------------------------------------ */
/* Armed waits                                                         */
/* ------------------------------------------------------------------ */

/*
 * A wineserver select loop cannot block in ntsync_engine_wait, but it still
 * needs kernel-faithful delivery: waiters that are queued when an edge
 * lands must see it, including pulses, which leave no observable state
 * behind. The answer is the kernel's own: stay registered. ntsync_arm
 * allocates the same waiter nodes a blocking wait uses and leaves them on
 * the objects' lists; the consumer polls doorbell fds in its select() and,
 * when one fires, calls ntsync_armed_probe, which re-evaluates state and
 * node deliveries under the region lock. A probe that finds nothing (lost
 * a race, spurious token) re-registers and keeps waiting; success or
 * ntsync_disarm retire the nodes.
 *
 * The registry is process-local (a token means nothing to another process,
 * exactly like a fd number), bounded, and mutex-protected; the region lock
 * is only taken for the node operations themselves.
 */

#define ARMED_MAX 512u

typedef struct armed_entry {
    uint32_t handles[NTSYNC_MAX_WAIT_COUNT + 1]; /* + alert */
    uint32_t nodes[NTSYNC_MAX_WAIT_COUNT + 1];
    uint32_t count;
    uint32_t alert;
    uint32_t owner;
    bool all;
    bool used;
    uint32_t gen; /* token identity; survives slot reuse */
} armed_entry;

static armed_entry g_armed[ARMED_MAX];
static pthread_mutex_t g_armed_mutex = PTHREAD_MUTEX_INITIALIZER;

static int32_t arm_impl(uint32_t count, const uint32_t *objs, bool all, uint32_t owner,
                        uint32_t alert, uint32_t *out_token);

NTSYNC_API int32_t ntsync_arm(uint32_t count, const uint32_t *objs, uint32_t all,
                              uint32_t owner, uint32_t alert, uint32_t *out_token)
{
    return arm_impl(count, objs, all != 0, owner, alert, out_token);
}

static int32_t arm_impl(uint32_t count, const uint32_t *objs, bool all, uint32_t owner,
                        uint32_t alert, uint32_t *out_token)
{
    if (objs == NULL && count > 0) {
        return -EFAULT;
    }
    if (out_token == NULL || owner == 0 || count > NTSYNC_MAX_WAIT_COUNT ||
        (count == 0 && alert == 0)) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    if (all) {
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t j = 0; j < i; j++) {
                if (objs[j] == objs[i]) {
                    return -EINVAL;
                }
            }
        }
    }

    uint32_t slot_idx = ARMED_MAX;
    pthread_mutex_lock(&g_armed_mutex);
    for (uint32_t i = 0; i < ARMED_MAX; i++) {
        if (!g_armed[i].used) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == ARMED_MAX) {
        pthread_mutex_unlock(&g_armed_mutex);
        return -ENOSPC;
    }
    armed_entry *a = &g_armed[slot_idx];
    a->used = true; /* claim before dropping the local lock */
    pthread_mutex_unlock(&g_armed_mutex);

    a->count = count;
    a->all = all;
    a->owner = owner;
    a->alert = alert;
    for (uint32_t i = 0; i < count; i++) {
        a->handles[i] = objs[i];
        a->nodes[i] = NIL;
    }
    a->nodes[count] = NIL;

    uint32_t n_nodes = count + (alert != 0 ? 1u : 0u);
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        a->used = false;
        return -err;
    }
    if (!fast_validate(r, a->handles, count, alert)) {
        ntsync_lock_release(r);
        a->used = false;
        return -EINVAL;
    }
    bool ok = true;
    for (uint32_t i = 0; i < n_nodes; i++) {
        uint32_t idx = ntsync_node_alloc(r);
        if (idx == NIL) {
            ok = false;
            break;
        }
        a->nodes[i] = idx;
    }
    if (ok) {
        uint32_t head = a->nodes[0];
        for (uint32_t i = 0; i < count; i++) {
            ntsync_node_register(r, a->nodes[i], a->handles[i] & INDEX_MASK, head);
        }
        if (alert != 0) {
            ntsync_node_register(r, a->nodes[count], alert & INDEX_MASK, head);
        }
    }
    ntsync_lock_release(r);

    if (!ok) {
        /* Detach whatever slipped through, hand the pool back. (Allocation
         * and registration are in the same locked pass, so nothing is on a
         * list, but cleanup is written to not depend on that.) */
        if (ntsync_lock_acquire(r) == 0) {
            for (uint32_t i = 0; i < n_nodes; i++) {
                if (a->nodes[i] != NIL) {
                    ntsync_node_detach(r, a->nodes[i]);
                    ntsync_node_free(r, a->nodes[i]);
                    a->nodes[i] = NIL;
                }
            }
            ntsync_lock_release(r);
        }
        a->used = false;
        return -ENOMEM; /* waiter pool exhausted */
    }

    a->gen++;
    *out_token = ((a->gen & 0xFFFFF) << 10) | slot_idx;
    return 0;
}

/* 0 = satisfied (index/owner_dead filled, nodes retired); -EAGAIN = still
 * armed, nothing ready; -EINVAL = bad token or an object vanished (the arm
 * is retired either way). */
NTSYNC_API int32_t ntsync_armed_probe(uint32_t token, uint32_t *index, uint32_t *owner_dead)
{
    uint32_t slot_idx = token & 0x3FFu;
    uint32_t gen = token >> 10;
    if (slot_idx >= ARMED_MAX || gen == 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_armed_mutex);
    armed_entry *a = &g_armed[slot_idx];
    if (!a->used || a->gen != gen) {
        pthread_mutex_unlock(&g_armed_mutex);
        return -EINVAL;
    }
    pthread_mutex_unlock(&g_armed_mutex);

    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }

    /* Objects may have been closed since the arm. A vanished object means
     * the wait can never be satisfied; retire and report, like a blocking
     * wait would. */
    if (!fast_validate(r, a->handles, a->count, a->alert)) {
        uint32_t n_nodes = a->count + (a->alert != 0 ? 1u : 0u);
        for (uint32_t i = 0; i < n_nodes; i++) {
            if (a->nodes[i] == NIL) {
                continue;
            }
            ntsync_node_detach(r, a->nodes[i]);
            ntsync_node_free(r, a->nodes[i]);
            a->nodes[i] = NIL;
        }
        ntsync_lock_release(r);
        a->used = false;
        return -EINVAL;
    }

    ntsync_wait_result res = { NTSYNC_WAIT_INVALID, 0, false };
    if (try_satisfy(r, a->handles, a->count, a->owner, a->all, true, a->nodes, &res)) {
        goto done;
    }
    if (a->alert != 0) {
        ntsync_slot *as = ntsync_slot_by_handle(r, a->alert);
        if (as != NULL && (uint32_t)ld64(&as->w0) != 0) {
            res.kind = NTSYNC_WAIT_SIGNALED;
            res.index = a->count;
            res.owner_dead = false;
            goto done;
        }
    }

    /* Nothing this instant: make sure every node is back on its list (a
     * wake detaches), then stay armed. A pulse mark on a detached node
     * survives re-registration untouched: it is this arm's delivery. */
    {
        uint32_t head = a->nodes[0];
        for (uint32_t i = 0; i < a->count; i++) {
            ntsync_node *node = ntsync_node_at(r, a->nodes[i]);
            if (node->registered == 0) {
                ntsync_node_register(r, a->nodes[i], a->handles[i] & INDEX_MASK, head);
            }
        }
        if (a->alert != 0) {
            ntsync_node *an = ntsync_node_at(r, a->nodes[a->count]);
            if (an->registered == 0) {
                ntsync_node_register(r, a->nodes[a->count], a->alert & INDEX_MASK, head);
            }
        }
    }
    ntsync_lock_release(r);
    return -EAGAIN;

done:
    {
        uint32_t n_nodes = a->count + (a->alert != 0 ? 1u : 0u);
        for (uint32_t i = 0; i < n_nodes; i++) {
            ntsync_node_detach(r, a->nodes[i]);
            ntsync_node_free(r, a->nodes[i]);
            a->nodes[i] = NIL;
        }
    }
    ntsync_lock_release(r);
    a->used = false;
    *index = res.index;
    if (owner_dead != NULL) {
        *owner_dead = res.owner_dead ? 1 : 0;
    }
    return res.owner_dead ? -EOWNERDEAD : 0;
}

NTSYNC_API int32_t ntsync_disarm(uint32_t token)
{
    uint32_t slot_idx = token & 0x3FFu;
    uint32_t gen = token >> 10;
    if (slot_idx >= ARMED_MAX || gen == 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_armed_mutex);
    armed_entry *a = &g_armed[slot_idx];
    if (!a->used || a->gen != gen) {
        pthread_mutex_unlock(&g_armed_mutex);
        return -EINVAL;
    }
    pthread_mutex_unlock(&g_armed_mutex);

    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        a->used = false;
        return -err;
    }
    uint32_t n_nodes = a->count + (a->alert != 0 ? 1u : 0u);
    for (uint32_t i = 0; i < n_nodes; i++) {
        if (a->nodes[i] == NIL) {
            continue;
        }
        ntsync_node_detach(r, a->nodes[i]);
        ntsync_node_free(r, a->nodes[i]);
        a->nodes[i] = NIL;
    }
    ntsync_lock_release(r);
    a->used = false;
    return 0;
}
