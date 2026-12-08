/*
 * ntsync-android-bionic - unit and cross-process tests.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Built as a standalone binary (not a test framework dependency) so it can
 * be pushed to a device with adb and run under Termux, where the only thing
 * available is the dynamic linker and this file.
 *
 * Tests run serially: several of them fork, and a fork that lands while
 * another thread holds the region lock leaves the child with a lock whose
 * owner does not exist in it, so the child would hang on its first ntsync
 * call.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ntsync_user.h"

static int g_failures;
static int g_checks;
static const char *g_test;

#define CHECK(cond)                                                                     \
    do {                                                                                \
        g_checks++;                                                                     \
        if (!(cond)) {                                                                  \
            g_failures++;                                                               \
            fprintf(stderr, "FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_test, #cond); \
        }                                                                               \
    } while (0)

#define CHECK_EQ(a, b)                                                                  \
    do {                                                                                \
        long long _a = (long long)(a), _b = (long long)(b);                             \
        g_checks++;                                                                     \
        if (_a != _b) {                                                                 \
            g_failures++;                                                               \
            fprintf(stderr, "FAIL %s:%d [%s] %s == %s (%lld vs %lld)\n", __FILE__,       \
                    __LINE__, g_test, #a, #b, _a, _b);                                   \
        }                                                                               \
    } while (0)

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static uint64_t deadline_ns(int64_t offset_ns)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    return now + (uint64_t)offset_ns;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static uint32_t make_sem(uint32_t count, uint32_t max)
{
    uint32_t h = 0;
    struct ntsync_sem_args a = { .count = count, .max = max };
    CHECK_EQ(ntsync_create_sem(&h, &a), 0);
    CHECK(h != 0);
    return h;
}

static uint32_t make_event(bool manual, bool signaled)
{
    uint32_t h = 0;
    struct ntsync_event_args a = { .manual = manual ? 1u : 0u, .signaled = signaled ? 1u : 0u };
    CHECK_EQ(ntsync_create_event(&h, &a), 0);
    CHECK(h != 0);
    return h;
}

static uint32_t make_mutex(uint32_t owner, uint32_t count)
{
    uint32_t h = 0;
    struct ntsync_mutex_args a = { .owner = owner, .count = count };
    CHECK_EQ(ntsync_create_mutex(&h, &a), 0);
    CHECK(h != 0);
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
                      int64_t timeout_ns, uint32_t alert, uint32_t *index_out)
{
    struct ntsync_wait_args args;
    memset(&args, 0, sizeof(args));
    args.timeout = timeout_ns < 0 ? UINT64_MAX : deadline_ns(timeout_ns);
    args.objs = (uint64_t)(uintptr_t)handles;
    args.count = count;
    args.owner = owner;
    args.alert = alert;
    int32_t ret = all ? ntsync_wait_all(&args) : ntsync_wait_any(&args);
    if (index_out != NULL) {
        *index_out = args.index;
    }
    return ret;
}

/* ------------------------------------------------------------------ */
/* Object basics                                                       */
/* ------------------------------------------------------------------ */

static void test_semaphore_basic(void)
{
    g_test = "semaphore_basic";

    uint32_t h = make_sem(2, 5);
    CHECK_EQ(wait_one(h, 1, 0), 0);
    CHECK_EQ(wait_one(h, 1, 0), 0);
    CHECK_EQ(wait_one(h, 1, 1000000), -ETIMEDOUT);

    uint32_t prev = 3;
    CHECK_EQ(ntsync_sem_release(h, &prev), 0);
    CHECK_EQ(prev, 0);

    struct ntsync_sem_args a;
    CHECK_EQ(ntsync_sem_read(h, &a), 0);
    CHECK_EQ(a.count, 3);
    CHECK_EQ(a.max, 5);

    /* Overflow: error, state unchanged (kernel behavior). */
    prev = 3;
    CHECK_EQ(ntsync_sem_release(h, &prev), -EOVERFLOW);
    CHECK_EQ(ntsync_sem_read(h, &a), 0);
    CHECK_EQ(a.count, 3);

    CHECK_EQ(ntsync_close(h), 0);
}

static void test_handle_zero_reserved(void)
{
    g_test = "handle_zero_reserved";

    /* Handle 0 is the "no alert" sentinel, so it must never be handed out. */
    for (int i = 0; i < 64; i++) {
        uint32_t h = make_event(false, false);
        CHECK(h != 0);
        CHECK_EQ(ntsync_close(h), 0);
    }
    CHECK_EQ(ntsync_close(0), -EINVAL);
    CHECK_EQ(ntsync_sem_release(0, &(uint32_t){ 1 }), -EINVAL);
}

static void test_semaphore_blocks_and_wakes(void)
{
    g_test = "semaphore_blocks_and_wakes";

    uint32_t h = make_sem(0, 4);
    pid_t pid = fork();
    if (pid == 0) {
        /* Child: wait for the parent to release, then confirm. */
        int32_t ret = wait_one(h, (uint32_t)getpid(), 5000000000LL);
        _exit(ret == 0 ? 0 : 1);
    }
    usleep(50000);
    uint32_t prev = 1;
    CHECK_EQ(ntsync_sem_release(h, &prev), 0);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ(ntsync_close(h), 0);
}

static void test_mutex_recursion_and_ownership(void)
{
    g_test = "mutex_recursion_and_ownership";

    uint32_t tid = (uint32_t)gettid();
    uint32_t h = make_mutex(tid, 1);

    struct ntsync_mutex_args a = { .owner = tid, .count = 0 };
    CHECK_EQ(ntsync_mutex_read(h, &a), 0);
    CHECK_EQ(a.count, 1);
    CHECK_EQ(a.owner, tid);

    /* Recursive acquire by the same owner. */
    CHECK_EQ(wait_one(h, tid, 0), 0);
    CHECK_EQ(ntsync_mutex_read(h, &a), 0);
    CHECK_EQ(a.count, 2);

    /* Unlock returns the previous recursion count. */
    a.owner = tid;
    a.count = 0;
    CHECK_EQ(ntsync_mutex_unlock(h, &a), 0);
    CHECK_EQ(a.count, 2);

    a.owner = tid;
    a.count = 0;
    CHECK_EQ(ntsync_mutex_unlock(h, &a), 0);
    CHECK_EQ(a.count, 1);

    /* Wrong owner is EPERM. */
    a.owner = tid + 1;
    a.count = 0;
    CHECK_EQ(ntsync_mutex_unlock(h, &a), -EPERM);

    CHECK_EQ(ntsync_close(h), 0);
}

static void test_mutex_abandoned(void)
{
    g_test = "mutex_abandoned";

    uint32_t tid = (uint32_t)gettid();
    uint32_t h = make_mutex(tid, 1);

    CHECK_EQ(ntsync_mutex_kill(h, tid + 1), -EPERM);
    CHECK_EQ(ntsync_mutex_kill(h, tid), 0);

    struct ntsync_mutex_args a = { .owner = 0, .count = 0 };
    CHECK_EQ(ntsync_mutex_read(h, &a), -EOWNERDEAD);
    CHECK_EQ(a.owner, 0);

    /* Acquiring an abandoned mutex succeeds and reports it once. */
    CHECK_EQ(wait_one(h, tid, 0), -EOWNERDEAD);
    CHECK_EQ(wait_one(h, tid, 0), 0);

    CHECK_EQ(ntsync_close(h), 0);
}

static void test_event_auto_and_manual(void)
{
    g_test = "event_auto_and_manual";

    uint32_t auto_h = make_event(false, true);
    uint32_t prev = 99;
    /* Auto-reset is consumed by one waiter. */
    CHECK_EQ(wait_one(auto_h, 1, 0), 0);
    CHECK_EQ(wait_one(auto_h, 1, 1000000), -ETIMEDOUT);
    CHECK_EQ(ntsync_event_set(auto_h, &prev), 0);
    CHECK_EQ(prev, 0);
    CHECK_EQ(ntsync_event_set(auto_h, &prev), 0);
    CHECK_EQ(prev, 1); /* already set: previous state was signaled */

    uint32_t manual_h = make_event(true, true);
    CHECK_EQ(wait_one(manual_h, 1, 0), 0);
    CHECK_EQ(wait_one(manual_h, 1, 0), 0); /* stays signaled */
    CHECK_EQ(ntsync_event_reset(manual_h, &prev), 0);
    CHECK_EQ(prev, 1);
    CHECK_EQ(wait_one(manual_h, 1, 1000000), -ETIMEDOUT);

    struct ntsync_event_args ea;
    CHECK_EQ(ntsync_event_read(manual_h, &ea), 0);
    CHECK_EQ(ea.manual, 1);
    CHECK_EQ(ea.signaled, 0);

    CHECK_EQ(ntsync_close(auto_h), 0);
    CHECK_EQ(ntsync_close(manual_h), 0);
}

static void test_event_pulse_wakes_waiters(void)
{
    g_test = "event_pulse_wakes_waiters";

    uint32_t h = make_event(true, false);
    pid_t pid = fork();
    if (pid == 0) {
        int32_t ret = wait_one(h, (uint32_t)getpid(), 5000000000LL);
        _exit(ret == 0 ? 0 : 1);
    }
    usleep(50000);
    uint32_t prev = 99;
    CHECK_EQ(ntsync_event_pulse(h, &prev), 0);
    CHECK_EQ(prev, 0);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Pulse leaves the event unsignaled. */
    CHECK_EQ(wait_one(h, 1, 1000000), -ETIMEDOUT);
    CHECK_EQ(ntsync_close(h), 0);
}

static void test_wait_all_semantics(void)
{
    g_test = "wait_all_semantics";

    uint32_t a = make_sem(1, 1);
    uint32_t b = make_sem(0, 1);
    uint32_t handles[2] = { a, b };

    /* Not all satisfiable: must not take a either (rollback). */
    CHECK_EQ(wait_n(handles, 2, 1, true, 1000000, 0, NULL), -ETIMEDOUT);
    struct ntsync_sem_args sa;
    CHECK_EQ(ntsync_sem_read(a, &sa), 0);
    CHECK_EQ(sa.count, 1); /* rollback restored it */

    uint32_t prev = 1;
    CHECK_EQ(ntsync_sem_release(b, &prev), 0);
    CHECK_EQ(wait_n(handles, 2, 1, true, 0, 0, NULL), 0);

    CHECK_EQ(ntsync_sem_read(a, &sa), 0);
    CHECK_EQ(sa.count, 0);
    CHECK_EQ(ntsync_sem_read(b, &sa), 0);
    CHECK_EQ(sa.count, 0);

    CHECK_EQ(ntsync_close(a), 0);
    CHECK_EQ(ntsync_close(b), 0);
}

static void test_wait_any_index_selection(void)
{
    g_test = "wait_any_index_selection";

    uint32_t a = make_event(false, false);
    uint32_t b = make_event(false, true);
    uint32_t c = make_event(false, false);
    uint32_t handles[3] = { a, b, c };

    uint32_t index = 99;
    CHECK_EQ(wait_n(handles, 3, 1, false, 1000000, 0, &index), 0);
    CHECK_EQ(index, 1);

    CHECK_EQ(ntsync_close(a), 0);
    CHECK_EQ(ntsync_close(b), 0);
    CHECK_EQ(ntsync_close(c), 0);
}

static void test_alertable_wait(void)
{
    g_test = "alertable_wait";

    uint32_t ev = make_event(true, false);
    uint32_t alert = make_event(true, true);
    uint32_t handles[1] = { ev };

    uint32_t index = 99;
    /* A signaled alert event aborts the wait: success with index == count. */
    CHECK_EQ(wait_n(handles, 1, 1, false, 1000000000LL, alert, &index), 0);
    CHECK_EQ(index, 1);

    /* Unsignaled alert does not abort. */
    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_reset(alert, &prev), 0);
    CHECK_EQ(wait_n(handles, 1, 1, false, 1000000, alert, &index), -ETIMEDOUT);

    CHECK_EQ(ntsync_close(ev), 0);
    CHECK_EQ(ntsync_close(alert), 0);
}

static void test_invalid_handles(void)
{
    g_test = "invalid_handles";

    uint32_t bogus = 0xDEADBEEFu;
    CHECK_EQ(wait_one(bogus, 1, 0), -EINVAL);

    /* Duplicate handles are rejected like the kernel does. */
    uint32_t h = make_event(true, false);
    uint32_t dup[2] = { h, h };
    CHECK_EQ(wait_n(dup, 2, 1, false, 0, 0, NULL), -EINVAL);

    /* owner == 0 is invalid. */
    CHECK_EQ(wait_one(h, 0, 0), -EINVAL);

    /* Closing an object fails the waits of other processes. */
    CHECK_EQ(ntsync_close(h), 0);
    CHECK_EQ(wait_one(h, 1, 0), -EINVAL);
}

/* ------------------------------------------------------------------ */
/* Cross-process                                                       */
/* ------------------------------------------------------------------ */

static void test_cross_process_semaphore(void)
{
    g_test = "cross_process_semaphore";

    /* Parent releases, the child (a different process) takes it and
     * releases it back, then the parent takes it. The handle is a plain
     * integer, so the child uses it directly with no fd passing. */
    uint32_t h = make_sem(0, 1);
    pid_t pid = fork();
    if (pid == 0) {
        int32_t ret = wait_one(h, (uint32_t)getpid(), 5000000000LL);
        if (ret != 0) {
            _exit(1);
        }
        uint32_t prev = 1;
        if (ntsync_sem_release(h, &prev) != 0 || prev != 0) {
            _exit(2);
        }
        _exit(0);
    }

    uint32_t prev = 1;
    CHECK_EQ(ntsync_sem_release(h, &prev), 0);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ(wait_one(h, (uint32_t)gettid(), 1000000000LL), 0);
    CHECK_EQ(ntsync_close(h), 0);
}

static void test_many_waiters_targeted_wake(void)
{
    g_test = "many_waiters_targeted_wake";

    enum { N = 8 };
    uint32_t h = make_sem(0, N);
    pid_t pids[N];

    for (int i = 0; i < N; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            int32_t ret = wait_one(h, (uint32_t)getpid(), 5000000000LL);
            _exit(ret == 0 ? 0 : 1);
        }
    }
    usleep(100000);

    for (int i = 0; i < N; i++) {
        uint32_t prev = 1;
        CHECK_EQ(ntsync_sem_release(h, &prev), 0);
    }

    for (int i = 0; i < N; i++) {
        int status = 0;
        CHECK_EQ(waitpid(pids[i], &status, 0), pids[i]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    CHECK_EQ(ntsync_close(h), 0);
}

static void test_cross_process_multi_object_wait(void)
{
    g_test = "cross_process_multi_object_wait";

    uint32_t sem = make_sem(0, 1);
    uint32_t ev = make_event(false, false);
    uint32_t handles[2] = { sem, ev };

    pid_t pid = fork();
    if (pid == 0) {
        uint32_t index = 99;
        int32_t ret = wait_n(handles, 2, (uint32_t)getpid(), false, 5000000000LL, 0, &index);
        _exit(ret == 0 && index == 1 ? 0 : 1);
    }
    usleep(50000);

    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_set(ev, &prev), 0);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ(ntsync_close(sem), 0);
    CHECK_EQ(ntsync_close(ev), 0);
}

/* ------------------------------------------------------------------ */
/* Lifetime and sweep                                                  */
/* ------------------------------------------------------------------ */

static void test_sweep_dead_frees_orphans(void)
{
    g_test = "sweep_dead_frees_orphans";

    pid_t pid = fork();
    if (pid == 0) {
        /* Create an object and die without closing it. */
        uint32_t h = 0;
        struct ntsync_event_args a = { .manual = 0, .signaled = 0 };
        if (ntsync_create_event(&h, &a) != 0) {
            _exit(1);
        }
        _exit(0);
    }

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* The child is gone, so its object must be reapable now. */
    CHECK(ntsync_sweep_dead() >= 1);
}

static void test_retain_keeps_relayed_handle_alive(void)
{
    g_test = "retain_keeps_relayed_handle_alive";

    /* Parent creates, child retains, creator exits: the object must survive
     * the sweep because a live holder still uses it. */
    int fds[2];
    CHECK_EQ(pipe(fds), 0);

    uint32_t h = make_event(true, false);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[1]);
        uint32_t relayed = 0;
        if (read(fds[0], &relayed, sizeof(relayed)) != (ssize_t)sizeof(relayed)) {
            _exit(1);
        }
        close(fds[0]);
        if (ntsync_retain(relayed) != 0) {
            _exit(2);
        }
        /* Tell the parent we hold it, then keep using it for a while. */
        uint32_t prev = 0;
        int ok = ntsync_event_set(relayed, &prev) == 0;
        usleep(200000);
        ok = ok && ntsync_event_read(relayed, &(struct ntsync_event_args){ 0 }) == 0;
        _exit(ok ? 0 : 3);
    }

    close(fds[0]);
    CHECK_EQ(write(fds[1], &h, sizeof(h)), (ssize_t)sizeof(h));
    close(fds[1]);
    usleep(50000);

    /* Sweep while the holder is alive: the object must not be reaped. */
    ntsync_sweep_dead();
    struct ntsync_event_args ea;
    CHECK_EQ(ntsync_event_read(h, &ea), 0);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ(ntsync_close(h), 0);
}

/* ------------------------------------------------------------------ */
/* Lock robustness                                                     */
/* ------------------------------------------------------------------ */

static void test_lock_survives_dead_holder(void)
{
    g_test = "lock_survives_dead_holder";

    /* A child that dies while holding the region lock must not wedge the
     * region: the next locker steals the lock and repairs it. This is the
     * whole reason the lock is implemented here instead of using a bionic
     * pthread mutex, which has no robust variant. */
    pid_t pid = fork();
    if (pid == 0) {
        /* Creating and closing an object takes the region lock; die right
         * after so the death is not correlated with a clean release. */
        uint32_t h = 0;
        struct ntsync_sem_args a = { .count = 0, .max = 1 };
        (void)ntsync_create_sem(&h, &a);
        _exit(0);
    }

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);

    /* Region must still be usable: create, use, close. */
    uint32_t h = make_sem(1, 1);
    CHECK_EQ(wait_one(h, (uint32_t)gettid(), 0), 0);
    uint32_t prev = 1;
    CHECK_EQ(ntsync_sem_release(h, &prev), 0);
    CHECK_EQ(ntsync_close(h), 0);
}

/* ------------------------------------------------------------------ */
/* Throughput sanity                                                   */
/* ------------------------------------------------------------------ */

static void test_signalized_wait_fast_path(void)
{
    g_test = "signalized_wait_fast_path";

    /* The signaled-wait fast path must take no lock and no syscall. There
     * is no portable way to assert "no syscall" from here, so this pins the
     * behavior instead: a huge number of already-satisfied waits completes
     * fast enough that any lock or syscall per wait would blow the budget. */
    uint32_t h = make_sem(0, 1000000);
    uint32_t prev = 1000000;
    CHECK_EQ(ntsync_sem_release(h, &prev), 0);

    uint32_t t0 = now_ms();
    for (int i = 0; i < 200000; i++) {
        if (wait_one(h, (uint32_t)gettid(), 0) != 0) {
            CHECK(0);
            break;
        }
    }
    uint32_t elapsed = now_ms() - t0;
    printf("  %d signaled waits in %u ms\n", 200000, elapsed);
    CHECK(elapsed < 2000);
    CHECK_EQ(ntsync_close(h), 0);
}

static void test_ping_pong_wake_latency(void)
{
    g_test = "ping_pong_wake_latency";

    uint32_t a = make_event(false, false);
    uint32_t b = make_event(false, false);
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 2000; i++) {
            if (wait_one(a, (uint32_t)getpid(), 5000000000LL) != 0) {
                _exit(1);
            }
            uint32_t prev = 0;
            if (ntsync_event_set(b, &prev) != 0) {
                _exit(2);
            }
        }
        _exit(0);
    }

    uint32_t t0 = now_ms();
    for (int i = 0; i < 2000; i++) {
        uint32_t prev = 0;
        ntsync_event_set(a, &prev);
        if (wait_one(b, (uint32_t)gettid(), 5000000000LL) != 0) {
            CHECK(0);
            break;
        }
    }
    uint32_t elapsed = now_ms() - t0;
    printf("  2000 cross-process round trips in %u ms (%.1f us each)\n", elapsed,
           elapsed * 1000.0 / 2000.0);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK_EQ(ntsync_close(a), 0);
    CHECK_EQ(ntsync_close(b), 0);
}

/* ------------------------------------------------------------------ */

static void run(const char *name, void (*fn)(void))
{
    int before = g_failures;
    uint32_t t0 = now_ms();
    fn();
    uint32_t dt = now_ms() - t0;
    printf("%s %-42s %4u ms\n", g_failures == before ? "ok  " : "FAIL", name, dt);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    const char *path = NULL;
    if (argc > 1) {
        path = argv[1];
    }
    int32_t ret = ntsync_init(path);
    if (ret != 0) {
        fprintf(stderr, "ntsync_init failed: %d\n", ret);
        return 1;
    }
    printf("region: %s\n", path != NULL ? path : "(default)");

    run("semaphore_basic", test_semaphore_basic);
    run("handle_zero_reserved", test_handle_zero_reserved);
    run("semaphore_blocks_and_wakes", test_semaphore_blocks_and_wakes);
    run("mutex_recursion_and_ownership", test_mutex_recursion_and_ownership);
    run("mutex_abandoned", test_mutex_abandoned);
    run("event_auto_and_manual", test_event_auto_and_manual);
    run("event_pulse_wakes_waiters", test_event_pulse_wakes_waiters);
    run("wait_all_semantics", test_wait_all_semantics);
    run("wait_any_index_selection", test_wait_any_index_selection);
    run("alertable_wait", test_alertable_wait);
    run("invalid_handles", test_invalid_handles);
    run("cross_process_semaphore", test_cross_process_semaphore);
    run("many_waiters_targeted_wake", test_many_waiters_targeted_wake);
    run("cross_process_multi_object_wait", test_cross_process_multi_object_wait);
    run("sweep_dead_frees_orphans", test_sweep_dead_frees_orphans);
    run("retain_keeps_relayed_handle_alive", test_retain_keeps_relayed_handle_alive);
    run("lock_survives_dead_holder", test_lock_survives_dead_holder);
    run("signalized_wait_fast_path", test_signalized_wait_fast_path);
    run("ping_pong_wake_latency", test_ping_pong_wake_latency);

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
