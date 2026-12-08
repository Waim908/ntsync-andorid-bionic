/*
 * ntsync-android-bionic - stress and soak tests.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * These are the tests that actually find lost wakeups. The unit tests in
 * test_ntsync.c check semantics one operation at a time; this file hammers
 * the same paths with many threads and processes at once, which is the only
 * way the registration/wake race and the rollback path get exercised.
 *
 * Run with an argument to select a phase, or with no argument to run all:
 *   ./test_stress <region-path> [phase]
 * Phases: threads, procs, mutex, churn, crash, all
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ntsync_user.h"

static const char *g_region_path;
static int g_failures;

#define FAILF(...)                                     \
    do {                                               \
        g_failures++;                                  \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__);                  \
        fprintf(stderr, "\n");                         \
    } while (0)

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t deadline_ns(int64_t offset_ns)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    return now + (uint64_t)offset_ns;
}

static uint32_t make_sem(uint32_t count, uint32_t max)
{
    uint32_t h = 0;
    struct ntsync_sem_args a = { .count = count, .max = max };
    if (ntsync_create_sem(&h, &a) != 0) {
        FAILF("create_sem(%u,%u) failed", count, max);
    }
    return h;
}

static uint32_t make_event(bool manual, bool signaled)
{
    uint32_t h = 0;
    struct ntsync_event_args a = { .manual = manual ? 1u : 0u, .signaled = signaled ? 1u : 0u };
    if (ntsync_create_event(&h, &a) != 0) {
        FAILF("create_event failed");
    }
    return h;
}

static uint32_t make_mutex(void)
{
    uint32_t h = 0;
    struct ntsync_mutex_args a = { .owner = 0, .count = 0 };
    if (ntsync_create_mutex(&h, &a) != 0) {
        FAILF("create_mutex failed");
    }
    return h;
}

static int32_t wait_one(uint32_t handle, uint32_t owner, int64_t timeout_ns)
{
    struct ntsync_wait_args args;
    memset(&args, 0, sizeof(args));
    args.timeout = timeout_ns < 0 ? UINT64_MAX : deadline_ns(timeout_ns);
    args.objs = (uint64_t)(uintptr_t)&handle;
    args.count = 1;
    args.owner = owner;
    return ntsync_wait_any(&args);
}

static int32_t wait_n(const uint32_t *handles, uint32_t count, uint32_t owner, bool all,
                      int64_t timeout_ns)
{
    struct ntsync_wait_args args;
    memset(&args, 0, sizeof(args));
    args.timeout = timeout_ns < 0 ? UINT64_MAX : deadline_ns(timeout_ns);
    args.objs = (uint64_t)(uintptr_t)handles;
    args.count = count;
    args.owner = owner;
    return all ? ntsync_wait_all(&args) : ntsync_wait_any(&args);
}

/* ------------------------------------------------------------------ */
/* Phase 1: many threads contending on one semaphore                    */
/* ------------------------------------------------------------------ */

/*
 * A fixed number of tokens handed out to many waiters. Every token must be
 * taken exactly once: if a wakeup is lost, a waiter times out and the total
 * comes up short; if a wakeup is duplicated, the count goes over.
 */
#define TOKEN_THREADS 16
#define TOKEN_ROUNDS 2000

static uint32_t g_token_sem;
static atomic_int g_token_taken;
static atomic_int g_token_timeouts;

static void *token_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < TOKEN_ROUNDS; i++) {
        int32_t ret = wait_one(g_token_sem, (uint32_t)gettid(), 2000000000LL);
        if (ret == 0) {
            atomic_fetch_add(&g_token_taken, 1);
        } else if (ret == -ETIMEDOUT) {
            atomic_fetch_add(&g_token_timeouts, 1);
        } else {
            FAILF("token wait returned %d", ret);
            return NULL;
        }
    }
    return NULL;
}

static void phase_threads(void)
{
    printf("phase threads: %d threads x %d waits on one semaphore\n", TOKEN_THREADS,
           TOKEN_ROUNDS);
    g_token_sem = make_sem(0, TOKEN_ROUNDS * TOKEN_THREADS);
    atomic_store(&g_token_taken, 0);
    atomic_store(&g_token_timeouts, 0);

    pthread_t tids[TOKEN_THREADS];
    for (int i = 0; i < TOKEN_THREADS; i++) {
        if (pthread_create(&tids[i], NULL, token_worker, NULL) != 0) {
            FAILF("pthread_create failed");
            return;
        }
    }

    /* One releaser: a token per expected take. */
    uint64_t t0 = now_ms();
    int total = TOKEN_THREADS * TOKEN_ROUNDS;
    for (int i = 0; i < total; i++) {
        uint32_t prev = 1;
        if (ntsync_sem_release(g_token_sem, &prev) != 0) {
            FAILF("sem_release failed at %d", i);
            break;
        }
    }

    for (int i = 0; i < TOKEN_THREADS; i++) {
        pthread_join(tids[i], NULL);
    }
    uint64_t dt = now_ms() - t0;

    printf("  taken=%d timeouts=%d in %llu ms\n", atomic_load(&g_token_taken),
           atomic_load(&g_token_timeouts), (unsigned long long)dt);
    if (atomic_load(&g_token_taken) != total) {
        FAILF("lost wakeups: %d of %d tokens taken", atomic_load(&g_token_taken), total);
    }
    if (atomic_load(&g_token_timeouts) != 0) {
        FAILF("%d waiters timed out on an object that was signaled", atomic_load(&g_token_timeouts));
    }
    ntsync_close(g_token_sem);
}

/* ------------------------------------------------------------------ */
/* Phase 2: many processes contending on one semaphore                  */
/* ------------------------------------------------------------------ */

static void phase_procs(void)
{
    enum { PROCS = 4, PER_PROC = 1000 };
    printf("phase procs: %d processes x %d waits\n", PROCS, PER_PROC);

    uint32_t sem = make_sem(0, PROCS * PER_PROC);
    pid_t pids[PROCS];

    for (int i = 0; i < PROCS; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            int taken = 0;
            for (int k = 0; k < PER_PROC; k++) {
                if (wait_one(sem, (uint32_t)gettid(), 5000000000LL) == 0) {
                    taken++;
                }
            }
            _exit(taken == PER_PROC ? 0 : (taken & 0xFF));
        }
    }

    uint64_t t0 = now_ms();
    for (int i = 0; i < PROCS * PER_PROC; i++) {
        uint32_t prev = 1;
        if (ntsync_sem_release(sem, &prev) != 0) {
            FAILF("sem_release failed");
            break;
        }
    }

    for (int i = 0; i < PROCS; i++) {
        int status = 0;
        if (waitpid(pids[i], &status, 0) != pids[i]) {
            FAILF("waitpid failed");
            continue;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            FAILF("child %d took %d of %d tokens", i,
                  WIFEXITED(status) ? WEXITSTATUS(status) : -1, PER_PROC);
        }
    }
    printf("  %d processes done in %llu ms\n", PROCS, (unsigned long long)(now_ms() - t0));
    ntsync_close(sem);
}

/* ------------------------------------------------------------------ */
/* Phase 3: contended mutex handoff                                     */
/* ------------------------------------------------------------------ */

/*
 * A recursive mutex passed between threads. Each thread acquires, bumps a
 * counter, and releases; the counter must equal the total number of
 * critical sections, and no two threads may be inside at once.
 */
#define MUTEX_THREADS 8
#define MUTEX_ROUNDS 5000

static uint32_t g_mutex;
static atomic_int g_mutex_counter;
static atomic_int g_mutex_inside;
static atomic_int g_mutex_violations;

static void *mutex_worker(void *arg)
{
    (void)arg;
    uint32_t tid = (uint32_t)gettid();
    for (int i = 0; i < MUTEX_ROUNDS; i++) {
        if (wait_one(g_mutex, tid, 5000000000LL) != 0) {
            FAILF("mutex acquire failed");
            return NULL;
        }
        if (atomic_fetch_add(&g_mutex_inside, 1) != 0) {
            atomic_fetch_add(&g_mutex_violations, 1);
        }
        atomic_fetch_add(&g_mutex_counter, 1);
        atomic_fetch_sub(&g_mutex_inside, 1);

        struct ntsync_mutex_args a = { .owner = tid, .count = 0 };
        if (ntsync_mutex_unlock(g_mutex, &a) != 0) {
            FAILF("mutex unlock failed");
            return NULL;
        }
    }
    return NULL;
}

static void phase_mutex(void)
{
    printf("phase mutex: %d threads x %d handoffs\n", MUTEX_THREADS, MUTEX_ROUNDS);
    g_mutex = make_mutex();
    atomic_store(&g_mutex_counter, 0);
    atomic_store(&g_mutex_inside, 0);
    atomic_store(&g_mutex_violations, 0);

    pthread_t tids[MUTEX_THREADS];
    uint64_t t0 = now_ms();
    for (int i = 0; i < MUTEX_THREADS; i++) {
        if (pthread_create(&tids[i], NULL, mutex_worker, NULL) != 0) {
            FAILF("pthread_create failed");
            return;
        }
    }
    for (int i = 0; i < MUTEX_THREADS; i++) {
        pthread_join(tids[i], NULL);
    }
    uint64_t dt = now_ms() - t0;

    int expected = MUTEX_THREADS * MUTEX_ROUNDS;
    printf("  %d critical sections in %llu ms (%.2f us each), violations=%d\n",
           atomic_load(&g_mutex_counter), (unsigned long long)dt,
           dt * 1000.0 / expected, atomic_load(&g_mutex_violations));

    if (atomic_load(&g_mutex_counter) != expected) {
        FAILF("counter is %d, expected %d", atomic_load(&g_mutex_counter), expected);
    }
    if (atomic_load(&g_mutex_violations) != 0) {
        FAILF("%d mutual exclusion violations", atomic_load(&g_mutex_violations));
    }
    ntsync_close(g_mutex);
}

/* ------------------------------------------------------------------ */
/* Phase 4: create/close churn                                          */
/* ------------------------------------------------------------------ */

/* Objects created and destroyed while other threads wait on unrelated
 * objects: this is what a busy Wine prefix looks like, and it is the path
 * that recycles slots, nodes and holder entries. */
static void phase_churn(void)
{
    enum { ITERS = 5000 };
    printf("phase churn: %d create/use/close cycles\n", ITERS);

    uint64_t t0 = now_ms();
    for (int i = 0; i < ITERS; i++) {
        uint32_t sem = make_sem(1, 2);
        uint32_t ev = make_event(false, false);
        uint32_t handles[2] = { sem, ev };

        if (wait_one(sem, (uint32_t)gettid(), 0) != 0) {
            FAILF("churn sem wait failed at %d", i);
            break;
        }
        uint32_t prev = 0;
        ntsync_event_set(ev, &prev);
        if (wait_n(handles, 2, (uint32_t)gettid(), false, 1000000) < 0) {
            FAILF("churn multi-wait failed at %d", i);
            break;
        }
        if (i % 3 == 0) {
            ntsync_retain(ev);
            ntsync_release(ev);
        }
        ntsync_close(sem);
        ntsync_close(ev);
    }
    printf("  %d cycles in %llu ms\n", ITERS, (unsigned long long)(now_ms() - t0));
}

/* ------------------------------------------------------------------ */
/* Phase 5: children dying with objects and registered waiters          */
/* ------------------------------------------------------------------ */

/*
 * The soak that matters for a long Wine session: processes die with objects
 * alive and with waiter nodes registered. If the sweep does not reclaim
 * both, the node pool drains and waits start failing with EINVAL after a few
 * hundred crashes.
 */
static void phase_crash(void)
{
    enum { CYCLES = 40, WAITERS = 3 };
    printf("phase crash: %d cycles of %d children dying mid-wait\n", CYCLES, WAITERS);

    uint64_t t0 = now_ms();
    for (int c = 0; c < CYCLES; c++) {
        /* Canaries owned by this process must survive every sweep. */
        uint32_t canary = make_event(true, false);
        uint32_t prev = 0;
        ntsync_event_set(canary, &prev);

        uint32_t orphan_sem = make_sem(0, 1);
        pid_t pids[WAITERS];
        for (int w = 0; w < WAITERS; w++) {
            pids[w] = fork();
            if (pids[w] == 0) {
                /* Create an object, then block on the orphan forever. */
                make_event(false, false);
                wait_one(orphan_sem, (uint32_t)gettid(), -1);
                _exit(0); /* never reached */
            }
        }
        usleep(20000);
        for (int w = 0; w < WAITERS; w++) {
            kill(pids[w], SIGKILL);
        }
        for (int w = 0; w < WAITERS; w++) {
            int status = 0;
            waitpid(pids[w], &status, 0);
        }

        int32_t freed = ntsync_sweep_dead();
        if (freed < 0) {
            FAILF("sweep_dead returned %d", freed);
        }

        /* Canary must still be alive and usable. */
        struct ntsync_event_args ea;
        if (ntsync_event_read(canary, &ea) != 0 || ea.signaled != 1) {
            FAILF("canary was reaped by the sweep at cycle %d", c);
        }
        ntsync_close(canary);
        ntsync_close(orphan_sem);
    }
    printf("  %d cycles in %llu ms\n", CYCLES, (unsigned long long)(now_ms() - t0));

    /* After all that, waits must still work: a drained node pool would make
     * every blocking wait fail with EINVAL. */
    uint32_t sem = make_sem(0, 1);
    pid_t pid = fork();
    if (pid == 0) {
        _exit(wait_one(sem, (uint32_t)gettid(), 5000000000LL) == 0 ? 0 : 1);
    }
    usleep(30000);
    uint32_t prev = 1;
    ntsync_sem_release(sem, &prev);
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        FAILF("waits broken after the crash soak: node pool may be drained");
    }
    ntsync_close(sem);
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    g_region_path = argc > 1 ? argv[1] : NULL;
    const char *phase = argc > 2 ? argv[2] : "all";

    int32_t ret = ntsync_init(g_region_path);
    if (ret != 0) {
        fprintf(stderr, "ntsync_init failed: %d\n", ret);
        return 1;
    }

    if (strcmp(phase, "threads") == 0 || strcmp(phase, "all") == 0) {
        phase_threads();
    }
    if (strcmp(phase, "procs") == 0 || strcmp(phase, "all") == 0) {
        phase_procs();
    }
    if (strcmp(phase, "mutex") == 0 || strcmp(phase, "all") == 0) {
        phase_mutex();
    }
    if (strcmp(phase, "churn") == 0 || strcmp(phase, "all") == 0) {
        phase_churn();
    }
    if (strcmp(phase, "crash") == 0 || strcmp(phase, "all") == 0) {
        phase_crash();
    }

    printf("\n%s (%d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
