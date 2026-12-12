/*
 * ntsync-android-bionic - object table and wake machinery.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * This file holds the pieces shared by the object operations and the wait
 * engine: slot and waiter-node allocation, the per-object waiter lists, and
 * the wake walk.
 *
 * The wake path mirrors the kernel's wake_up(&obj->q) plus
 * try_wake_any_obj/try_wake_all re-check: a signaler changes object state
 * with a lock-free CAS and only then walks that object's waiter list,
 * detaching each node and bumping its head node's futex word. Waiters wake,
 * re-evaluate the condition, and either take the object or go back to
 * sleep. Nothing is handed to a specific waiter, so a signal that loses a
 * race is simply observed by the winner and the loser re-checks.
 */
#include <string.h>
#include <unistd.h>

#include "ntsync_internal.h"

/* ------------------------------------------------------------------ */
/* Slot allocation                                                     */
/* ------------------------------------------------------------------ */

/*
 * Allocate a slot and return its handle, or NIL when the table is full.
 * Caller holds the region lock.
 *
 * The scan starts at the cursor rather than 0 so that a busy prefix which
 * keeps allocating and freeing does not walk the whole 16384 entry table
 * every time. Slots below the cursor are the only ones that can be used, so
 * the walk is bounded by what was actually handed out.
 */
uint32_t ntsync_alloc_slot(ntsync_region *r)
{
    ntsync_header *h = ntsync_hdr(r);
    uint32_t cursor = h->next_scan & ~SCAN_WRAPPED;

    for (uint32_t i = 0; i < SLOT_COUNT; i++) {
        uint32_t index = (cursor + i) % SLOT_COUNT;
        ntsync_slot *slot = ntsync_slot_at(r, index);
        if (slot->state == SLOT_FREE) {
            slot->waiter_head = NIL;
            uint32_t next = (index + 1) % SLOT_COUNT;
            uint32_t flags = h->next_scan & SCAN_WRAPPED;
            if (next == 0) {
                flags = SCAN_WRAPPED; /* cursor wrapped: table fully seen */
            }
            h->next_scan = next | flags;
            return (slot->generation << INDEX_BITS) | index;
        }
    }
    return NIL;
}

/*
 * Publish a freshly allocated slot. The state fields are written first and
 * SLOT_USED last with a release store, so a lock-free reader that observes
 * SLOT_USED also observes a fully initialized object.
 */
void ntsync_slot_publish(ntsync_region *r, uint32_t handle, uint32_t type, uint64_t w0)
{
    ntsync_slot *slot = ntsync_slot_at(r, handle & INDEX_MASK);

    st64(&slot->w0, w0);
    st64(&slot->d, 0);
    slot->obj_type = type;
    slot->pid = (uint32_t)getpid();
    slot->holders_idx = NIL;
    /* The creator's reference. Every ntsync_retain()/ntsync_dup() adds one
     * and every ntsync_close()/ntsync_release() drops one; the slot is
     * freed when this reaches zero. */
    slot->refcount = 1;
    st32(&slot->state, SLOT_USED);
}

/* ------------------------------------------------------------------ */
/* Waiter node pool                                                    */
/* ------------------------------------------------------------------ */

uint32_t ntsync_node_alloc(ntsync_region *r)
{
    ntsync_header *h = ntsync_hdr(r);
    uint32_t index;

    if (h->node_free_head != NIL) {
        index = h->node_free_head;
        ntsync_node *node = ntsync_node_at(r, index);
        h->node_free_head = node->next_free;
    } else {
        /* Free list empty: consume a fresh node. Its memory is a sparse
         * zero page (never written since creation), so seq = 0 and
         * registered = 0 already - exactly the state a recycled node is
         * reset to below. */
        index = h->node_fresh;
        if (index >= NODE_COUNT) {
            return NIL;
        }
        h->node_fresh = index + 1;
    }

    ntsync_node *node = ntsync_node_at(r, index);
    node->registered = 0;
    node->obj = NIL;
    node->wait_word = NIL;
    node->obj_prev = NIL;
    node->obj_next = NIL;
    node->next_free = NIL;
    node->pid = (uint32_t)getpid();
    node->pulse = 0;
    node->wake_ts = 0;
    /* seq is deliberately not reset: it is the futex word, and a waiter
     * samples it under the lock before sleeping. Bumping it on every
     * reuse would be harmless but the waiter's own snapshot already
     * handles it. in_use marks ownership for crash recovery. */
    node->in_use = 1;
    return index;
}

void ntsync_node_free(ntsync_region *r, uint32_t index)
{
    ntsync_header *h = ntsync_hdr(r);
    ntsync_node *node = ntsync_node_at(r, index);

    node->in_use = 0;
    node->registered = 0;
    node->pulse = 0;
    node->obj = NIL;
    node->next_free = h->node_free_head;
    h->node_free_head = index;
}

void ntsync_node_detach(ntsync_region *r, uint32_t index)
{
    ntsync_node *node = ntsync_node_at(r, index);

    if (node->registered == 0) {
        return;
    }
    ntsync_slot *slot = ntsync_slot_at(r, node->obj);
    if (node->obj_prev == NIL) {
        slot->waiter_head = node->obj_next;
    } else {
        ntsync_node_at(r, node->obj_prev)->obj_next = node->obj_next;
    }
    if (node->obj_next != NIL) {
        ntsync_node_at(r, node->obj_next)->obj_prev = node->obj_prev;
    }
    node->registered = 0;
    node->obj = NIL;
    node->obj_prev = NIL;
    node->obj_next = NIL;
}

void ntsync_node_register(ntsync_region *r, uint32_t index, uint32_t obj, uint32_t wait_word)
{
    ntsync_node *node = ntsync_node_at(r, index);
    ntsync_slot *slot = ntsync_slot_at(r, obj);
    uint32_t old_head = slot->waiter_head;

    node->registered = 1;
    node->obj = obj;
    node->wait_word = wait_word;
    node->obj_prev = NIL;
    node->obj_next = old_head;
    if (old_head != NIL) {
        ntsync_node_at(r, old_head)->obj_prev = index;
    }
    slot->waiter_head = index;
}

/* ------------------------------------------------------------------ */
/* Wake walk                                                           */
/* ------------------------------------------------------------------ */

void ntsync_wake_object(ntsync_region *r, uint32_t obj)
{
    ntsync_slot *slot = ntsync_slot_at(r, obj);
    uint32_t index = slot->waiter_head;
    bool debug = ntsync_debug_enabled();

    while (index != NIL) {
        ntsync_node *node = ntsync_node_at(r, index);
        uint32_t next = node->obj_next;
        uint32_t word = node->wait_word;

        ntsync_node_detach(r, index);

        ntsync_node *head = ntsync_node_at(r, word);
        if (debug) {
            head->wake_ts = ntsync_now_ns(CLOCK_MONOTONIC);
        }
        /* seq is the futex word. The waiter sampled it under the lock
         * before sleeping, so this bump guarantees its FUTEX_WAIT either
         * blocks on the new value or fails with EAGAIN. */
        __atomic_fetch_add(&head->seq, 1u, __ATOMIC_RELEASE);
        syscall(SYS_futex, &head->seq, FUTEX_WAKE, 1, NULL, NULL, 0);

        index = next;
    }
}

/*
 * Deliver a pulse to the waiters already registered on this object, the
 * way the kernel does it under the object lock: an auto-reset event hands
 * its pulse to exactly one waiter, a manual-reset event wakes every
 * registered one. The mark lands on each waiter's own node - a shared
 * state word cannot express "you, specifically, were pulsed", and after the
 * walk nothing observable remains on the slot. Caller holds the region
 * lock.
 */
void ntsync_pulse_deliver(ntsync_region *r, uint32_t obj, bool manual)
{
    ntsync_slot *slot = ntsync_slot_at(r, obj);
    uint32_t index = slot->waiter_head;
    bool debug = ntsync_debug_enabled();

    while (index != NIL) {
        ntsync_node *node = ntsync_node_at(r, index);
        uint32_t next = node->obj_next;
        uint32_t word = node->wait_word;

        node->pulse = 1;
        ntsync_node_detach(r, index);

        ntsync_node *head = ntsync_node_at(r, word);
        if (debug) {
            head->wake_ts = ntsync_now_ns(CLOCK_MONOTONIC);
        }
        __atomic_fetch_add(&head->seq, 1u, __ATOMIC_RELEASE);
        syscall(SYS_futex, &head->seq, FUTEX_WAKE, 1, NULL, NULL, 0);

        if (!manual) {
            break;
        }
        index = next;
    }
}

/*
 * Lock-free fast check followed by a locked wake walk, used by every signal
 * operation.
 *
 * Wine signal traffic is mostly no-op chatter (an event set with nobody
 * waiting), so the common case must not touch the region lock at all: one
 * acquire load of waiter_head decides. The race with a waiter that
 * registers just after our NIL load is closed by the waiter itself, which
 * re-checks acquirability under the lock before sleeping - registration
 * and wake walks are mutually exclusive.
 */
void ntsync_wake_waiters_if_any(ntsync_region *r, uint32_t obj)
{
    ntsync_slot *slot = ntsync_slot_at(r, obj);

    if (ld32(&slot->waiter_head) == NIL) {
        return;
    }
    ntsync_stat_bump(8); /* wake_walks */

    if (ntsync_lock_acquire(r) != 0) {
        return;
    }
    ntsync_wake_object(r, obj);
    ntsync_lock_release(r);
}

/* ------------------------------------------------------------------ */
/* Holder table                                                        */
/* ------------------------------------------------------------------ */

uint32_t ntsync_holder_alloc(ntsync_region *r)
{
    ntsync_header *h = ntsync_hdr(r);
    uint32_t index;

    if (h->holder_free_head != NIL) {
        index = h->holder_free_head;
        ntsync_holders *hs = ntsync_holders_at(r, index);
        h->holder_free_head = hs->next_free;
    } else {
        index = h->holder_fresh;
        if (index >= HOLDER_COUNT) {
            return NIL;
        }
        h->holder_fresh = index + 1;
    }

    ntsync_holders *hs = ntsync_holders_at(r, index);
    memset(hs->pid, 0, sizeof(hs->pid));
    memset(hs->count, 0, sizeof(hs->count));
    hs->len = 0;
    hs->in_use = 1;
    hs->next_free = NIL;
    return index;
}

void ntsync_holder_free(ntsync_region *r, uint32_t index)
{
    ntsync_header *h = ntsync_hdr(r);
    ntsync_holders *hs = ntsync_holders_at(r, index);

    hs->len = 0;
    /* Clear the per-pid hold counts too. holder_alloc() memsets them, so
     * this is not the only thing standing between a freed entry and a stale
     * count - but repair paths hand entries back through here without going
     * through alloc, and a leftover count would be read as "this pid still
     * holds N references" by the next object that lands on the entry. */
    memset(hs->pid, 0, sizeof(hs->pid));
    memset(hs->count, 0, sizeof(hs->count));
    hs->in_use = 0;
    hs->next_free = h->holder_free_head;
    h->holder_free_head = index;
}

/* ------------------------------------------------------------------ */
/* Per-object state packing                                            */
/* ------------------------------------------------------------------ */

uint64_t ntsync_pack_sem(uint32_t count, uint32_t max)
{
    return ((uint64_t)max << 32) | (uint64_t)count;
}

uint64_t ntsync_pack_mutex(uint32_t owner, uint32_t count, bool ownerdead)
{
    uint64_t hi = ((uint64_t)count & 0x7FFFFFFFULL) | ((uint64_t)ownerdead << 31);
    return (hi << 32) | (uint64_t)owner;
}

uint64_t ntsync_pack_event(bool signaled, bool manual)
{
    return ((uint64_t)(manual ? 1u : 0u) << 32) | (uint64_t)(signaled ? 1u : 0u);
}

/*
 * Whether an object is acquirable ("locked" in kernel terms) without
 * mutating it. Lock-free: this is the read-only peek the spin path uses
 * before attempting a real CAS, so that N spinners do not turn one object
 * word into a ping-pong that slows down the owner they are waiting for.
 *
 * Events deliberately answer from the signaled bit alone: pulse delivery is
 * per-waiter (node->pulse), not a shared state, matching the kernel where a
 * pulse wakes the queue and nothing observable survives it.
 */
bool ntsync_is_locked(const ntsync_slot *slot, uint32_t owner)
{
    uint64_t w = ld64(&slot->w0);

    switch (slot->obj_type) {
    case TYPE_SEM:
        return (uint32_t)w > 0;
    case TYPE_MUTEX: {
        uint32_t cur_owner = (uint32_t)w;
        uint32_t count = ((uint32_t)(w >> 32)) & 0x7FFFFFFF;
        return (cur_owner == 0 || cur_owner == owner) && count < 0x7FFFFFFF;
    }
    case TYPE_EVENT:
        return (uint32_t)w != 0;
    default:
        return false;
    }
}

/*
 * Attempt to acquire an object with a lock-free CAS. Returns true and sets
 * *owner_dead_out on success, false when the object is not acquirable.
 */
bool ntsync_try_acquire(ntsync_slot *slot, uint32_t owner, bool *owner_dead_out)
{
    uint64_t old;

    switch (slot->obj_type) {
    case TYPE_SEM:
        for (;;) {
            uint64_t w = ld64(&slot->w0);
            uint32_t count = (uint32_t)w;
            if (count == 0) {
                return false;
            }
            uint32_t max = (uint32_t)(w >> 32);
            if (cas64(&slot->w0, w, ntsync_pack_sem(count - 1, max), &old)) {
                *owner_dead_out = false;
                return true;
            }
        }

    case TYPE_MUTEX:
        for (;;) {
            uint64_t w = ld64(&slot->w0);
            uint32_t cur_owner = (uint32_t)w;
            uint32_t hi = (uint32_t)(w >> 32);
            uint32_t count = hi & 0x7FFFFFFF;
            bool ownerdead = (hi >> 31) != 0;

            if (count >= 0x7FFFFFFF) {
                return false;
            }
            uint64_t next;
            bool report_dead;
            if (cur_owner == 0) {
                /* Free, possibly abandoned: taking it reports the
                 * abandonment exactly once (kernel -EOWNERDEAD) and
                 * clears the flag. */
                next = ntsync_pack_mutex(owner, count + 1, false);
                report_dead = ownerdead;
            } else if (cur_owner == owner) {
                /* Recursive self-acquire. */
                next = ntsync_pack_mutex(owner, count + 1, ownerdead);
                report_dead = false;
            } else {
                return false;
            }
            if (cas64(&slot->w0, w, next, &old)) {
                *owner_dead_out = report_dead;
                return true;
            }
        }

    case TYPE_EVENT: {
        uint64_t w = ld64(&slot->w0);
        if ((uint32_t)w == 0) {
            return false;
        }
        if ((uint32_t)(w >> 32) == 0) {
            /* Auto-reset: claim it. */
            if (cas64(&slot->w0, w, w & ~1ULL, &old)) {
                *owner_dead_out = false;
                return true;
            }
            return false;
        }
        /* Manual-reset: stays signaled, nothing to consume. */
        *owner_dead_out = false;
        return true;
    }

    default:
        return false;
    }
}

/*
 * Undo a try_acquire (wait-all rollback).
 *
 * Mutex state is restored wholesale because we own it and nobody else can
 * mutate it. A semaphore count is incremented back rather than restored, so
 * a concurrent release is not lost. An auto-reset event is re-signaled.
 */
void ntsync_rollback_acquire(ntsync_slot *slot, uint32_t owner, bool owner_dead_was)
{
    uint64_t old;

    switch (slot->obj_type) {
    case TYPE_SEM:
        for (;;) {
            uint64_t w = ld64(&slot->w0);
            uint32_t count = (uint32_t)w;
            uint32_t max = (uint32_t)(w >> 32);
            if (cas64(&slot->w0, w, ntsync_pack_sem(count + 1, max), &old)) {
                return;
            }
        }

    case TYPE_MUTEX:
        for (;;) {
            uint64_t w = ld64(&slot->w0);
            uint32_t count = ((uint32_t)(w >> 32)) & 0x7FFFFFFF;
            uint64_t next;
            if (count == 1) {
                /* We hold the only reference: restore the empty state. */
                next = ntsync_pack_mutex(0, 0, owner_dead_was);
            } else {
                /* Recursive self-acquire: drop one level. */
                bool od = ((uint32_t)(w >> 32) >> 31) != 0;
                next = ntsync_pack_mutex(owner, count - 1, od);
            }
            if (cas64(&slot->w0, w, next, &old)) {
                return;
            }
        }

    case TYPE_EVENT:
        for (;;) {
            uint64_t w = ld64(&slot->w0);
            /* Only auto-reset events were mutated (signaled 1 -> 0). */
            if ((uint32_t)(w >> 32) == 0 && (uint32_t)w == 0) {
                if (cas64(&slot->w0, w, w | 1ULL, &old)) {
                    return;
                }
            } else {
                return;
            }
        }

    default:
        return;
    }
}
