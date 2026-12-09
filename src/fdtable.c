/*
 * ntsync-android-bionic - process-local doorbell fd table.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * A doorbell fd is a plain eventfd bound to a slot index inside one process.
 * It exists so that a poll()/select() based consumer - the one shape of
 * waiter a single-threaded wineserver event loop can host - can observe
 * transitions of shared objects it does not itself perform. The kernel
 * ntsync driver has no answer for this (its object fds are not pollable),
 * so this is a userspace addition, and deliberately the only fd-shaped
 * surface: object identity inside the library stays a u32 handle.
 *
 * Semantics: monotonic token per edge. Every state transition that makes an
 * object satisfiable writes exactly one token, after the CAS that created
 * the edge. A consumer drains the fd after POLLIN, re-checks each object it
 * waits on, and acquires through ntsync_try_wait. Consequences:
 *
 *   - a token seen while the object is already unsatisfiable is harmless
 *     (one wasted re-check, the same as an esync spurious wake);
 *   - an edge with no token cannot happen in a bound process, because the
 *     write follows the state store in the same thread;
 *   - a process that never bound a fd writes nothing, so a consumer must
 *     also use a finite poll timeout as a re-check heartbeat whenever
 *     unbound writers are possible. Under Wine every writer is bound (the
 *     server binds at object creation, clients act only on handles they
 *     fetched themselves), so the heartbeat is a safety net, not a
 *     requirement.
 *
 * Locking order: the region lock may be held across a table lock (close,
 * sweep, locked rollback), never the other way around. The table lock is
 * only ever held across a lookup and one eventfd write.
 *
 * The table is process-local: the same slot has independent fd numbers per
 * process (a creator's fd may be relayed to another process over SCM_RIGHTS
 * - the receiver's bind() call then stores its own number for the same
 * description). Reference counting: each ntsync_obj_fd()/ntsync_bind_fd()
 * is one reference; the last unbind closes the fd number. Rebinding with a
 * different slot generation replaces the entry: the incoming fd wins and
 * the stale one is closed. A redundant bind of the same description closes
 * the *new* fd number and keeps the stored one.
 *
 * All entry mutation happens under one process-local mutex. The doorbell
 * write takes it too: a lock-free read of the fd number could write into a
 * reused descriptor between an unbind's close() and the write.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "ntsync_internal.h"

struct fdentry {
    int fd;         /* -1 when unbound */
    uint32_t gen;
    uint32_t refs;
};

static struct fdentry g_fdtab[SLOT_COUNT];
static pthread_mutex_t g_fdtab_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool g_fdtab_inited;

static void fdtable_init_locked(void)
{
    if (!g_fdtab_inited) {
        for (uint32_t i = 0; i < SLOT_COUNT; i++) {
            g_fdtab[i].fd = -1;
        }
        g_fdtab_inited = true;
    }
}

/* Slot 0 is the reserved sentinel and never nameable. */
static bool index_ok(uint32_t index)
{
    return index != 0 && index < SLOT_COUNT;
}

/*
 * fd == -1 means "reference an existing binding only": -ENOENT when the
 * slot has none. A successful call takes ownership of `fd` in every
 * outcome: when a binding for this generation is already there, the
 * incoming number is a redundant alias of the same description (an SCM
 * arrival, or a racing second creator) and is closed here; a stale
 * generation is replaced and its old number closed here. Both closes run
 * after the unlock, of numbers this call exclusively owns, so no other
 * thread can hand them out meanwhile.
 *
 * Pairing rule for integrators: every ref (obj_fd/bind) needs an unref with
 * the same handle before the slot can be recycled. Under Wine the
 * wineserver's NT refcount serializes that: consumers drop their reference
 * at NtClose, the server destroys the object only after the last handle.
 */
int ntsync_fdtable_ref(uint32_t index, uint32_t gen, int fd)
{
    int close_a = -1, close_b = -1;
    int stored = -ENOENT;

    if (!index_ok(index) || fd < -1) {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_fdtab_mutex);
    fdtable_init_locked();

    struct fdentry *e = &g_fdtab[index];
    if (e->fd >= 0 && e->gen != gen) {
        close_a = e->fd;
        e->fd = -1;
        e->refs = 0;
    }
    if (e->fd >= 0) {
        if (fd >= 0 && fd != e->fd) {
            close_b = fd;
        }
        e->refs++;
        stored = e->fd;
    } else if (fd >= 0) {
        e->fd = fd;
        e->gen = gen;
        e->refs = 1;
        stored = fd;
    }
    pthread_mutex_unlock(&g_fdtab_mutex);

    if (close_a >= 0) {
        close(close_a);
    }
    if (close_b >= 0) {
        close(close_b);
    }
    return stored;
}

/*
 * Drop one reference; close the stored number at zero. Deliberately not
 * generation-checked: the unbind that follows an object's close must still
 * release this process's fd even though ntsync_close already bumped the
 * generation. (A replacement by ntsync_fdtable_ref resets refs to 0, so an
 * unbalanced stale unbind can only under-count, never close a live entry -
 * the pairing rule above is what keeps the two straight.)
 */
int ntsync_fdtable_unref(uint32_t index)
{
    int close_me = -1;
    int refs = -1;

    if (!index_ok(index)) {
        return -EINVAL;
    }

    pthread_mutex_lock(&g_fdtab_mutex);
    fdtable_init_locked();

    struct fdentry *e = &g_fdtab[index];
    if (e->fd >= 0) {
        if (--e->refs == 0) {
            close_me = e->fd;
            e->fd = -1;
            e->gen = 0;
            refs = 0;
        } else {
            refs = (int)e->refs;
        }
    }
    pthread_mutex_unlock(&g_fdtab_mutex);

    if (close_me >= 0) {
        close(close_me);
    }
    return refs;
}

int ntsync_fdtable_get(uint32_t index, uint32_t gen)
{
    int fd = -1;

    if (!index_ok(index)) {
        return -1;
    }
    pthread_mutex_lock(&g_fdtab_mutex);
    if (g_fdtab_inited) {
        struct fdentry *e = &g_fdtab[index];
        if (e->fd >= 0 && (gen == 0 || e->gen == gen)) {
            fd = e->fd;
        }
    }
    pthread_mutex_unlock(&g_fdtab_mutex);
    return fd;
}

void ntsync_doorbell(ntsync_region *r, uint32_t index)
{
    static const uint64_t token = 1;

    if (!index_ok(index)) {
        return;
    }

    pthread_mutex_lock(&g_fdtab_mutex);
    int fd = g_fdtab_inited ? g_fdtab[index].fd : -1;
    /* Write under the table lock so the number cannot be closed and reused
     * underneath us. EAGAIN means the counter is saturated, which still
     * reads as "plenty armed": success. */
    if (fd >= 0) {
        ssize_t n = write(fd, &token, sizeof(token));
        (void)n;
    }
    pthread_mutex_unlock(&g_fdtab_mutex);

    (void)r;
}

/* Satisfiability of the object as it would be seen by a poll consumer that
 * has no particular mutex owner claim (owner 0 = "anonymous acquirer", the
 * free/unlocked state). */
static bool slot_self_satisfiable(const ntsync_slot *slot)
{
    uint64_t w = ld64(&slot->w0);

    switch (slot->obj_type) {
    case TYPE_SEM:
        return (uint32_t)w > 0;
    case TYPE_MUTEX:
        return (uint32_t)w == 0 && (((uint32_t)(w >> 32)) & 0x7FFFFFFFu) == 0;
    case TYPE_EVENT:
        return (uint32_t)w != 0;
    default:
        return false;
    }
}

int32_t ntsync_doorbell_open(ntsync_region *r, ntsync_slot *slot, uint32_t index, int *out_fd)
{
    static const uint64_t token = 1;

    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }

    int bound = ntsync_fdtable_ref(index, slot->generation, fd);
    if (bound < 0) {
        close(fd);
        return bound;
    }
    /* Seed only a freshly created entry whose object is already
     * satisfiable. A ref that hit an existing binding needs nothing: its
     * tokens already cover every edge since creation. */
    if (bound == fd && slot_self_satisfiable(slot)) {
        ssize_t n = write(bound, &token, sizeof(token));
        (void)n; /* EAGAIN = already armed, fine */
    }
    *out_fd = bound;
    (void)r;
    return 0;
}
