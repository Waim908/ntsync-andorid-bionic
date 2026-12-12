/*
 * ntsync-android-bionic - object operations and the exported C ABI.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Every function returns 0 or a negative errno, exactly like the kernel
 * ioctls, so the caller in Wine's dlls/ntdll/unix/sync.c can drop the ioctl
 * wrapper and call these directly.
 *
 * Signal operations (sem_release, event_set/reset, mutex_unlock/kill) are
 * lock-free CAS loops: they change one packed u64 and then walk the waiter
 * list only if it is non-empty. That is what makes the common Wine pattern -
 * signal an object nobody is waiting on - cost one atomic read.
 */
#include <string.h>
#include <unistd.h>

#include "ntsync_internal.h"

/* ------------------------------------------------------------------ */
/* Region initialization                                               */
/* ------------------------------------------------------------------ */

int32_t ntsync_init(const char *path)
{
    int err = ntsync_region_init_explicit(path);
    return err == 0 ? 0 : -err;
}

/* ------------------------------------------------------------------ */
/* Object creation                                                     */
/* ------------------------------------------------------------------ */

/*
 * Allocate a slot, sweeping dead processes' objects first if the table is
 * full. Caller holds the region lock.
 */
static uint32_t alloc_slot_or_sweep(ntsync_region *r)
{
    uint32_t handle = ntsync_alloc_slot(r);
    if (handle != NIL) {
        return handle;
    }
    if (ntsync_sweep_dead_locked(r) > 0) {
        return ntsync_alloc_slot(r);
    }
    return NIL;
}

int32_t ntsync_create_sem(uint32_t *out_handle, const struct ntsync_sem_args *args)
{
    if (out_handle == NULL || args == NULL) {
        return -EFAULT;
    }
    if (args->count > args->max) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    uint32_t handle = alloc_slot_or_sweep(r);
    if (handle == NIL) {
        ntsync_lock_release(r);
        return -ENOMEM;
    }
    ntsync_slot_publish(r, handle, TYPE_SEM, ntsync_pack_sem(args->count, args->max));
    ntsync_lock_release(r);
    *out_handle = handle;
    return 0;
}

int32_t ntsync_create_mutex(uint32_t *out_handle, const struct ntsync_mutex_args *args)
{
    if (out_handle == NULL || args == NULL) {
        return -EFAULT;
    }
    /* An owned mutex must have a recursion count, and a free one must not. */
    if ((args->owner == 0) != (args->count == 0) || args->count > 0x7FFFFFFF) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    uint32_t handle = alloc_slot_or_sweep(r);
    if (handle == NIL) {
        ntsync_lock_release(r);
        return -ENOMEM;
    }
    ntsync_slot_publish(r, handle, TYPE_MUTEX,
                        ntsync_pack_mutex(args->owner, args->count, false));
    ntsync_lock_release(r);
    *out_handle = handle;
    return 0;
}

int32_t ntsync_create_event(uint32_t *out_handle, const struct ntsync_event_args *args)
{
    if (out_handle == NULL || args == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    uint32_t handle = alloc_slot_or_sweep(r);
    if (handle == NIL) {
        ntsync_lock_release(r);
        return -ENOMEM;
    }
    ntsync_slot_publish(r, handle, TYPE_EVENT,
                        ntsync_pack_event(args->signaled != 0, args->manual != 0));
    ntsync_lock_release(r);
    *out_handle = handle;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Holder bookkeeping                                                  */
/* ------------------------------------------------------------------ */

/* Forward declarations: the lifecycle calls below are the public entry
 * points and sit above the helpers, as the rest of this file is ordered
 * by exported API. */
static void holder_add_locked(ntsync_region *r, ntsync_slot *slot, uint32_t pid);
static void holder_remove_locked(ntsync_region *r, ntsync_slot *slot, uint32_t pid);
static void free_slot_locked(ntsync_region *r, ntsync_slot *slot, uint32_t index);

/*
 * Drop the caller's hold on an object. The object dies only when its last
 * reference goes away, exactly like close() on the kernel driver's fd: one
 * process closing its handle must not destroy an object another process is
 * still waiting on or signalling.
 *
 * `handle` arrives from ntsync_create_*, ntsync_dup or ntsync_retain; each
 * of those added exactly one reference, so each needs exactly one close.
 */
int32_t ntsync_close(uint32_t handle)
{
    if ((handle & INDEX_MASK) == 0) {
        return -EINVAL; /* slot 0 is reserved (TYPE_RESERVED) */
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL) {
        ntsync_lock_release(r);
        return -EINVAL;
    }
    holder_remove_locked(r, slot, (uint32_t)getpid());
    if (slot->refcount == 0) {
        free_slot_locked(r, slot, handle & INDEX_MASK);
    }
    /* A non-zero count here with a dead creator is deliberately left to the
     * sweep: proving liveness is a kill(2), and probing it while holding the
     * region lock would stall every other process's ntsync call for the
     * length of a syscall. Reclaiming that case is what ntsync_sweep_dead
     * exists for, and a slot that waits a sweep before being reused costs
     * nothing but a delayed free. */
    ntsync_lock_release(r);
    return 0;
}

/*
 * Add one reference to an object this process already holds, the way dup()
 * adds a reference to an fd. Needed because NT lets one process open or
 * duplicate a second handle to an object it already has: without this,
 * closing either handle would drop the only reference the process had.
 */
int32_t ntsync_dup(uint32_t handle, uint32_t *out_handle)
{
    if (out_handle == NULL) {
        return -EFAULT;
    }
    if ((handle & INDEX_MASK) == 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL) {
        ntsync_lock_release(r);
        return -EINVAL;
    }
    holder_add_locked(r, slot, (uint32_t)getpid());
    ntsync_lock_release(r);
    *out_handle = handle;
    return 0;
}

/*
 * Record one more hold by `pid` on `slot`.
 *
 * A handle can outlive the process that created it: wineserver relays
 * objects to other processes, and userspace has no fd-close hook, so without
 * this the sweep reaps a relayed object as soon as its creator exits. Call it
 * when a handle arrives from elsewhere and once more for every additional
 * copy this process keeps.
 *
 * The entry counts holds per process rather than just naming the process:
 * NT lets one process hold several handles to one object, and each NtClose
 * has to drop exactly one of them. `slot->refcount` is the region-wide total
 * and is what decides when the slot is freed. Caller holds the region lock.
 */
static void holder_add_locked(ntsync_region *r, ntsync_slot *slot, uint32_t pid)
{
    /* The creator's holds live in refcount alone: its liveness is already
     * tracked by slot->pid, so a holder entry would be redundant. */
    if (pid == slot->pid) {
        slot->refcount++;
        return;
    }

    if (slot->holders_idx == NIL) {
        uint32_t idx = ntsync_holder_alloc(r);
        if (idx == NIL) {
            /* No holder entry available. Count the hold anyway: the object
             * then stays alive on its creator's liveness, which is what the
             * pre-retain behavior did, and it can never be freed under a
             * user we failed to record. */
            slot->refcount++;
            return;
        }
        slot->holders_idx = idx;
    }

    ntsync_holders *hs = ntsync_holders_at(r, slot->holders_idx);
    uint32_t len = hs->len & ~HOLDER_OVERFLOW;

    for (uint32_t i = 0; i < len && i < MAX_HOLDERS; i++) {
        if (hs->pid[i] == pid) {
            hs->count[i]++;
            slot->refcount++;
            return;
        }
    }
    if (len >= MAX_HOLDERS) {
        /* Out of room: keep the object alive forever rather than risk
         * freeing it while an untracked holder still uses it. */
        hs->len |= HOLDER_OVERFLOW;
        slot->refcount++;
        return;
    }
    hs->pid[len] = pid;
    hs->count[len] = 1;
    hs->len = (len + 1) | (hs->len & HOLDER_OVERFLOW);
    slot->refcount++;
}

/* Drop one hold by `pid` and one region-wide reference with it. */
static void holder_remove_locked(ntsync_region *r, ntsync_slot *slot, uint32_t pid)
{
    if (pid == slot->pid) {
        if (slot->refcount > 0) {
            slot->refcount--;
        }
        return;
    }
    if (slot->holders_idx == NIL) {
        return;
    }
    ntsync_holders *hs = ntsync_holders_at(r, slot->holders_idx);
    uint32_t len = hs->len & ~HOLDER_OVERFLOW;

    for (uint32_t i = 0; i < len && i < MAX_HOLDERS; i++) {
        if (hs->pid[i] == pid) {
            if (hs->count[i] > 1) {
                hs->count[i]--;
                if (slot->refcount > 0) {
                    slot->refcount--;
                }
                return;
            }
            uint32_t last = (len < MAX_HOLDERS ? len : MAX_HOLDERS) - 1;
            hs->pid[i] = hs->pid[last];
            hs->count[i] = hs->count[last];
            hs->pid[last] = 0;
            hs->count[last] = 0;
            hs->len = (last) | (hs->len & HOLDER_OVERFLOW);
            if (slot->refcount > 0) {
                slot->refcount--;
            }
            return;
        }
    }
}

/*
 * Free a slot whose reference count reached zero. This is the only place an
 * object disappears while processes may still be inside the library, so it
 * announces the edge on the doorbell (poll consumers re-validate by handle)
 * and wakes waiters so they fail with -EINVAL instead of sleeping on an
 * object that no longer exists. Caller holds the region lock.
 */
static void free_slot_locked(ntsync_region *r, ntsync_slot *slot, uint32_t index)
{
    uint32_t h_idx = slot->holders_idx;

    slot->holders_idx = NIL;
    slot->refcount = 0;
    st32(&slot->state, SLOT_FREE);
    slot->generation = slot->generation + 1;
    if (h_idx != NIL) {
        ntsync_holder_free(r, h_idx);
    }
    ntsync_doorbell(r, index);
    ntsync_wake_object(r, index);
}


/*
 * Take one hold on `handle` for the calling process.
 *
 * Call this when a handle arrives from another process (wineserver relays
 * objects) and once per additional copy this process keeps. Each call adds
 * one reference and needs one matching ntsync_release or ntsync_close.
 */
int32_t ntsync_retain(uint32_t handle)
{
    if ((handle & INDEX_MASK) == 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL) {
        ntsync_lock_release(r);
        return -EINVAL;
    }
    holder_add_locked(r, slot, (uint32_t)getpid());
    ntsync_lock_release(r);
    return 0;
}

/*
 * Drop one hold without destroying the object, even if it was the last one.
 * Used by a side that only stops tracking an object its creator still owns;
 * ntsync_close is the emptying counterpart.
 */
int32_t ntsync_release(uint32_t handle)
{
    if ((handle & INDEX_MASK) == 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL) {
        ntsync_lock_release(r);
        return -EINVAL;
    }
    holder_remove_locked(r, slot, (uint32_t)getpid());
    /* The slot is left alone even at zero references: the caller asked to
     * drop its own hold, not to destroy what the creator may still own. An
     * object nobody holds any more is reclaimed by the sweep once its
     * creator is gone. */
    ntsync_lock_release(r);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Semaphores                                                          */
/* ------------------------------------------------------------------ */

int32_t ntsync_sem_release(uint32_t handle, uint32_t *count)
{
    if (count == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_SEM) {
        return -EINVAL;
    }

    uint32_t add = *count;
    uint64_t old;
    for (;;) {
        ntsync_stat_bump(7); /* signal_ops */
        uint64_t w = ld64(&slot->w0);
        uint32_t cur = (uint32_t)w;
        uint32_t max = (uint32_t)(w >> 32);
        /* Overflow leaves the state untouched (kernel -EOVERFLOW). */
        if (add > max - cur) {
            return -EOVERFLOW;
        }
        if (cas64(&slot->w0, w, ntsync_pack_sem(cur + add, max), &old)) {
            if (cur == 0) {
                ntsync_doorbell(r, handle & INDEX_MASK); /* edge: empty -> tokens */
            }
            ntsync_wake_waiters_if_any(r, handle & INDEX_MASK);
            *count = cur;
            return 0;
        }
    }
}

int32_t ntsync_sem_read(uint32_t handle, struct ntsync_sem_args *args)
{
    if (args == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_SEM) {
        return -EINVAL;
    }
    uint64_t w = ld64(&slot->w0);
    args->count = (uint32_t)w;
    args->max = (uint32_t)(w >> 32);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Events                                                              */
/* ------------------------------------------------------------------ */

int32_t ntsync_event_set(uint32_t handle, uint32_t *prev)
{
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_EVENT) {
        return -EINVAL;
    }

    ntsync_stat_bump(7);
    uint64_t old;
    for (;;) {
        uint64_t w = ld64(&slot->w0);
        if ((uint32_t)w != 0) {
            if (prev != NULL) {
                *prev = (uint32_t)w;
            }
            return 0;
        }
        if (cas64(&slot->w0, w, w | 1ULL, &old)) {
            ntsync_doorbell(r, handle & INDEX_MASK); /* edge: unsignaled -> signaled */
            break;
        }
    }
    ntsync_wake_waiters_if_any(r, handle & INDEX_MASK);
    if (prev != NULL) {
        *prev = 0;
    }
    return 0;
}

int32_t ntsync_event_reset(uint32_t handle, uint32_t *prev)
{
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_EVENT) {
        return -EINVAL;
    }

    ntsync_stat_bump(7);
    uint64_t old;
    for (;;) {
        uint64_t w = ld64(&slot->w0);
        if ((uint32_t)w == 0) {
            if (prev != NULL) {
                *prev = 0;
            }
            return 0;
        }
        if (cas64(&slot->w0, w, w & ~1ULL, &old)) {
            if (prev != NULL) {
                *prev = (uint32_t)w;
            }
            return 0;
        }
    }
}

int32_t ntsync_event_pulse(uint32_t handle, uint32_t *prev)
{
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    /* Rare and awkward for the packed-state fast path (two words are
     * involved), so it runs under the region lock, like the kernel's pulse
     * under wait_all_lock. */
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_EVENT) {
        ntsync_lock_release(r);
        return -EINVAL;
    }

    ntsync_stat_bump(7);
    uint64_t w = ld64(&slot->w0);
    uint32_t was = (uint32_t)w;
    bool manual = ((uint32_t)(w >> 32)) != 0;
    /* Kernel pulse semantics: clear the signaled bit and deliver straight
     * to the waiters queued right now - one for an auto-reset event, every
     * one for a manual. Nothing observable survives the pulse: a late
     * joiner sees an unsignaled event, like the driver. The d counter is
     * diagnostic only. */
    st64(&slot->w0, w & ~1ULL);
    st64(&slot->d, ld64(&slot->d) + 1);
    ntsync_doorbell(r, handle & INDEX_MASK);
    ntsync_pulse_deliver(r, handle & INDEX_MASK, manual);
    ntsync_lock_release(r);

    if (prev != NULL) {
        *prev = was;
    }
    return 0;
}

int32_t ntsync_event_read(uint32_t handle, struct ntsync_event_args *args)
{
    if (args == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_EVENT) {
        return -EINVAL;
    }
    uint64_t w = ld64(&slot->w0);
    args->manual = (uint32_t)(w >> 32);
    args->signaled = (uint32_t)w;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Mutexes                                                             */
/* ------------------------------------------------------------------ */

int32_t ntsync_mutex_unlock(uint32_t handle, struct ntsync_mutex_args *args)
{
    if (args == NULL) {
        return -EFAULT;
    }
    uint32_t owner = args->owner;
    if (owner == 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_MUTEX) {
        return -EINVAL;
    }

    ntsync_stat_bump(7);
    uint64_t old;
    for (;;) {
        uint64_t w = ld64(&slot->w0);
        uint32_t cur_owner = (uint32_t)w;
        uint32_t hi = (uint32_t)(w >> 32);
        uint32_t count = hi & 0x7FFFFFFF;
        bool ownerdead = (hi >> 31) != 0;

        if (cur_owner != owner) {
            return -EPERM;
        }
        bool freed = (count == 1);
        uint64_t next = ntsync_pack_mutex(freed ? 0 : owner, count - 1, ownerdead);
        if (cas64(&slot->w0, w, next, &old)) {
            if (freed) {
                ntsync_doorbell(r, handle & INDEX_MASK); /* edge: locked -> free */
                ntsync_wake_waiters_if_any(r, handle & INDEX_MASK);
            }
            args->count = count;
            return 0;
        }
    }
}

int32_t ntsync_mutex_kill(uint32_t handle, uint32_t owner)
{
    if (owner == 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_MUTEX) {
        return -EINVAL;
    }

    ntsync_stat_bump(7);
    uint64_t old;
    for (;;) {
        uint64_t w = ld64(&slot->w0);
        if ((uint32_t)w != owner) {
            return -EPERM;
        }
        if (cas64(&slot->w0, w, ntsync_pack_mutex(0, 0, true), &old)) {
            ntsync_doorbell(r, handle & INDEX_MASK); /* abandoned is acquirable */
            ntsync_wake_waiters_if_any(r, handle & INDEX_MASK);
            return 0;
        }
    }
}

int32_t ntsync_mutex_read(uint32_t handle, struct ntsync_mutex_args *args)
{
    if (args == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL || slot->obj_type != TYPE_MUTEX) {
        return -EINVAL;
    }
    uint64_t w = ld64(&slot->w0);
    uint32_t hi = (uint32_t)(w >> 32);
    args->count = hi & 0x7FFFFFFF;
    args->owner = (uint32_t)w;
    return (hi >> 31) != 0 ? -EOWNERDEAD : 0;
}

/* ------------------------------------------------------------------ */
/* Waits                                                               */
/* ------------------------------------------------------------------ */

static int32_t do_wait(struct ntsync_wait_args *args, bool all)
{
    if (args == NULL) {
        return -EFAULT;
    }
    /* Kernel setup_wait validation, order included: pad and unknown flag
     * bits are rejected before anything else is looked at, owner must be
     * non-zero even when the set holds no mutex, count 0 is a valid wait. */
    if (args->pad != 0 || (args->flags & ~NTSYNC_WAIT_REALTIME) != 0) {
        return -EINVAL;
    }
    if (args->owner == 0 || args->count > NTSYNC_MAX_WAIT_COUNT) {
        return -EINVAL;
    }
    const uint32_t *objs = (const uint32_t *)(uintptr_t)args->objs;
    if (objs == NULL && args->count > 0) {
        return -EFAULT;
    }

    uint32_t handles[NTSYNC_MAX_WAIT_COUNT];
    uint32_t count = args->count;
    if (count > 0) {
        memcpy(handles, objs, (size_t)count * sizeof(uint32_t));
    }

    bool realtime = (args->flags & NTSYNC_WAIT_REALTIME) != 0;
    bool has_timeout = (args->timeout != UINT64_MAX);
    int64_t timeout_ns = 0;
    if (has_timeout) {
        uint64_t now = ntsync_now_ns(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC);
        timeout_ns = args->timeout > now ? (int64_t)(args->timeout - now) : 0;
    }

    ntsync_wait_result res =
        all ? ntsync_engine_wait_all(handles, count, args->owner, has_timeout, timeout_ns,
                                     realtime, args->alert)
            : ntsync_engine_wait_any(handles, count, args->owner, has_timeout, timeout_ns,
                                     realtime, args->alert);

    switch (res.kind) {
    case NTSYNC_WAIT_SIGNALED:
        args->index = res.index;
        return res.owner_dead ? -EOWNERDEAD : 0;
    case NTSYNC_WAIT_TIMEOUT:
        return -ETIMEDOUT;
    default:
        return -EINVAL;
    }
}

int32_t ntsync_wait_any(struct ntsync_wait_args *args)
{
    return do_wait(args, false);
}

int32_t ntsync_wait_all(struct ntsync_wait_args *args)
{
    return do_wait(args, true);
}

/* ------------------------------------------------------------------ */
/* Doorbell fds (poll-able view for a wineserver select loop)          */
/* ------------------------------------------------------------------ */

/*
 * A doorbell is a process-local eventfd bound to one slot: it receives one
 * token on every edge that makes the object satisfiable (see fdtable.c).
 * The object identity in this library stays the u32 handle; the fd exists
 * only so that a poll()/select() based wait loop - wineserver's shape -
 * can notice transitions it does not perform itself. The kernel driver has
 * no equivalent (its object fds are not pollable); nothing in Wine may
 * read, write or steal tokens from these fds except through the library.
 */

int32_t ntsync_obj_fd(uint32_t handle, int *out_fd)
{
    if (out_fd == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL) {
        return -EINVAL;
    }

    uint32_t index = handle & INDEX_MASK;
    int stored = ntsync_fdtable_ref(index, slot->generation, -1);
    if (stored >= 0) {
        /* Already bound in this process: one reference per caller, all
         * sharing the stored number. */
        *out_fd = stored;
        return 0;
    }
    return ntsync_doorbell_open(r, slot, index, out_fd);
}

int32_t ntsync_bind_fd(int fd, uint32_t handle)
{
    if (fd < 0) {
        return -EINVAL;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL) {
        return -EINVAL;
    }
    int stored = ntsync_fdtable_ref(handle & INDEX_MASK, slot->generation, fd);
    return stored < 0 ? stored : 0;
}

int32_t ntsync_unbind_fd(uint32_t handle)
{
    uint32_t index = handle & INDEX_MASK;
    if (index == 0) {
        return -EINVAL;
    }
    int refs = ntsync_fdtable_unref(index);
    return refs < 0 ? refs : 0;
}

/* ------------------------------------------------------------------ */
/* Non-blocking acquire (poll-then-acquire consumer half)              */
/* ------------------------------------------------------------------ */

int32_t ntsync_try_wait(uint32_t count, const uint32_t *objs, uint32_t all,
                        uint32_t owner, uint32_t *index, uint32_t *owner_dead)
{
    if (objs == NULL && count > 0) {
        return -EFAULT;
    }
    if (index == NULL) {
        return -EFAULT;
    }
    ntsync_wait_result res = ntsync_engine_try(objs, count, owner, all != 0);
    switch (res.kind) {
    case NTSYNC_WAIT_SIGNALED:
        *index = res.index;
        if (owner_dead != NULL) {
            *owner_dead = res.owner_dead ? 1 : 0;
        }
        return res.owner_dead ? -EOWNERDEAD : 0;
    case NTSYNC_WAIT_TIMEOUT:
        return -ETIMEDOUT;
    default:
        return -EINVAL;
    }
}

int32_t ntsync_obj_seq(uint32_t handle, uint64_t *out_seq)
{
    if (out_seq == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    ntsync_slot *slot = ntsync_slot_by_handle(r, handle);
    if (slot == NULL) {
        return -EINVAL;
    }
    *out_seq = slot->obj_type == TYPE_EVENT ? ld64(&slot->d) : 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Region identity                                                     */
/* ------------------------------------------------------------------ */

int32_t ntsync_region_nonce(uint32_t *out)
{
    if (out == NULL) {
        return -EFAULT;
    }
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    *out = ntsync_hdr(r)->nonce;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Maintenance and diagnostics                                         */
/* ------------------------------------------------------------------ */

int32_t ntsync_sweep_dead(void)
{
    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return -EINVAL;
    }
    int err = ntsync_lock_acquire(r);
    if (err != 0) {
        return -err;
    }
    uint32_t freed = ntsync_sweep_dead_locked(r);
    ntsync_lock_release(r);
    return (int32_t)freed;
}

int32_t ntsync_debug_stats(char *out, uint32_t out_len)
{
    if (out == NULL || out_len == 0) {
        return -EINVAL;
    }
    int err = ntsync_diag_format(out, out_len);
    return err == 0 ? 0 : -err;
}
