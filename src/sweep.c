/*
 * ntsync-android-bionic - dead-process reaping and crash repair.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * The kernel driver reaps a dead process's objects through fd release, and
 * a robust mutex tells the next locker that the previous owner died. Userspace
 * has neither: the region is plain shared memory, and bionic has no robust
 * mutex. Two mechanisms replace them.
 *
 * 1. Reaping (sweep_dead). An object is freed when its creator AND every
 *    holder are dead. Objects are found by scanning the ranges that were
 *    ever handed out (nodes below node_fresh, slots below next_scan) so the
 *    scan never faults untouched sparse pages into RSS. Liveness probing is
 *    a kill(2) per distinct pid, cached, and it runs *outside* the region
 *    lock: holding the lock across a table of syscalls would wedge every
 *    other process for that whole span. Candidates are re-validated under
 *    the lock before they are mutated, so a slot reused while the lock was
 *    dropped is skipped rather than clobbered.
 *
 * 2. Repair (region_repair). When the region lock is stolen from a dead
 *    process, whatever it was doing is half-finished. Repair is written to
 *    be safe against *any* interrupted state rather than against one
 *    specific crash point: it rebuilds the free lists from the authoritative
 *    in_use/registered flags, drops waiter nodes whose owner is gone, and
 *    frees objects whose creator and holders are gone. It never trusts a
 *    free-list link that a crash could have left dangling, because it does
 *    not read the links at all.
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ntsync_internal.h"

/* Candidates per chunk: bounds both the memory a sweep holds while the
 * region lock is held and the span it spends unlocked probing liveness. */
#define SWEEP_CHUNK 256

typedef struct dead_cand {
    bool node;
    uint32_t index;
    uint32_t pid;
    uint32_t generation;
    uint32_t holders_idx;
    uint32_t refcount;
    ntsync_holders holders;
} dead_cand;

/* Distinct pids one sweep remembers liveness for. A process that owns many
 * objects and waiter nodes is the normal case in a Wine prefix, so caching
 * verdicts keeps a sweep at one kill(2) per pid instead of one per
 * candidate. Overflow just probes the pid again. */
#define PID_CACHE 32

typedef struct pid_cache {
    uint32_t pid[PID_CACHE];
    bool alive[PID_CACHE];
    uint32_t next;
} pid_cache;

bool ntsync_pid_alive(uint32_t pid)
{
    if (pid == 0) {
        return false;
    }
    if (kill((pid_t)pid, 0) == 0) {
        return true;
    }
    return errno != ESRCH;
}

static void pid_cache_init(pid_cache *c)
{
    memset(c->pid, 0, sizeof(c->pid));
    memset(c->alive, 0, sizeof(c->alive));
    c->next = 0;
}

static bool pid_cache_alive(pid_cache *c, uint32_t pid)
{
    if (pid == 0) {
        return false;
    }
    for (uint32_t i = 0; i < PID_CACHE; i++) {
        if (c->pid[i] == pid) {
            return c->alive[i];
        }
    }
    bool alive = ntsync_pid_alive(pid);
    uint32_t i = c->next;
    c->next = (i + 1) % PID_CACHE;
    c->pid[i] = pid;
    c->alive[i] = alive;
    return alive;
}

/* Whether a candidate's owner is still alive: creator or any holder. A
 * relayed object outlives its creator by design, so a dead creator alone is
 * not enough to reap it.
 *
 * A slot whose last close happened while its creator was already dead stays
 * allocated until the next sweep reaps it, because close() cannot prove the
 * creator dead without a kill(2) under the region lock. That delay is the
 * whole reason this function exists; a caller that needs the memory back
 * sooner calls ntsync_sweep_dead() itself. */
static bool cand_alive(const dead_cand *c, pid_cache *cache)
{
    if (pid_cache_alive(cache, c->pid)) {
        return true;
    }
    uint32_t len = c->holders.len & ~HOLDER_OVERFLOW;
    if (len > MAX_HOLDERS) {
        len = MAX_HOLDERS;
    }
    for (uint32_t i = 0; i < len; i++) {
        if (c->holders.pid[i] != 0 && pid_cache_alive(cache, c->holders.pid[i])) {
            return true;
        }
    }
    return false;
}

/*
 * Cursor over one sweep's candidates. Waiter nodes are visited before
 * object slots, so every dead waiter is detached before a dead object's slot
 * is freed and recycled with an empty waiter list.
 */
typedef struct sweep_scan {
    uint32_t node_hi;
    uint32_t slot_hi;
    uint32_t next_node;
    uint32_t next_slot;
} sweep_scan;

/* Snapshot the ranges that were ever handed out. Caller holds the lock; the
 * ranges only grow behind it, so objects created during the pass are left to
 * the next one. */
static void sweep_scan_init(ntsync_region *r, sweep_scan *s)
{
    ntsync_header *h = ntsync_hdr(r);

    s->node_hi = h->node_fresh < NODE_COUNT ? h->node_fresh : NODE_COUNT;
    s->slot_hi = (h->next_scan & SCAN_WRAPPED) != 0 ? SLOT_COUNT : (h->next_scan & ~SCAN_WRAPPED);
    s->next_node = 0;
    s->next_slot = 0;
}

/*
 * Fill up to SWEEP_CHUNK candidates whose owner pid MIGHT be dead. Runs no
 * syscall, so the caller can drop the region lock before probing liveness.
 * Returns false when the scan is exhausted. Caller holds the lock.
 */
static bool sweep_next_chunk(ntsync_region *r, sweep_scan *s, dead_cand *out, uint32_t *out_len)
{
    uint32_t n = 0;

    while (n < SWEEP_CHUNK) {
        if (s->next_node < s->node_hi) {
            uint32_t index = s->next_node++;
            ntsync_node *node = ntsync_node_at(r, index);
            if (node->registered != 0) {
                out[n].node = true;
                out[n].index = index;
                out[n].pid = node->pid;
                out[n].generation = 0;
                out[n].holders_idx = NIL;
                out[n].refcount = 0;
                out[n].holders.len = 0;
                n++;
            }
        } else if (s->next_slot < s->slot_hi) {
            uint32_t index = s->next_slot++;
            ntsync_slot *slot = ntsync_slot_at(r, index);
            if (slot->state == SLOT_USED && slot->pid != 0) {
                out[n].node = false;
                out[n].index = index;
                out[n].pid = slot->pid;
                out[n].generation = slot->generation;
                out[n].holders_idx = slot->holders_idx;
                out[n].refcount = slot->refcount;
                if (slot->holders_idx != NIL) {
                    out[n].holders = *ntsync_holders_at(r, slot->holders_idx);
                } else {
                    out[n].holders.len = 0;
                    memset(out[n].holders.pid, 0, sizeof(out[n].holders.pid));
                    out[n].holders.in_use = 0;
                }
                n++;
            }
        } else {
            break;
        }
    }

    *out_len = n;
    return n > 0;
}

/*
 * Reap the candidates the caller has already probed. Each is re-validated
 * under the lock before it is mutated, so a node or slot reused while the
 * lock was dropped is left alone: a reused slot has a new generation, a
 * reused node a different registered pid. Runs no syscall. Caller holds the
 * lock. Returns objects freed.
 */
static uint32_t reap_dead_locked(ntsync_region *r, const dead_cand *cands, const bool *alive,
                                 uint32_t n)
{
    uint32_t freed = 0;

    for (uint32_t i = 0; i < n; i++) {
        const dead_cand *c = &cands[i];
        if (alive[i]) {
            continue;
        }
        if (c->node) {
            ntsync_node *node = ntsync_node_at(r, c->index);
            if (node->registered != 0 && node->pid == c->pid) {
                ntsync_node_detach(r, c->index);
                /* Detaching only unlinks. A dead waiter never runs its own
                 * cleanup, so nothing else can reach this node: return it
                 * to the pool or the region loses one node per dead waiter
                 * until the table is exhausted and waits start failing. */
                ntsync_node_free(r, c->index);
            }
        } else {
            ntsync_slot *slot = ntsync_slot_at(r, c->index);
            bool same_holders;
            if (c->holders_idx == NIL) {
                same_holders = slot->holders_idx == NIL;
            } else {
                /* A holder that registered while the lock was dropped must
                 * not be freed out from under: re-check the snapshot. */
                same_holders = slot->holders_idx == c->holders_idx &&
                               memcmp(ntsync_holders_at(r, slot->holders_idx),
                                      &c->holders, sizeof(ntsync_holders)) == 0;
            }
            if (slot->state == SLOT_USED && slot->pid == c->pid &&
                slot->generation == c->generation && same_holders &&
                slot->refcount == c->refcount &&
                (c->holders.len & HOLDER_OVERFLOW) == 0) {
                uint32_t h_idx = slot->holders_idx;
                st32(&slot->state, SLOT_FREE);
                slot->generation = slot->generation + 1;
                slot->holders_idx = NIL;
                slot->refcount = 0;
                if (h_idx != NIL) {
                    ntsync_holder_free(r, h_idx);
                }
                /* The object is gone for every process, not just for the
                 * registered waiters woken below: poll consumers re-validate
                 * by handle and need the edge announced too. */
                ntsync_doorbell(r, c->index);
                ntsync_wake_object(r, c->index);
                freed++;
            }
        }
    }
    return freed;
}

uint32_t ntsync_sweep_dead_locked(ntsync_region *r)
{
    sweep_scan scan;
    dead_cand cands[SWEEP_CHUNK];
    bool alive[SWEEP_CHUNK];
    pid_cache cache;
    uint32_t freed = 0;

    sweep_scan_init(r, &scan);
    pid_cache_init(&cache);

    for (;;) {
        uint32_t n = 0;
        if (!sweep_next_chunk(r, &scan, cands, &n)) {
            break;
        }
        for (uint32_t i = 0; i < n; i++) {
            alive[i] = cand_alive(&cands[i], &cache);
        }
        freed += reap_dead_locked(r, cands, alive, n);
    }
    return freed;
}

/* How often the library runs a sweep on its own. NTSYNC_SWEEP_INTERVAL_SEC
 * overrides the 30 s default; 0 disables. */
static uint64_t sweep_clock(ntsync_region *r)
{
    return __atomic_load_n(&ntsync_hdr(r)->sweep_ns, __ATOMIC_RELAXED);
}

/*
 * Rate-limited, region-wide opportunistic sweep.
 *
 * Called only from wait paths (before sleeping, and on timeouts): threads
 * with slack, so a scan never lands on a latency-critical signaler. Costs a
 * few ns in the common case: a thread-local counter gates the clock read to
 * every 256th call, and the region-wide interval check is then one relaxed
 * atomic load. Concurrent sweepers are serialized by the region lock, and
 * the interval is claimed under it before any scanning, so a pass that finds
 * nothing dead still counts as the pass for that interval.
 */
void ntsync_auto_sweep(ntsync_region *r)
{
    static _Thread_local uint64_t t_calls;

    uint64_t n = ++t_calls;
    if ((n & 0xFF) != 0) {
        return;
    }
    uint64_t interval = ntsync_sweep_interval_ns();
    if (interval == 0) {
        return;
    }
    uint64_t now = ntsync_now_ns(CLOCK_MONOTONIC);
    if (now - sweep_clock(r) < interval) {
        return;
    }

    if (ntsync_lock_acquire(r) != 0) {
        return;
    }
    now = ntsync_now_ns(CLOCK_MONOTONIC);
    if (now - sweep_clock(r) < interval) {
        ntsync_lock_release(r);
        return; /* another process just swept */
    }
    /* Claim the interval before doing any work: stamping on completion
     * would leave a pass that finds nothing dead unrecorded, and every
     * thread's 256-call gate could then start a fresh scan. */
    __atomic_store_n(&ntsync_hdr(r)->sweep_ns, now, __ATOMIC_RELEASE);

    sweep_scan scan;
    dead_cand cands[SWEEP_CHUNK];
    bool alive[SWEEP_CHUNK];
    pid_cache cache;
    uint32_t freed = 0;

    sweep_scan_init(r, &scan);
    pid_cache_init(&cache);

    for (;;) {
        uint32_t n = 0;
        bool more = sweep_next_chunk(r, &scan, cands, &n);
        if (!more) {
            break;
        }
        /* Liveness is never probed under the lock: pid_alive is a kill(2),
         * and holding the shared region lock across a whole table of them
         * wedges every other process's ntsync wait and signal for that
         * entire span. */
        ntsync_lock_release(r);
        for (uint32_t i = 0; i < n; i++) {
            alive[i] = cand_alive(&cands[i], &cache);
        }
        if (ntsync_lock_acquire(r) != 0) {
            return;
        }
        /* Re-validated inside: a node or slot reused while the lock was
         * dropped is skipped instead of mutated. */
        freed += reap_dead_locked(r, cands, alive, n);
    }

    ntsync_lock_release(r);
    if (freed > 0) {
        ntsync_debug_log("auto-sweep freed %u dead objects", freed);
    }
}

/* ------------------------------------------------------------------ */
/* Crash repair                                                        */
/* ------------------------------------------------------------------ */

/*
 * Rebuild the region after the lock was stolen from a dead process.
 * Caller holds the lock.
 *
 * This deliberately does not read any existing free-list link: a crash
 * between "set the link" and "publish the head" (or the reverse) can leave a
 * cycle or a dangling index, and following it would loop forever or write
 * through a bogus offset. Instead both lists are rebuilt from the
 * authoritative per-entry flags:
 *
 *   - a waiter node with in_use == 0 is free
 *   - a waiter node with in_use == 1 is owned by some waiter; if that pid is
 *     gone it is dropped (detached first, so the object's list stays
 *     consistent), otherwise it is kept and re-linked only if its object
 *     still exists
 *   - a holder entry with in_use == 0 is free; one whose slot no longer
 *     points at it is also free
 *
 * Then dead objects are reaped with the normal sweep, which also wakes
 * anyone waiting on them so they fail with EINVAL instead of blocking
 * forever on an object nobody will ever signal again.
 */
void ntsync_region_repair(ntsync_region *r)
{
    ntsync_header *h = ntsync_hdr(r);
    pid_cache cache;

    pid_cache_init(&cache);

    /* --- Rebuild the waiter-node free list. --- */
    h->node_free_head = NIL;
    for (uint32_t i = 0; i < NODE_COUNT; i++) {
        ntsync_node *node = ntsync_node_at(r, i);
        if (node->in_use == 0) {
            node->registered = 0;
            node->obj = NIL;
            node->next_free = h->node_free_head;
            h->node_free_head = i;
            continue;
        }
        /* Owned by a waiter. If that waiter is gone, the node is garbage:
         * detach it so no object list keeps pointing at it, then free it. */
        if (!pid_cache_alive(&cache, node->pid)) {
            ntsync_node_detach(r, i);
            ntsync_node_free(r, i);
            continue;
        }
        /* Live waiter: make sure its registration still names a real
         * object. A node linked to a slot that has since been freed would
         * otherwise be woken by the next allocation into that slot. */
        if (node->registered != 0) {
            uint32_t obj = node->obj;
            if (obj >= SLOT_COUNT || ntsync_slot_at(r, obj)->state != SLOT_USED) {
                node->registered = 0;
                node->obj = NIL;
                node->obj_prev = NIL;
                node->obj_next = NIL;
            }
        }
    }

    /* --- Rebuild the holder free list. --- */
    /* One pass over the slots marks every holder entry that is still
     * referenced, so the rebuild is linear instead of a slot scan per
     * holder entry (which would be 33 million iterations). */
    static _Thread_local uint8_t referenced[HOLDER_COUNT];
    memset(referenced, 0, sizeof(referenced));

    uint32_t slot_hi = (h->next_scan & SCAN_WRAPPED) != 0
                           ? SLOT_COUNT
                           : (h->next_scan & ~SCAN_WRAPPED);
    for (uint32_t s = 0; s < slot_hi; s++) {
        ntsync_slot *slot = ntsync_slot_at(r, s);
        if (slot->state == SLOT_USED && slot->holders_idx < HOLDER_COUNT) {
            referenced[slot->holders_idx] = 1;
        }
    }

    h->holder_free_head = NIL;
    for (uint32_t i = 0; i < HOLDER_COUNT; i++) {
        ntsync_holders *hs = ntsync_holders_at(r, i);
        if (hs->in_use != 0 && referenced[i]) {
            continue;
        }
        ntsync_holder_free(r, i);
    }

    /* --- Reap everything whose creator and holders are gone. --- */
    (void)ntsync_sweep_dead_locked(r);
}
