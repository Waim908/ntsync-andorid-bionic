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
 * Try to satisfy the wait right now (lock-free). Returns true and fills
 * *out when the wait is done; false means "not satisfiable at this
 * instant". Handles must have been validated by the caller.
 */
static bool try_satisfy(ntsync_region *r, const uint32_t *handles, uint32_t count,
                        uint32_t owner, const uint64_t *entry_seqs, bool all,
                        ntsync_wait_result *out)
{
    if (!all) {
        for (uint32_t i = 0; i < count; i++) {
            ntsync_slot *slot = ntsync_slot_at(r, handles[i] & INDEX_MASK);
            bool dead = false;
            if (ntsync_try_acquire(slot, owner, entry_seqs[i], &dead)) {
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
    uint32_t n_acquired = 0;
    bool owner_dead = false;

    for (uint32_t i = 0; i < count; i++) {
        ntsync_slot *slot = ntsync_slot_at(r, handles[i] & INDEX_MASK);
        bool dead = false;
        if (ntsync_try_acquire(slot, owner, entry_seqs[i], &dead)) {
            owner_dead = owner_dead || dead;
            acquired_index[n_acquired] = i;
            acquired_dead[n_acquired] = dead;
            n_acquired++;
        } else {
            for (uint32_t k = 0; k < n_acquired; k++) {
                ntsync_slot *prev =
                    ntsync_slot_at(r, handles[acquired_index[k]] & INDEX_MASK);
                ntsync_rollback_acquire(prev, owner, acquired_dead[k]);
            }
            return false;
        }
    }

    out->kind = NTSYNC_WAIT_SIGNALED;
    out->index = 0;
    out->owner_dead = owner_dead;
    return true;
}

/* Validate handles and snapshot event pulse sequences. Lock-free. */
static bool fast_validate(ntsync_region *r, const uint32_t *handles, uint32_t count,
                          uint64_t *entry_seqs, uint32_t alert)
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
        entry_seqs[i] = slot->obj_type == TYPE_EVENT ? ld64(&slot->d) : 0;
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
    uint64_t entry_seqs[NTSYNC_MAX_WAIT_COUNT];
    node_set nodes = { .len = 0 };

    if (owner == 0 || count == 0 || count > NTSYNC_MAX_WAIT_COUNT) {
        return out;
    }
    /* Reject duplicate handles, like the kernel, without allocating. */
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t j = 0; j < i; j++) {
            if (handles[j] == handles[i]) {
                return out;
            }
        }
    }

    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return out;
    }
    ntsync_stat_bump(0); /* wait_calls */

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
    if (fast_validate(r, handles, count, entry_seqs, alert)) {
        if (alert != 0) {
            ntsync_slot *as = ntsync_slot_by_handle(r, alert);
            if ((uint32_t)ld64(&as->w0) != 0) {
                out.kind = NTSYNC_WAIT_SIGNALED;
                out.index = count;
                out.owner_dead = false;
                return out;
            }
        }
        if (try_satisfy(r, handles, count, owner, entry_seqs, all, &out)) {
            ntsync_stat_bump(1); /* wait_fast_ok */
            return out;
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
            /* Refresh the pulse sequence on the first pass only: after
             * that the snapshot must stay fixed, or a pulse that lands
             * while we are registered would be re-armed into the future
             * instead of satisfying the wait. */
            if (nodes.len == 0 && slot->obj_type == TYPE_EVENT) {
                entry_seqs[i] = ld64(&slot->d);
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

        /* Alertable wait: the alert event wins immediately if signaled.
         * It is only tested, never acquired - wineserver resets it when
         * the APC queue empties. This is the kernel's
         * ntsync_wait_args.alert contract: success with index == count. */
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

        if (try_satisfy(r, handles, count, owner, entry_seqs, all, &out)) {
            nodes_cleanup(r, &nodes);
            ntsync_lock_release(r);
            return out;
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
                                              owner, entry_seqs[i])) {
                            peek = false;
                            break;
                        }
                    }
                } else {
                    peek = false;
                    for (uint32_t i = 0; i < count; i++) {
                        if (ntsync_is_locked(ntsync_slot_at(r, handles[i] & INDEX_MASK),
                                             owner, entry_seqs[i])) {
                            peek = true;
                            break;
                        }
                    }
                }
                if (peek) {
                    if (try_satisfy(r, handles, count, owner, entry_seqs, all, &out)) {
                        ntsync_stat_bump(13); /* spin_wins */
                        spin_credit_reward();
                        if (ntsync_lock_acquire(r) == 0) {
                            nodes_cleanup(r, &nodes);
                            ntsync_lock_release(r);
                        }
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
