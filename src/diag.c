/*
 * ntsync-android-bionic - diagnostics and tunables.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * On-device debugging for a library that has no other way to be observed: a
 * Wine game has no console, logcat only captures the launcher's own stdout,
 * and the interesting events (lost wakeups, stuck waits, spin behaviour) only
 * happen under real game load.
 *
 * NTSYNC_DEBUG=1 enables the per-process stats dump and the stuck-wait
 * dump. Everything here is off by default and costs a relaxed load when
 * off.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ntsync_internal.h"

enum {
    STAT_WAIT_CALLS = 0,
    STAT_WAIT_FAST_OK,
    STAT_WAIT_BLOCKED,
    STAT_FUTEX_SLEEPS,
    STAT_LOCK_ACQ,
    STAT_LOCK_CONTENDED,
    STAT_CAS_RETRIES,
    STAT_SIGNAL_OPS,
    STAT_WAKE_WALKS,
    STAT_NODES_REGISTERED,
    STAT_WAKE_LAT_CNT,
    STAT_WAKE_LAT_US_SUM,
    STAT_WAKE_LAT_US_MAX,
    STAT_SPIN_WINS,
    STAT_SPIN_EXHAUSTED,
    STAT_COUNT
};

static const char *const g_stat_names[STAT_COUNT] = {
    "wait_calls",      "wait_fast_ok",    "wait_blocked",   "futex_sleeps",
    "lock_acq",        "lock_contended",  "cas_retries",    "signal_ops",
    "wake_walks",      "nodes_registered", "wake_lat_cnt",  "wake_lat_us_sum",
    "wake_lat_us_max", "spin_wins",       "spin_exhausted",
};

static uint64_t g_stats[STAT_COUNT];
static pthread_once_t g_debug_once = PTHREAD_ONCE_INIT;
static bool g_debug_on;
static pthread_once_t g_dump_once = PTHREAD_ONCE_INIT;

void ntsync_stat_bump(unsigned index)
{
    if (index < STAT_COUNT) {
        __atomic_fetch_add(&g_stats[index], 1u, __ATOMIC_RELAXED);
    }
}

void ntsync_stat_add(unsigned index, uint64_t n)
{
    if (index < STAT_COUNT) {
        __atomic_fetch_add(&g_stats[index], n, __ATOMIC_RELAXED);
    }
}

void ntsync_stat_max(unsigned index, uint64_t n)
{
    if (index >= STAT_COUNT) {
        return;
    }
    uint64_t cur = __atomic_load_n(&g_stats[index], __ATOMIC_RELAXED);
    while (n > cur) {
        if (__atomic_compare_exchange_n(&g_stats[index], &cur, n, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

uint64_t ntsync_stat_get(unsigned index)
{
    return index < STAT_COUNT ? __atomic_load_n(&g_stats[index], __ATOMIC_RELAXED) : 0;
}

/*
 * Raw writes that never panic and never allocate: wineserver and game
 * processes may close or redirect stdout/stderr, and a stdio call that
 * fails there would take the caller down with it. The file under $TMPDIR is
 * the reliable channel for in-game diagnostics.
 */
void ntsync_debug_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;

    /* Every call site is a diagnostic. Without NTSYNC_DEBUG=1 the whole
     * library must stay silent: a Wine game has no console to spare, and
     * logging on every region open or stolen lock would flood logcat. */
    if (!ntsync_debug_enabled()) {
        return;
    }

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n > sizeof(buf) - 2) {
        n = (int)(sizeof(buf) - 2);
    }
    buf[n++] = '\n';
    buf[n] = '\0';

    ssize_t ignored = write(2, buf, (size_t)n);
    ignored = write(1, buf, (size_t)n);
    (void)ignored;

    const char *tmp = getenv("TMPDIR");
    if (tmp != NULL && tmp[0] != '\0') {
        char path[512];
        snprintf(path, sizeof(path), "%s/ntsync_debug.log", tmp);
        FILE *f = fopen(path, "a");
        if (f != NULL) {
            fwrite(buf, 1, (size_t)n, f);
            fclose(f);
        }
    }
}

static void stats_dump(void)
{
    char line[1024];
    int off = snprintf(line, sizeof(line), "ntsync stats (pid %d):", (int)getpid());

    for (unsigned i = 0; i < STAT_COUNT && off > 0 && (size_t)off < sizeof(line); i++) {
        int w = snprintf(line + off, sizeof(line) - (size_t)off, " %s=%llu", g_stat_names[i],
                         (unsigned long long)ntsync_stat_get(i));
        if (w < 0) {
            break;
        }
        off += w;
    }
    ntsync_debug_log("%s", line);
}

static void *stats_thread(void *arg)
{
    (void)arg;
    sleep(1);
    for (;;) {
        stats_dump();
        sleep(10);
    }
    return NULL;
}

/* Start the periodic dump exactly once per process. */
static void diag_start_thread(void)
{
    pthread_t tid;
    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, stats_thread, NULL) != 0) {
        /* No thread: diagnostics are best effort, never fatal. */
    }
    pthread_attr_destroy(&attr);
}

static void debug_init(void)
{
    const char *v = getenv("NTSYNC_DEBUG");
    g_debug_on = (v != NULL && v[0] != '\0' && strcmp(v, "0") != 0);
}

bool ntsync_debug_enabled(void)
{
    pthread_once(&g_debug_once, debug_init);
    return g_debug_on;
}

/* Arm the watchdog/stats at startup. Separate from ntsync_debug_enabled so
 * a caller can enable diagnostics without a region operation first. */
void ntsync_diag_arm(void)
{
    if (!ntsync_debug_enabled()) {
        return;
    }
    pthread_once(&g_dump_once, diag_start_thread);
    ntsync_debug_log("watchdog armed (pid %d)", (int)getpid());
}

int ntsync_diag_format(char *out, uint32_t out_len)
{
    int off = snprintf(out, out_len, "pid=%d", (int)getpid());

    for (unsigned i = 0; i < STAT_COUNT; i++) {
        if (off < 0 || (uint32_t)off >= out_len) {
            return EINVAL;
        }
        int w = snprintf(out + off, out_len - (uint32_t)off, " %s=%llu", g_stat_names[i],
                         (unsigned long long)ntsync_stat_get(i));
        if (w < 0) {
            return EINVAL;
        }
        off += w;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tunables                                                            */
/* ------------------------------------------------------------------ */

static const char *env_str(const char *name)
{
    const char *v = getenv(name);
    return (v != NULL && v[0] != '\0') ? v : NULL;
}

static uint64_t env_u64(const char *name, uint64_t fallback, uint64_t max)
{
    const char *v = env_str(name);
    if (v == NULL) {
        return fallback;
    }
    char *end = NULL;
    unsigned long long parsed = strtoull(v, &end, 10);
    if (end == v) {
        return fallback;
    }
    return parsed > max ? max : (uint64_t)parsed;
}

/* Max spin iterations per blocking wait. Default 0 (off) so behavior is
 * unchanged unless explicitly opted in. Each iteration is a handful of
 * atomic loads, so e.g. 300 iters costs a few microseconds of CPU in
 * exchange for every avoided sleep/wake pair. */
uint32_t ntsync_spin_max_iters(void)
{
    static uint32_t cached = 0xFFFFFFFFu;
    uint32_t v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v == 0xFFFFFFFFu) {
        v = (uint32_t)env_u64("NTSYNC_SPIN_ITERS", 0, 100000);
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* Deadline spin tail in ns. Default 0 (off), capped at 2000 us. */
int64_t ntsync_spin_tail_ns(void)
{
    static int64_t cached = -1;
    int64_t v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v < 0) {
        uint64_t us = env_u64("NTSYNC_SPIN_TAIL_US", 0, 2000);
        v = (int64_t)us * 1000;
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* How much of one core the spin tail may spend, in ns of allowance per
 * second. Default 15 %, 0 = unlimited. */
uint64_t ntsync_spin_tail_budget_ns(void)
{
    static uint64_t cached = UINT64_MAX;
    uint64_t v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v == UINT64_MAX) {
        uint64_t pct = env_u64("NTSYNC_SPIN_TAIL_BUDGET_PCT", 15, 100);
        v = pct * 10000000ULL; /* that fraction of a second, in ns */
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* Auto-sweep cadence, default 30 s, 0 disables. */
uint64_t ntsync_sweep_interval_ns(void)
{
    static uint64_t cached = UINT64_MAX;
    uint64_t v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v == UINT64_MAX) {
        uint64_t secs = env_u64("NTSYNC_SWEEP_INTERVAL_SEC", 30, 86400);
        v = secs * 1000000000ULL;
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v;
}

/*
 * Whether to defer SIGUSR1 around region-lock acquisitions (default on).
 *
 * Wine suspends threads with SIGUSR1. A thread that parks while holding the
 * shared region lock wedges every process on the region, including
 * wineserver, so the signal is blocked for the duration of the critical
 * section. Consumers without a SIGUSR1 handler (i.e. not under Wine) can set
 * NTSYNC_NO_SIGUSR1_BLOCK=1 to skip the two pthread_sigmask syscalls per
 * acquisition; it measurably reduces lock-path CPU under contention.
 */
bool ntsync_sigusr1_block_enabled(void)
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *s = env_str("NTSYNC_NO_SIGUSR1_BLOCK");
        v = (s != NULL && strcmp(s, "0") != 0) ? 0 : 1;
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}

/*
 * Dump the state of every object involved in a stuck wait, so a lost wakeup
 * (object signaled while the waiter slept) can be told apart from a signal
 * that simply never came.
 */
void ntsync_debug_dump_stuck_wait(ntsync_region *r, const uint32_t *handles, uint32_t count,
                                  uint32_t owner, uint32_t alert, bool all, uint64_t elapsed_ms)
{
    ntsync_debug_log("stuck wait: %llu ms, %s owner=%u alert=%#x",
                     (unsigned long long)elapsed_ms, all ? "all" : "any", owner, alert);

    if (ntsync_lock_acquire(r) != 0) {
        return;
    }
    for (uint32_t i = 0; i < count + (alert != 0 ? 1u : 0u); i++) {
        uint32_t h = i < count ? handles[i] : alert;
        ntsync_slot *slot = ntsync_slot_by_handle(r, h);
        if (slot == NULL) {
            ntsync_debug_log("  %#010x <closed/invalid>", h);
            continue;
        }
        const char *type = slot->obj_type == TYPE_EVENT  ? "event"
                           : slot->obj_type == TYPE_MUTEX ? "mutex"
                           : slot->obj_type == TYPE_SEM   ? "sem"
                                                          : "?";
        ntsync_debug_log("  %#010x %s state=%u w0=%#llx d=%llu pid=%u pid_alive=%d gen=%u "
                         "waiters=%d now_signaled=%d",
                         h, type, slot->state, (unsigned long long)ld64(&slot->w0),
                         (unsigned long long)ld64(&slot->d), slot->pid,
                         (int)ntsync_pid_alive(slot->pid), slot->generation,
                         slot->waiter_head != NIL,
                         (int)ntsync_is_locked(slot, owner, ld64(&slot->d)));
    }
    ntsync_lock_release(r);
}
