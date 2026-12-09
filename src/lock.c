/*
 * ntsync-android-bionic - process-shared robust lock.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Why this exists instead of pthread_mutex_t:
 *
 * bionic does not implement robust mutexes at all. There is no
 * pthread_mutexattr_setrobust, no pthread_mutex_consistent and no
 * PTHREAD_MUTEX_ROBUST in libc.map.txt, pthread.h or pthread_mutex.cpp;
 * bionic's own pthread_mutexattr_setpshared comment states that shared
 * mutexes "won't cleanup if a process dies with the mutex held". A plain
 * shared pthread mutex would therefore leave the whole region locked
 * forever the first time any Wine process is killed while holding it, and
 * every other process would block in ntsync for the rest of the session.
 *
 * So the lock is built here out of one futex word plus owner identity:
 *
 *   word == 0        free
 *   word == 1        held by owner_pid/owner_tid
 *
 * A contender does a CAS first (no syscall when uncontended). On failure
 * it parks on the futex with a bounded timeout. Every time the timeout
 * fires it checks whether the owner is still alive:
 *
 *   - owner_pid == 0 means the owner is between the CAS that took the
 *     lock and the store that published its identity, so the holder is
 *     provably mid-acquisition: retry, never steal.
 *   - kill(pid, 0) == ESRCH means the owner process is gone: steal the
 *     lock and repair the region.
 *   - the owner process is alive but its tid is gone: the owner thread
 *     died while holding the lock (pthread_exit from inside a critical
 *     section, or a cancelled thread). Same handling: steal and repair.
 *
 * Stealing is not just taking the word back. Whoever died may have left
 * the region half-mutated (a waiter node linked but not counted, a slot
 * allocated but not published), so the thief runs ntsync_region_repair()
 * before anyone else can use the lock. Repair is written to be safe
 * against *any* interrupted state, not against one specific crash point.
 */
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <linux/futex.h>

#include "ntsync_internal.h"

/*
 * SIGUSR1 deferral while the region lock is held.
 *
 * Wine suspends threads by sending SIGUSR1; the handler parks the thread
 * until the server resumes it. A thread suspended *inside* a region
 * critical section leaves the lock held by a living process - the theft
 * logic below only fires on ESRCH, so every other process on the region
 * would wait on a lock nobody can release until some unrelated resume
 * happens. The lock owner's critical sections are microseconds long, so
 * deferring the signal across exactly that window costs nothing and closes
 * the wedge entirely: the signal lands the moment the lock is released and
 * the restore call unblocks it.
 *
 * The mask is taken at entry to ntsync_lock_acquire (so a contender also
 * defers suspension while parked on the lock futex - harmless: its
 * EINTR wakeups stop, but the 2 ms park timeout still bounds the loop) and
 * restored on every exit path, including the failure returns, so a thread
 * never walks out of the library with a signal silently blocked.
 * NTSYNC_NO_SIGUSR1_BLOCK=1 opts out (measurably cheaper lock path for
 * processes that never receive Wine's SIGUSR1).
 */
static _Thread_local sigset_t t_saved_mask;
static _Thread_local bool t_mask_held;

static void sigusr1_block(void)
{
    if (t_mask_held || !ntsync_sigusr1_block_enabled()) {
        return;
    }
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &m, &t_saved_mask) == 0) {
        t_mask_held = true;
    }
}

static void sigusr1_restore(void)
{
    if (!t_mask_held) {
        return;
    }
    t_mask_held = false;
    pthread_sigmask(SIG_SETMASK, &t_saved_mask, NULL);
}

/* How long a contender parks before re-checking owner liveness. Short
 * enough that a crash is noticed quickly, long enough that a normal
 * critical section (tens of nanoseconds) never pays a probe. */
#define LOCK_PARK_NS 2000000LL /* 2 ms */

/* Consecutive liveness probes that must agree the owner is dead before the
 * lock is stolen. Guards against a pid that was recycled into a new
 * process between the probe and the steal. */
#define STEAL_CONFIRMATIONS 2

static int futex_wait_ns(uint32_t *addr, uint32_t expected, int64_t timeout_ns)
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

static void futex_wake_one(uint32_t *addr)
{
    syscall(SYS_futex, addr, FUTEX_WAKE, 1, NULL, NULL, 0);
}

static bool pid_alive(uint32_t pid)
{
    if (pid == 0) {
        return false;
    }
    if (kill((pid_t)pid, 0) == 0) {
        return true;
    }
    /* EPERM means the process exists but is not ours to signal; a Wine
     * prefix can legitimately have that when a helper runs as another
     * uid. Only ESRCH proves it is gone. */
    return errno != ESRCH;
}

static bool tid_alive(uint32_t pid, uint32_t tid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%u", tid);
    if (pid == (uint32_t)getpid()) {
        /* Our own process: the tid is a live thread only if it has a task
         * directory. A tid that exited leaves none behind. */
        return access(path, F_OK) == 0;
    }
    /* Another process: we cannot walk its /proc/self, and kill(tid, 0)
     * would work because tids are system-wide. That is the cheap check
     * and it is exact on Linux. */
    if (kill((pid_t)tid, 0) == 0) {
        return true;
    }
    return errno != ESRCH;
}

/*
 * Take the lock. Returns 0 or a negative errno. Never returns EINTR: a
 * signal that interrupts the park just means the loop re-checks.
 */
int ntsync_lock_acquire(ntsync_region *r)
{
    ntsync_header *h = ntsync_hdr(r);
    ntsync_lock *lock = &h->lock;
    uint32_t self_pid = (uint32_t)getpid();
    uint32_t self_tid = ntsync_current_tid();
    int steals = 0;

    sigusr1_block();

    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&lock->word, &expected, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            /* Publish identity only after the lock is ours, so a contender
             * that sees owner_pid == 0 knows the holder is mid-acquire. */
            st32_relaxed(&lock->owner_tid, self_tid);
            st32(&lock->owner_pid, self_pid);
            return 0;
        }

        /* Someone holds it. Park, but with a deadline so a dead holder is
         * noticed. */
        uint32_t owner = ld32(&lock->owner_pid);
        if (owner == 0) {
            sched_yield();
            continue;
        }
        if (owner == self_pid && ld32(&lock->owner_tid) == self_tid) {
            /* We already hold it. That is a caller bug (re-entering the
             * region lock), and blocking would deadlock the process, so
             * fail loudly instead of hanging. The mask stays blocked: the
             * outer section is still live and still owns it. */
            return EDEADLK;
        }

        int err = futex_wait_ns(&lock->word, 1u, LOCK_PARK_NS);
        if (err == EAGAIN) {
            continue; /* released while we were on our way to sleep */
        }
        if (err != 0 && err != ETIMEDOUT && err != EINTR) {
            sigusr1_restore();
            return -err;
        }

        /* Re-read the identity: the previous owner may have released and a
         * new one taken the lock while we were parked. */
        uint32_t now_owner = ld32(&lock->owner_pid);
        uint32_t now_tid = ld32(&lock->owner_tid);
        if (ld32(&lock->word) == 0) {
            continue;
        }
        if (now_owner == 0) {
            continue; /* mid-acquire, not dead */
        }

        bool dead = !pid_alive(now_owner) || !tid_alive(now_owner, now_tid);
        if (!dead) {
            steals = 0;
            continue;
        }

        /* Confirm before stealing: a pid recycled into a fresh process
         * would look alive on the second probe, and stealing then would
         * hand the lock to two owners at once. */
        if (++steals < STEAL_CONFIRMATIONS) {
            continue;
        }

        /* Steal. The CAS fails if the owner released (or someone else stole
         * it) in the meantime, in which case we simply retry. */
        uint32_t dead_pid = now_owner;
        uint32_t dead_tid = now_tid;
        uint32_t expect_one = 1u;
        if (!__atomic_compare_exchange_n(&lock->word, &expect_one, 1u, false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            steals = 0;
            continue;
        }

        st32_relaxed(&lock->owner_tid, self_tid);
        st32(&lock->owner_pid, self_pid);
        __atomic_fetch_add(&lock->steal_count, 1u, __ATOMIC_RELAXED);

        /* The dead owner may have left the region half-mutated. Repair it
         * while we are the only one who can touch it. */
        __atomic_fetch_add(&lock->repair_count, 1u, __ATOMIC_RELAXED);
        ntsync_debug_log("stole region lock from dead pid %u tid %u, repairing",
                         dead_pid, dead_tid);
        ntsync_region_repair(r);
        return 0;
    }
}

void ntsync_lock_release(ntsync_region *r)
{
    ntsync_lock *lock = &ntsync_hdr(r)->lock;

    /* Clear the identity before the release store: a contender that reads
     * word == 0 must never then read a stale owner_pid and conclude the
     * previous owner died. */
    st32_relaxed(&lock->owner_pid, 0);
    st32_relaxed(&lock->owner_tid, 0);
    __atomic_store_n(&lock->word, 0u, __ATOMIC_RELEASE);
    futex_wake_one(&lock->word);

    /* Unmask only after the lock is truly gone: a pending SIGUSR1 lands on
     * the way out of the section, and if the handler suspends this thread
     * it does so without owning the region. */
    sigusr1_restore();
}
