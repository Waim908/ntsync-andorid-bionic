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
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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

    /* The kernel rejects duplicates only for wait-all. wait-any keeps the
     * first matching index, which is exactly what NT apps pass through. */
    uint32_t h = make_event(true, true);
    uint32_t dup[2] = { h, h };
    uint32_t idx = 99;
    CHECK_EQ(wait_n(dup, 2, 1, false, 0, 0, &idx), 0);
    CHECK_EQ(idx, 0);
    CHECK_EQ(wait_n(dup, 2, 1, true, 0, 0, NULL), -EINVAL);

    /* owner == 0 is invalid, even with no mutex in the set. */
    CHECK_EQ(wait_one(h, 0, 0), -EINVAL);

    /* pad and unknown flag bits are rejected, like setup_wait. */
    struct ntsync_wait_args args;
    memset(&args, 0, sizeof(args));
    args.timeout = UINT64_MAX;
    args.objs = (uint64_t)(uintptr_t)&h;
    args.count = 1;
    args.owner = 1;
    args.pad = 1;
    CHECK_EQ(ntsync_wait_any(&args), -EINVAL);
    args.pad = 0;
    args.flags = 0x80;
    CHECK_EQ(ntsync_wait_any(&args), -EINVAL);

    /* count == 0: wait-any times out (nothing can satisfy it), wait-all is
     * trivially satisfied, like the kernel. */
    args.flags = 0;
    args.count = 0;
    args.objs = 0;
    args.timeout = deadline_ns(1000000); /* 1 ms */
    CHECK_EQ(ntsync_wait_any(&args), -ETIMEDOUT);
    CHECK_EQ(ntsync_wait_all(&args), 0);
    CHECK_EQ(args.index, 0);

    /* Closing an object fails the waits of other processes. */
    CHECK_EQ(ntsync_close(h), 0);
    CHECK_EQ(wait_one(h, 1, 0), -EINVAL);
}

static void test_alert_priority_objects_first(void)
{
    g_test = "alert_priority_objects_first";

    /* Kernel contract: objects are evaluated before the alert, so a wait
     * where both became ready reports the object, not WAIT_IO_COMPLETION. */
    uint32_t sem = make_sem(1, 2);
    uint32_t alert = make_event(true, true);
    uint32_t handles[1] = { sem };

    uint32_t index = 99;
    CHECK_EQ(wait_n(handles, 1, 1, false, 1000000000LL, alert, &index), 0);
    CHECK_EQ(index, 0); /* the semaphore, not the alert */

    /* Both still ready? consume the token by hand, then the alert is the
     * only answer and index == count is the contract. */
    struct ntsync_sem_args sa = { .count = 0, .max = 2 };
    index = 99;
    CHECK_EQ(ntsync_sem_read(sem, &sa), 0);
    CHECK_EQ(sa.count, 0);
    CHECK_EQ(wait_n(handles, 1, 1, false, 1000000000LL, alert, &index), 0);
    CHECK_EQ(index, 1); /* index == count: alert path */

    CHECK_EQ(ntsync_close(sem), 0);
    CHECK_EQ(ntsync_close(alert), 0);
}

/* ------------------------------------------------------------------ */
/* Doorbell fd + non-blocking try (the wineserver poll consumer)        */
/* ------------------------------------------------------------------ */

static void test_doorbell_fd(void)
{
    g_test = "doorbell_fd";

    uint32_t ev = make_event(false, false);
    int fd = -1;
    CHECK_EQ(ntsync_obj_fd(ev, &fd), 0);
    CHECK(fd >= 0);

    /* Same handle: same number, one shared reference each. */
    int again = -1;
    CHECK_EQ(ntsync_obj_fd(ev, &again), 0);
    CHECK_EQ(again, fd);

    struct pollfd pf = { .fd = fd, .events = POLLIN };
    CHECK_EQ(poll(&pf, 1, 0), 0); /* unsignaled: nothing armed */

    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_set(ev, &prev), 0);
    CHECK_EQ(poll(&pf, 1, 100), 1); /* the set edge armed it */
    CHECK(pf.revents & POLLIN);

    /* Consumer protocol: drain, re-check, acquire. Draining the doorbell
     * while the object is still signaled is normal - the fd is a hint,
     * try_wait is the authority. */
    uint64_t tokens = 0;
    CHECK_EQ(read(fd, &tokens, sizeof(tokens)), (ssize_t)sizeof(tokens));
    CHECK(tokens >= 1);
    pf.revents = 0;
    CHECK_EQ(poll(&pf, 1, 0), 0); /* drained */

    uint32_t idx = 99, dead = 99;
    CHECK_EQ(ntsync_try_wait(1, &ev, 0, 1, &idx, &dead), 0);
    CHECK_EQ(idx, 0);
    /* consumed: now unsignaled, and try_wait says so. */
    CHECK_EQ(ntsync_try_wait(1, &ev, 0, 1, &idx, &dead), -ETIMEDOUT);

    /* A second set writes a fresh token. */
    CHECK_EQ(ntsync_event_set(ev, &prev), 0);
    CHECK_EQ(poll(&pf, 1, 100), 1);

    /* References: the first unbind keeps the fd alive, the last closes it. */
    CHECK_EQ(ntsync_unbind_fd(ev), 0); /* refs: 2 -> 1 */
    CHECK_EQ(poll(&pf, 1, 0), 1); /* still open, still armed */
    CHECK_EQ(ntsync_unbind_fd(ev), 0); /* refs: 1 -> 0, close */
    pf.revents = 0;
    poll(&pf, 1, 0); /* number closed: POLLNVAL one way or the other */
    CHECK(pf.revents & POLLNVAL);

    CHECK_EQ(ntsync_close(ev), 0);
}

static void test_doorbell_seed_and_types(void)
{
    g_test = "doorbell_seed_and_types";

    /* An object that is already satisfiable at bind time must arrive
     * armed, or a consumer that binds after the signal never wakes. */
    uint32_t sem = make_sem(1, 4);
    int fd = -1;
    CHECK_EQ(ntsync_obj_fd(sem, &fd), 0);
    struct pollfd pf = { .fd = fd, .events = POLLIN };
    CHECK_EQ(poll(&pf, 1, 0), 1);

    uint32_t idx = 99;
    CHECK_EQ(ntsync_try_wait(1, &sem, 0, 1, &idx, NULL), 0);
    /* The seed token is still sitting in the fd: draining is the
     * consumer's job after a poll wake, and a drained-but-ready or
     * armed-but-empty fd are both allowed. What must never happen is an
     * edge without a token - exercised by the mutex case below. */
    CHECK_EQ(poll(&pf, 1, 0), 1);
    uint64_t tokens;
    CHECK_EQ(read(fd, &tokens, sizeof(tokens)), (ssize_t)sizeof(tokens));

    /* mutex: locked at creation -> unarmed; unlock -> edge. */
    uint32_t mu = make_mutex(4242, 1);
    int mfd = -1;
    CHECK_EQ(ntsync_obj_fd(mu, &mfd), 0);
    pf.fd = mfd;
    CHECK_EQ(poll(&pf, 1, 0), 0);
    struct ntsync_mutex_args ma = { .owner = 4242, .count = 1 };
    CHECK_EQ(ntsync_mutex_unlock(mu, &ma), 0);
    CHECK_EQ(poll(&pf, 1, 100), 1);

    /* seq semantics: events carry a pulse sequence, others 0. */
    uint64_t seq = 12345;
    CHECK_EQ(ntsync_obj_seq(mu, &seq), 0);
    CHECK_EQ(seq, 0);
    CHECK_EQ(ntsync_obj_seq(sem, &seq), 0);
    CHECK_EQ(seq, 0);
    CHECK_EQ(ntsync_obj_seq(sem, NULL), -EFAULT);

    /* Unbind what is still referenced, then destroy. */
    CHECK_EQ(ntsync_unbind_fd(mu), 0);
    CHECK_EQ(ntsync_unbind_fd(sem), 0);
    CHECK_EQ(ntsync_close(mu), 0);
    CHECK_EQ(ntsync_close(sem), 0);
}

static void test_armed_pulse_delivery(void)
{
    g_test = "armed_pulse_delivery";

    /* Kernel delivery rules for PulseEvent, via armed waits:
     * auto-reset gives the pulse to exactly one registered waiter;
     * manual-reset delivers to all of them; nobody who joins later ever
     * sees it. */

    /* auto: one delivery, two armed waiters */
    uint32_t auto_ev = make_event(false, false);
    uint32_t ta = 0, tb = 0, idx = 99;
    CHECK_EQ(ntsync_arm(1, &auto_ev, 0, 1, 0, &ta), 0);
    CHECK_EQ(ntsync_arm(1, &auto_ev, 0, 2, 0, &tb), 0);
    CHECK_EQ(ntsync_armed_probe(ta, &idx, NULL), -EAGAIN);

    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_pulse(auto_ev, &prev), 0);

    /* Exactly one of the two armed waiters may take the pulse; which one
     * depends on queue order, so assert the split, not the identity. */
    int32_t ra = ntsync_armed_probe(ta, &idx, NULL);
    int32_t rb = ntsync_armed_probe(tb, &idx, NULL);
    CHECK_EQ((ra == 0) + (rb == 0), 1);
    CHECK_EQ((ra == -EAGAIN) + (rb == -EAGAIN), 1);
    if (ra == -EAGAIN) {
        CHECK_EQ(ntsync_disarm(ta), 0);
    }
    if (rb == -EAGAIN) {
        CHECK_EQ(ntsync_disarm(tb), 0);
    }
    CHECK_EQ(ntsync_close(auto_ev), 0);

    /* manual: every armed waiter is delivered */
    uint32_t man_ev = make_event(true, false);
    uint32_t tc = 0, td = 0;
    CHECK_EQ(ntsync_arm(1, &man_ev, 0, 1, 0, &tc), 0);
    CHECK_EQ(ntsync_arm(1, &man_ev, 0, 2, 0, &td), 0);
    CHECK_EQ(ntsync_event_pulse(man_ev, &prev), 0);
    CHECK_EQ(ntsync_armed_probe(tc, &idx, NULL), 0);
    CHECK_EQ(ntsync_armed_probe(td, &idx, NULL), 0);
    /* a fresh state-only probe: the pulse left nothing observable */
    CHECK_EQ(ntsync_try_wait(1, &man_ev, 0, 1, &idx, NULL), -ETIMEDOUT);
    CHECK_EQ(ntsync_close(man_ev), 0);

    /* armed wait on a semaphore edge, plus plain disarm */
    uint32_t sem = make_sem(0, 4);
    uint32_t te = 0;
    CHECK_EQ(ntsync_arm(1, &sem, 0, 1, 0, &te), 0);
    CHECK_EQ(ntsync_armed_probe(te, &idx, NULL), -EAGAIN);
    prev = 1; /* input: tokens to add */
    CHECK_EQ(ntsync_sem_release(sem, &prev), 0);
    CHECK_EQ(ntsync_armed_probe(te, &idx, NULL), 0);
    uint32_t tf = 0;
    CHECK_EQ(ntsync_arm(1, &sem, 0, 1, 0, &tf), 0);
    CHECK_EQ(ntsync_disarm(tf), 0);
    CHECK_EQ(ntsync_armed_probe(tf, &idx, NULL), -EINVAL);
    CHECK_EQ(ntsync_disarm(tf), -EINVAL);
    CHECK_EQ(ntsync_close(sem), 0);

    /* armed wait-all + alert */
    uint32_t s2 = make_sem(0, 2);
    uint32_t e2 = make_event(true, false);
    uint32_t alert = make_event(true, false);
    uint32_t both[2] = { s2, e2 };
    uint32_t tg = 0;
    CHECK_EQ(ntsync_arm(2, both, 1, 7, alert, &tg), 0);
    CHECK_EQ(ntsync_armed_probe(tg, &idx, NULL), -EAGAIN);
    prev = 1;
    CHECK_EQ(ntsync_sem_release(s2, &prev), 0);
    CHECK_EQ(ntsync_armed_probe(tg, &idx, NULL), -EAGAIN); /* e2 missing */
    CHECK_EQ(ntsync_event_set(e2, &prev), 0);
    CHECK_EQ(ntsync_armed_probe(tg, &idx, NULL), 0);
    CHECK_EQ(idx, 0);
    /* s2 consumed atomically with e2 */
    struct ntsync_sem_args sa;
    CHECK_EQ(ntsync_sem_read(s2, &sa), 0);
    CHECK_EQ(sa.count, 0);
    /* alert fires through the same arm */
    uint32_t th = 0;
    CHECK_EQ(ntsync_arm(2, both, 1, 7, alert, &th), 0);
    CHECK_EQ(ntsync_event_set(alert, &prev), 0);
    CHECK_EQ(ntsync_armed_probe(th, &idx, NULL), 0);
    CHECK_EQ(idx, 2); /* index == count: the alert answered */
    /* nothing was consumed by the alert path */
    struct ntsync_event_args ea;
    CHECK_EQ(ntsync_event_read(e2, &ea), 0);
    CHECK_EQ(ea.signaled, 1); /* alert answer must not consume objects */
    CHECK_EQ(ntsync_close(s2), 0);
    CHECK_EQ(ntsync_close(e2), 0);
    CHECK_EQ(ntsync_close(alert), 0);
}

/* ------------------------------------------------------------------ */
/* Relay: exec'd process, SCM_RIGHTS doorbell, bind, acquire           */
/* ------------------------------------------------------------------ */

static int send_fd_payload(int sock, int fd, uint32_t handle, uint32_t nonce)
{
    struct msghdr m;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int))];
    uint32_t payload[2] = { handle, nonce };

    memset(&m, 0, sizeof(m));
    memset(cbuf, 0, sizeof(cbuf));
    iov.iov_base = payload;
    iov.iov_len = sizeof(payload);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = cbuf;
    m.msg_controllen = sizeof(cbuf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));

    return sendmsg(sock, &m, 0) == (ssize_t)sizeof(payload) ? 0 : -errno;
}

static int recv_fd_payload(int sock, int *fd, uint32_t *handle, uint32_t *nonce)
{
    struct msghdr m;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int))];
    uint32_t payload[2];

    memset(&m, 0, sizeof(m));
    iov.iov_base = payload;
    iov.iov_len = sizeof(payload);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = cbuf;
    m.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(sock, &m, 0);
    if (n != (ssize_t)sizeof(payload)) {
        return n < 0 ? -errno : EIO;
    }
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    if (c == NULL || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len != CMSG_LEN(sizeof(int))) {
        return EBADMSG;
    }
    *fd = *(int *)CMSG_DATA(c);
    *handle = payload[0];
    *nonce = payload[1];
    return 0;
}

/* Child mode (see main). Receives (doorbell fd, handle, nonce) on sock,
 * adopts them exactly like ntdll would after a wineserver relay, and must
 * observe the parent's SetEvent through the shared doorbell, then acquire
 * the object itself. Exit code 0 = the whole relay path worked. */
static int child_relay(int sock)
{
    int fd = -1;
    uint32_t handle = 0, nonce = 0;
    if (recv_fd_payload(sock, &fd, &handle, &nonce) != 0) {
        return 2;
    }
    uint32_t mine = 0;
    if (ntsync_region_nonce(&mine) != 0 || mine != nonce) {
        return 3;
    }
    if (ntsync_bind_fd(fd, handle) != 0) {
        return 4;
    }
    if (write(sock, "R", 1) != 1) {
        return 5;
    }
    struct pollfd pf = { .fd = fd, .events = POLLIN };
    if (poll(&pf, 1, 3000) != 1) {
        return 6;
    }
    struct ntsync_wait_args args;
    memset(&args, 0, sizeof(args));
    args.timeout = UINT64_MAX;
    args.objs = (uint64_t)(uintptr_t)&handle;
    args.count = 1;
    args.owner = 1;
    if (ntsync_wait_any(&args) != 0) {
        return 7;
    }
    return 0;
}

static const char *g_self_path;      /* exec'd by the relay child */
static const char *g_region_arg;     /* same path argv the parent got */

static void test_relay_exec_bind(const char *self, const char *region_path)
{
    g_test = "relay_exec_bind";

    uint32_t ev = make_event(false, false); /* auto: the child's wait consumes it */
    int fd = -1;
    CHECK_EQ(ntsync_obj_fd(ev, &fd), 0);
    uint32_t nonce = 0;
    CHECK_EQ(ntsync_region_nonce(&nonce), 0);

    int sv[2];
    CHECK_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        if (sv[0] != 3) {
            dup2(sv[0], 3);
        }
        close(sv[1]);
        if (region_path != NULL) {
            execl(self, self, "--relay-child", "3", region_path, (char *)NULL);
        } else {
            execl(self, self, "--relay-child", "3", (char *)NULL);
        }
        _exit(127);
    }
    close(sv[0]);

    CHECK_EQ(send_fd_payload(sv[1], fd, ev, nonce), 0);
    char ready = 0;
    CHECK_EQ(recv(sv[1], &ready, 1, 0), 1);
    CHECK_EQ(ready, 'R');

    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_set(ev, &prev), 0); /* the child polls for this */

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 0);

    /* The child consumed the event through the shared table: the parent's
     * view must agree. */
    struct ntsync_event_args ea;
    CHECK_EQ(ntsync_event_read(ev, &ea), 0);
    CHECK_EQ(ea.signaled, 0);

    close(sv[1]);
    CHECK_EQ(ntsync_unbind_fd(ev), 0);
    CHECK_EQ(ntsync_close(ev), 0);
}

static void test_relay_exec_bind_shim(void)
{
    test_relay_exec_bind(g_self_path, g_region_arg);
}

/* ------------------------------------------------------------------ */
/* Rollback announces its edge (F2 regression)                         */
/* ------------------------------------------------------------------ */

/*
 * A blocking waiter cannot demonstrate the F2 hole: the engine registers
 * before it re-checks, so a rollback that lands mid-flight is caught by the
 * next round anyway. A doorbell consumer has no such self-healing: if the
 * rollback does not announce the restored edge, the fd stays silent and a
 * select()-based wineserver never re-evaluates. This is the shape that
 * regression test actually pins: one wait-all round takes the only token,
 * fails on the never-signaled event, and rolls it back - the doorbell must
 * light up, and the armed probe must then win the restored token.
 */
static void test_rollback_wakes_waiter(void)
{
    g_test = "rollback_wakes_waiter";

    uint32_t sem = make_sem(1, 1);
    uint32_t ev = make_event(true, false); /* manual, never signaled */

    int fd = -1;
    CHECK_EQ(ntsync_obj_fd(sem, &fd), 0);
    struct pollfd pf = { .fd = fd, .events = POLLIN };

    /* Remove the seed token so the only thing that can arm the fd in this
     * test is the rollback edge itself. */
    CHECK_EQ(poll(&pf, 1, 0), 1);
    uint64_t tokens;
    CHECK_EQ(read(fd, &tokens, sizeof(tokens)), (ssize_t)sizeof(tokens));
    CHECK_EQ(poll(&pf, 1, 0), 0);

    uint32_t token = 0, idx = 99;
    CHECK_EQ(ntsync_arm(1, &sem, 0, 7, 0, &token), 0);

    struct ntsync_wait_args args;
    uint32_t both[2] = { sem, ev };
    memset(&args, 0, sizeof(args));
    args.timeout = 0;
    args.objs = (uint64_t)(uintptr_t)both;
    args.count = 2;
    args.owner = 1;
    CHECK_EQ(ntsync_wait_all(&args), -ETIMEDOUT);

    /* The rollback restored the token: announced or lost. */
    CHECK_EQ(poll(&pf, 1, 200), 1);
    CHECK_EQ(ntsync_armed_probe(token, &idx, NULL), 0);
    CHECK_EQ(idx, 0);

    CHECK_EQ(ntsync_unbind_fd(sem), 0);
    CHECK_EQ(ntsync_close(sem), 0);
    CHECK_EQ(ntsync_close(ev), 0);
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
/* Reference counting                                                  */
/* ------------------------------------------------------------------ */

static void test_dup_close_refcount(void)
{
    g_test = "dup_close_refcount";

    /* dup adds a reference to this process's hold; the first close must drop
     * only that one and leave the object usable. Before the reference count
     * existed the first close freed the slot for everybody and the second
     * call failed with EINVAL. */
    uint32_t h = make_event(false, false);
    uint32_t dup = 0;
    CHECK_EQ(ntsync_dup(h, &dup), 0);
    CHECK_EQ(dup, h);

    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_set(h, &prev), 0);
    CHECK_EQ(ntsync_close(h), 0);

    /* Still alive: the second reference is outstanding. */
    struct ntsync_event_args ea;
    CHECK_EQ(ntsync_event_read(h, &ea), 0);
    CHECK_EQ(ea.signaled, 1);

    /* Releasing the last reference destroys the object. */
    CHECK_EQ(ntsync_close(dup), 0);
    CHECK_EQ(ntsync_event_read(h, &ea), -EINVAL);
}

static void test_close_does_not_kill_other_process(void)
{
    g_test = "close_does_not_kill_other_process";

    /* The creator closing its handle must not destroy an object another
     * process is holding: it only drops the creator's reference. */
    int fds[2];
    CHECK_EQ(pipe(fds), 0);

    uint32_t h = make_event(false, false);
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
        /* Wait for the creator to close its own handle, then keep using it. */
        uint32_t prev = 0;
        if (ntsync_event_set(relayed, &prev) != 0) {
            _exit(3);
        }
        usleep(200000);
        struct ntsync_event_args ea;
        int ok = ntsync_event_read(relayed, &ea) == 0 && ea.signaled == 1;
        _exit(ok ? 0 : 4);
    }

    close(fds[0]);
    CHECK_EQ(write(fds[1], &h, sizeof(h)), (ssize_t)sizeof(h));
    close(fds[1]);
    usleep(50000);

    /* The creator drops its reference while the child still holds one. */
    CHECK_EQ(ntsync_close(h), 0);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* The child is gone, so the sweep can reclaim what it held. */
    ntsync_sweep_dead();
}

static void test_retain_is_per_hold(void)
{
    g_test = "retain_is_per_hold";

    /* Two retains from the same process are two holds: one release must not
     * drop both. This is the case that a per-pid set got wrong. */
    uint32_t h = make_event(false, false);
    CHECK_EQ(ntsync_retain(h), 0);
    CHECK_EQ(ntsync_retain(h), 0);

    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_set(h, &prev), 0);

    CHECK_EQ(ntsync_release(h), 0);
    struct ntsync_event_args ea;
    CHECK_EQ(ntsync_event_read(h, &ea), 0);

    CHECK_EQ(ntsync_release(h), 0);
    /* Creation's own reference is still there. */
    CHECK_EQ(ntsync_event_read(h, &ea), 0);

    CHECK_EQ(ntsync_close(h), 0);
    CHECK_EQ(ntsync_event_read(h, &ea), -EINVAL);
}

static void test_creator_dies_holder_closes(void)
{
    g_test = "creator_dies_holder_closes";

    /* The creator dies without closing, then the last holder closes: the
     * slot cannot be freed by that close (it drops the count to the dead
     * creator's reference, and proving the creator dead would need a kill(2)
     * under the region lock), so the sweep has to reclaim it. Without this
     * path the object leaks for the lifetime of the region. */
    int fds[2];
    CHECK_EQ(pipe(fds), 0);

    pid_t pid = fork();
    if (pid == 0) {
        close(fds[1]);
        uint32_t h = 0;
        struct ntsync_event_args a = { .manual = 0, .signaled = 0 };
        if (ntsync_create_event(&h, &a) != 0) {
            _exit(1);
        }
        if (write(fds[0], &h, sizeof(h)) != (ssize_t)sizeof(h)) {
            _exit(2);
        }
        close(fds[0]);
        /* Die without closing: the creator's reference goes with us. */
        _exit(0);
    }

    close(fds[0]);
    uint32_t relayed = 0;
    CHECK_EQ(read(fds[1], &relayed, sizeof(relayed)), (ssize_t)sizeof(relayed));
    close(fds[1]);

    int status = 0;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Still alive after the creator died, because this process holds it. */
    CHECK_EQ(ntsync_retain(relayed), 0);
    uint32_t prev = 0;
    CHECK_EQ(ntsync_event_set(relayed, &prev), 0);

    /* Dropping the last live hold leaves only the dead creator's reference. */
    CHECK_EQ(ntsync_close(relayed), 0);

    /* The sweep is what finishes it off. */
    CHECK(ntsync_sweep_dead() >= 1);
    struct ntsync_event_args ea;
    CHECK_EQ(ntsync_event_read(relayed, &ea), -EINVAL);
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
    /* Usage: test_ntsync [region-path]
     *        test_ntsync [region-path] --relay-child <sockfd>
     * The second form is the fork+exec child of test_relay_exec_bind; the
     * region path stays argv-wise identical so both processes resolve the
     * same file through the same rules. */
    const char *path = NULL;
    bool relay_child = false;
    int relay_sock = 3;
    int skip_next = 0;

    for (int i = 1; i < argc; i++) {
        if (skip_next) {
            skip_next = 0;
            continue;
        }
        if (strcmp(argv[i], "--relay-child") == 0) {
            relay_child = true;
            if (i + 1 < argc) {
                relay_sock = atoi(argv[i + 1]);
                skip_next = 1; /* the socket number is not a path */
            }
        } else if (path == NULL) {
            path = argv[i];
        }
    }

    int32_t ret = ntsync_init(path);
    if (ret != 0) {
        fprintf(stderr, "ntsync_init failed: %d\n", ret);
        return 1;
    }
    if (relay_child) {
        _exit(child_relay(relay_sock));
    }
    g_self_path = "/proc/self/exe";
    g_region_arg = path;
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
    run("alert_priority_objects_first", test_alert_priority_objects_first);
    run("invalid_handles", test_invalid_handles);
    run("doorbell_fd", test_doorbell_fd);
    run("doorbell_seed_and_types", test_doorbell_seed_and_types);
    run("armed_pulse_delivery", test_armed_pulse_delivery);
    run("relay_exec_bind", test_relay_exec_bind_shim);
    run("rollback_wakes_waiter", test_rollback_wakes_waiter);
    run("cross_process_semaphore", test_cross_process_semaphore);
    run("many_waiters_targeted_wake", test_many_waiters_targeted_wake);
    run("cross_process_multi_object_wait", test_cross_process_multi_object_wait);
    run("sweep_dead_frees_orphans", test_sweep_dead_frees_orphans);
    run("retain_keeps_relayed_handle_alive", test_retain_keeps_relayed_handle_alive);
    run("dup_close_refcount", test_dup_close_refcount);
    run("close_does_not_kill_other_process", test_close_does_not_kill_other_process);
    run("retain_is_per_hold", test_retain_is_per_hold);
    run("creator_dies_holder_closes", test_creator_dies_holder_closes);
    run("lock_survives_dead_holder", test_lock_survives_dead_holder);
    run("signalized_wait_fast_path", test_signalized_wait_fast_path);
    run("ping_pong_wake_latency", test_ping_pong_wake_latency);

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
