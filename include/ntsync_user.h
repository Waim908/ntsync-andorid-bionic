/*
 * Userspace ntsync library for Android - C API.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as
 * published by the Free Software Foundation, version 3 only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <https://www.gnu.org/licenses/>.
 *
 * Mirrors the Linux /dev/ntsync ioctl interface (include/uapi/linux/ntsync.h)
 * with u32 handles in place of kernel fds. All functions return 0 on success
 * or a negative errno, exactly like the kernel ioctls.
 *
 * Objects live in a file-backed shared mapping and are cross-process: any
 * process that opens the same region path sees the same handles. Waits use
 * futexes on the shared pages.
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 */
#ifndef NTSYNC_USER_H
#define NTSYNC_USER_H

#include <stdint.h>

/* Every exported function is explicitly default-visible: the library is
 * compiled with -fvisibility=hidden and a version script, so internals never
 * leak into the dynamic symbol table. */
#if defined(__GNUC__) || defined(__clang__)
#define NTSYNC_API __attribute__((visibility("default")))
#else
#define NTSYNC_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct ntsync_sem_args {
    uint32_t count;
    uint32_t max;
};

struct ntsync_mutex_args {
    uint32_t owner;
    uint32_t count;
};

struct ntsync_event_args {
    uint32_t manual;
    uint32_t signaled;
};

#define NTSYNC_WAIT_REALTIME 0x1

struct ntsync_wait_args {
    /* Absolute timeout in ns; CLOCK_MONOTONIC, or CLOCK_REALTIME if
     * NTSYNC_WAIT_REALTIME is set. UINT64_MAX = infinite. */
    uint64_t timeout;
    /* Pointer to an array of `count` uint32_t handles. */
    uint64_t objs;
    uint32_t count;
    /* Out: index of the object that satisfied the wait. */
    uint32_t index;
    uint32_t flags;
    /* In: owner tid used to acquire mutexes. */
    uint32_t owner;
    /* In: optional alert event handle (0 = none); aborts the wait, which
     * then returns success with index == count. */
    uint32_t alert;
    uint32_t pad;
};

#define NTSYNC_MAX_WAIT_COUNT 64

/* Wine integration: wineserver reports userspace ntsync to clients by
 * putting this sentinel in the inproc_device field of the init_first_thread
 * reply, and passes object handles in the fsync_shm_idx reply field instead
 * of SCM_RIGHTS fd passing. */
#define NTSYNC_ANDROID_USED_BY_SERVER 0x7eadfe01

/* Initialize the shared region. `path` may be NULL to use $NTSYNC_SHM or
 * $TMPDIR/ntsync_userspace.shm (the caller must export TMPDIR); a layout
 * version is inserted before the ".shm" extension
 * (ntsync_userspace.vN.shm). Idempotent; all other functions
 * auto-initialize on first use. */
NTSYNC_API int32_t ntsync_init(const char *path);

/* Random id of the region this process attached to. A handle names a slot
 * in one region; two processes on different files (a $TMPDIR mismatch, an
 * unlink/recreate race) share handle numbers by accident, not by meaning.
 * Compare nonces when a handle arrives from another process and treat a
 * mismatch as fatal for that handle (do not use it, do not guess):
 * silently operating on the wrong slot is worse than a failed wait. */
NTSYNC_API int32_t ntsync_region_nonce(uint32_t *out);

/* Free all objects whose creator process no longer exists. Userspace has no
 * fd-close-on-death hook, so a launcher/server should call this after a
 * process exits. Returns the number of freed objects or a negative errno. */
NTSYNC_API int32_t ntsync_sweep_dead(void);

/* Create objects. Return 0 and store the handle, or a negative errno.
 * Handles are never 0: slot 0 is permanently reserved because 0 is the
 * "no alert" sentinel in ntsync_wait_args.alert. */
NTSYNC_API int32_t ntsync_create_sem(uint32_t *out_handle, const struct ntsync_sem_args *args);
NTSYNC_API int32_t ntsync_create_mutex(uint32_t *out_handle, const struct ntsync_mutex_args *args);
NTSYNC_API int32_t ntsync_create_event(uint32_t *out_handle, const struct ntsync_event_args *args);

/* Drop one reference to an object. The object is destroyed only when its
 * last reference goes away, exactly like close() on the kernel driver's fd:
 * one process closing a handle must not destroy an object another process is
 * still waiting on. Returns -EINVAL for a bad handle. */
NTSYNC_API int32_t ntsync_close(uint32_t handle);

/* Add one reference to an object this process already holds, like dup() on
 * an fd: needed when a process opens or duplicates a second handle to an
 * object it already has. The handle value is unchanged and is written back
 * to *out_handle (copies share the slot; each needs its own close). */
NTSYNC_API int32_t ntsync_dup(uint32_t handle, uint32_t *out_handle);

/* Object lifetime. A handle relayed to another process (wineserver does this)
 * keeps its object alive after the creator exits only if the receiver
 * registers with ntsync_retain: userspace has no fd-close hook, so the sweep
 * otherwise reaps the object as soon as the creator is gone.
 *
 * Both calls count per process, not per object: one process may hold several
 * handles to one object, and each retain/dup adds a reference while each
 * release/close drops exactly one. ntsync_release drops a reference without
 * destroying the object (for a side that only stops tracking it), while
 * ntsync_close also frees the slot when it was the last one. Both return 0
 * or a negative errno. */
NTSYNC_API int32_t ntsync_retain(uint32_t handle);
NTSYNC_API int32_t ntsync_release(uint32_t handle);

/* Semaphores. On success, sem_release overwrites *count with the previous
 * count; returns -EOVERFLOW (state unchanged) if count would exceed max. */
NTSYNC_API int32_t ntsync_sem_release(uint32_t handle, uint32_t *count);
NTSYNC_API int32_t ntsync_sem_read(uint32_t handle, struct ntsync_sem_args *args);

/* Mutexes. args->owner is input; on success args->count is overwritten with
 * the previous recursion count. Returns -EPERM if not the owner.
 * mutex_read returns -EOWNERDEAD if the mutex is abandoned. */
NTSYNC_API int32_t ntsync_mutex_unlock(uint32_t handle, struct ntsync_mutex_args *args);
NTSYNC_API int32_t ntsync_mutex_kill(uint32_t handle, uint32_t owner);
NTSYNC_API int32_t ntsync_mutex_read(uint32_t handle, struct ntsync_mutex_args *args);

/* Events. On success, set/reset/pulse store the previous signaled state in
 * *prev (if non-NULL), like the kernel ioctls. */
NTSYNC_API int32_t ntsync_event_set(uint32_t handle, uint32_t *prev);
NTSYNC_API int32_t ntsync_event_reset(uint32_t handle, uint32_t *prev);
NTSYNC_API int32_t ntsync_event_pulse(uint32_t handle, uint32_t *prev);
NTSYNC_API int32_t ntsync_event_read(uint32_t handle, struct ntsync_event_args *args);

/* Waits. Return 0 and set args->index on success, -EOWNERDEAD (and set
 * args->index) when an abandoned mutex was acquired, -ETIMEDOUT on timeout,
 * -EINVAL on bad arguments. */
NTSYNC_API int32_t ntsync_wait_any(struct ntsync_wait_args *args);
NTSYNC_API int32_t ntsync_wait_all(struct ntsync_wait_args *args);

/* Doorbell fds: a process-local poll()/select()-able view of one object.
 *
 * The kernel driver's object fds are not pollable; this library adds a
 * doorbell so a single-threaded consumer - wineserver's select loop - can
 * wake on object transitions. One eventfd per slot per process. Every
 * edge that makes an object satisfiable writes one token to it; a consumer
 * polls, drains, then acquires through ntsync_try_wait. Never read, write
 * or otherwise use these fds outside this protocol - a token belongs to
 * every bound process, not to the reader.
 *
 * ntsync_obj_fd returns this process's doorbell for a handle, creating and
 * seeding it on first use (one reference per call). ntsync_bind_fd adopts
 * an fd that arrived from another process over SCM_RIGHTS as the doorbell
 * for a handle (a redundant number for an already-bound slot is closed
 * after adoption). ntsync_unbind_fd drops one reference and closes the
 * stored number at zero. All three are process-local: binding changes
 * nothing for other processes. */
NTSYNC_API int32_t ntsync_obj_fd(uint32_t handle, int *out_fd);
NTSYNC_API int32_t ntsync_bind_fd(int fd, uint32_t handle);
NTSYNC_API int32_t ntsync_unbind_fd(uint32_t handle);

/* Non-blocking attempt, the acquire half of poll-then-acquire. Behaves
 * like ntsync_wait_any/wait_all with a zero timeout: 0 (and *index) when
 * something was taken, -EOWNERDEAD for an abandoned mutex, -ETIMEDOUT
 * when the set was not satisfiable, -EINVAL on bad arguments. Pulses are
 * not visible to a state-only probe; a consumer that must observe them
 * arms below. */
NTSYNC_API int32_t ntsync_try_wait(uint32_t count, const uint32_t *objs,
                                   uint32_t all, uint32_t owner, uint32_t *index,
                                   uint32_t *owner_dead);

/* Armed wait: register and stay registered, like a kernel wait queue
 * entry. For a poll()/select() loop that must not block but must see every
 * delivery, pulses included. ntsync_arm queues one waiter node per object
 * (+ the alert) and returns a process-local token; ntsync_armed_probe
 * re-evaluates under the region lock - 0 (consumed, *index set, the arm is
 * retired), -EOWNERDEAD (consumed abandoned mutex), or -EAGAIN (still
 * armed, nodes re-queued); -EINVAL means the arm is gone (bad token, or a
 * waited-for object was closed). ntsync_disarm retires an armed wait that
 * has not been satisfied. Pair every successful arm with a probe-success or
 * a disarm: armed nodes hold waiter-pool slots. Tokens are process-local,
 * never crossable between processes. */
NTSYNC_API int32_t ntsync_arm(uint32_t count, const uint32_t *objs, uint32_t all,
                              uint32_t owner, uint32_t alert, uint32_t *out_token);
NTSYNC_API int32_t ntsync_armed_probe(uint32_t token, uint32_t *index,
                                      uint32_t *owner_dead);
NTSYNC_API int32_t ntsync_disarm(uint32_t token);

/* Current pulse counter of an event object (0 for sem/mutex). Diagnostic
 * only: pulse deliveries live on waiter nodes, not in observable state. */
NTSYNC_API int32_t ntsync_obj_seq(uint32_t handle, uint64_t *out_seq);

/* Diagnostics. Fills *out with a NUL-terminated human-readable line of
 * per-process counters (waits, fast-path hits, lock acquisitions, wake
 * walks, ...). Intended for on-device debugging with NTSYNC_DEBUG=1; cheap
 * enough to call from a launcher on demand. Returns 0, or -EINVAL if the
 * buffer is too small. */
NTSYNC_API int32_t ntsync_debug_stats(char *out, uint32_t out_len);

#ifdef __cplusplus
}
#endif

#endif /* NTSYNC_USER_H */
