/*
 * ntsync-android-bionic - internal declarations.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Layout of the shared region (all offsets are fixed, see region.c):
 *
 *   [ header    : 4096 B, one page ]
 *   [ slots     : SLOT_COUNT * 64 B, each slot one cache line ]
 *   [ nodes     : NODE_COUNT * 48 B, waiter nodes + futex words ]
 *   [ holders   : HOLDER_COUNT * 76 B, cross-process holder sets ]
 *
 * The region is file backed and mapped MAP_SHARED by every process that
 * opens the same path. Nothing in it is ever truncated or zeroed in place:
 * a file whose size or version does not match is unlinked and recreated,
 * so a process still mapping the old inode keeps a private ghost copy
 * instead of seeing its memory disappear (which would SIGBUS it).
 */
#ifndef NTSYNC_INTERNAL_H
#define NTSYNC_INTERNAL_H

#include <errno.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "ntsync_user.h"

/* ------------------------------------------------------------------ */
/* Layout constants                                                    */
/* ------------------------------------------------------------------ */

/* "ntsyc_c" - distinct from the Rust implementation's magic so the two
 * libraries can never mistake each other's region for their own. */
#define NTSYNC_MAGIC 0x6E7473796E635F63ULL
/* v2: region nonce (split-brain guard) + per-object doorbell fds.
 * v3: per-object reference count and per-process hold counts, so close()
 *     drops one hold instead of destroying the object for every process.
 * An older file is never read by this build: the version is part of the
 * filename and is rechecked in the header. */
#define NTSYNC_VERSION 3u

#define SLOT_COUNT 16384u
/* v2 doubles the node pool: wineserver-side armed waits (ntsync_arm) hold
 * nodes for as long as a queue entry lives, not just for one blocking
 * call. */
#define NODE_COUNT 16384u
#define HOLDER_COUNT 2048u

#define INDEX_BITS 14u /* log2(SLOT_COUNT) */
#define INDEX_MASK ((1u << INDEX_BITS) - 1u)
#define NIL 0xFFFFFFFFu

#define SLOT_FREE 0u
#define SLOT_USED 1u

#define TYPE_SEM 1u
#define TYPE_MUTEX 2u
#define TYPE_EVENT 3u
/* Slot 0 is reserved forever: handle 0 is the "no alert" sentinel in
 * ntsync_wait_args.alert, so it must never be handed out as a real object. */
#define TYPE_RESERVED 4u

#define MAX_HOLDERS 8u
#define HOLDER_OVERFLOW 0x80000000u

#define HEADER_BYTES 4096u
#define SLOT_BYTES (SLOT_COUNT * sizeof(ntsync_slot))
#define NODE_BYTES (NODE_COUNT * sizeof(ntsync_node))
#define HOLDER_BYTES (HOLDER_COUNT * sizeof(ntsync_holders))

/* next_scan flag: set once the allocation cursor has wrapped the table.
 * Until then slots at or above the cursor were never handed out, so the
 * sweep must not read them: that would fault untouched pages into RSS. */
#define SCAN_WRAPPED 0x80000000u

/* ------------------------------------------------------------------ */
/* Shared structures                                                   */
/* ------------------------------------------------------------------ */

/*
 * One object slot, exactly one 64 byte cache line.
 *
 * The hot fields (w0, waiter_head, state) sit in the first 40 bytes so a
 * signaler and a waiter always touch one line. `w0` packs the whole object
 * state so every signal operation is a single CAS:
 *
 *   sem:   hi32 = max,   lo32 = count
 *   mutex: hi32 = count (31 bits) | ownerdead<<31, lo32 = owner tid
 *   event: hi32 = manual, lo32 = signaled
 *
 * `d` is the event pulse sequence (see wait.c).
 *
 * `refcount` is the number of live references to the object in the whole
 * region - the creator's plus one per ntsync_retain()/ntsync_dup() that has
 * not been released. Closing the last one frees the slot, exactly like the
 * kernel driver frees an object when its last fd goes away. Only the region
 * lock holders mutate it (create, dup, retain, release, close, sweep), so
 * the signal and wait fast paths never touch this line for it.
 */
typedef struct ntsync_slot {
    uint64_t w0;          /* packed object state, accessed with __atomic */
    uint32_t waiter_head; /* head of this object's waiter list, or NIL */
    uint32_t state;       /* SLOT_FREE / SLOT_USED */
    uint32_t generation;  /* bumped on free, keeps stale handles invalid */
    uint32_t obj_type;    /* TYPE_* */
    uint32_t pid;         /* creator pid, for sweep_dead */
    uint32_t holders_idx; /* index into the holder table, or NIL */
    uint64_t d;           /* event pulse sequence */
    uint32_t refcount;    /* live references across all processes */
    uint32_t reserved[5];
} __attribute__((aligned(64))) ntsync_slot;

/*
 * One waiter node. A thread waiting on N objects allocates N nodes and
 * registers one on each object's waiter list; it sleeps on nodes[0].seq
 * (the "head node"). A signaler detaches the node from its object's list,
 * bumps the head node's seq and FUTEX_WAKEs it.
 *
 * `in_use` is set at allocation and cleared only by the owning waiter, so
 * crash recovery can tell a node that is parked on the free list from one
 * a live waiter still holds.
 */
typedef struct ntsync_node {
    uint32_t seq;         /* futex word (only the head node's is waited on) */
    uint32_t in_use;      /* 1 while a waiter owns this node */
    uint32_t registered;  /* 1 while linked on obj's waiter list */
    uint32_t obj;         /* slot index this node is registered on */
    uint32_t wait_word;   /* head node index whose seq is the futex word */
    uint32_t obj_prev;    /* per-object list links (doubly linked) */
    uint32_t obj_next;
    uint32_t next_free;   /* free list link */
    uint32_t pid;         /* owner pid, for sweep_dead */
    uint32_t pulse;       /* 1 when a pulse was delivered to this waiter */
    uint32_t reserved;
    uint64_t wake_ts;     /* CLOCK_MONOTONIC ns of the last wake (debug) */
} ntsync_node;

/*
 * Processes holding an object besides its creator, and how many holds each
 * one has. Allocated lazily: an object used only by the process that
 * created it never needs one, which is what keeps the slot at one cache
 * line instead of growing it by the 32 bytes an inline array would cost.
 *
 * The count matters because NT lets one process hold several handles (or
 * several duplicated copies of one handle) to the same object: each of
 * them arrives here through ntsync_retain()/ntsync_dup() and each NtClose
 * must drop exactly one. A set of pids alone cannot express that - the
 * first release would erase a record that other live handles still depend
 * on - which is why this is a small array of (pid, count) pairs.
 *
 * wineserver relays handles to other processes, and userspace has no
 * fd-close hook, so the only way to know a holder is gone is to remember
 * who it was. Past MAX_HOLDERS the set overflows and the object is never
 * reaped automatically: a leaked object costs memory, a wrongly freed one
 * costs a game.
 *
 * `in_use` distinguishes an allocated entry from one sitting on the free
 * list, so crash repair can rebuild the free list from scratch without
 * losing or double-linking entries.
 */
typedef struct ntsync_holders {
    uint32_t len;  /* pids stored, plus HOLDER_OVERFLOW when it spilled */
    uint32_t pid[MAX_HOLDERS];
    uint32_t in_use;    /* 1 while this entry belongs to a slot */
    uint32_t next_free; /* free-list link, NIL terminated */
    /* Hold count per pid, parallel to pid[]. Kept last so the fields the
     * sweep compares bytewise stay first. */
    uint32_t count[MAX_HOLDERS];
} ntsync_holders;

/*
 * The region lock.
 *
 * bionic has no robust mutex: pthread_mutexattr_setrobust and
 * pthread_mutex_consistent are absent from libc.map.txt, pthread.h and
 * pthread_mutex.cpp, and bionic's own setpshared comment says it "won't
 * cleanup if a process dies with the mutex held". A plain shared
 * pthread_mutex would therefore wedge every process on the region for
 * good after one crash, so the lock is implemented here:
 *
 *   - fast path is one CAS on `word`, no syscall
 *   - a contender waits on the futex with a timeout, then checks whether
 *     the owner process/thread still exists
 *   - a dead owner's lock is stolen and the region is repaired (lock.c)
 *
 * `word` is 0 when free and 1 when held. The owner is identified by
 * `owner_pid`/`owner_tid`, written after the CAS and cleared before the
 * release store, so a contender that reads owner_pid == 0 knows the owner
 * is between those two stores and simply retries instead of stealing.
 */
typedef struct ntsync_lock {
    uint32_t word;
    uint32_t owner_pid;
    uint32_t owner_tid;
    uint32_t steal_count; /* diagnostics: how often the lock was stolen */
    uint32_t repair_count; /* diagnostics: how often the region was repaired */
    uint32_t reserved[3];
} ntsync_lock;

typedef struct ntsync_header {
    uint64_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t node_capacity;
    uint32_t holder_capacity;

    uint32_t node_free_head;
    /* Lazy node pool: index of the first never-handed-out node. Nodes at
     * or above this cursor were never touched, so their pages stay sparse
     * zero pages until actually needed. Caller holds the region lock. */
    uint32_t node_fresh;
    uint32_t holder_free_head;
    uint32_t holder_fresh;
    uint32_t next_scan;

    uint64_t sweep_ns; /* CLOCK_MONOTONIC ns of the last auto-sweep claim */

    /* Random id chosen when the region is created. Handles name slots, not
     * regions: two processes that end up on different region files (a
     * $TMPDIR mismatch, or a file unlinked and recreated under them) would
     * otherwise silently operate on unrelated slots that happen to share an
     * index and generation. The integrating side reads the nonce after
     * ntsync_init and again after every handle it receives from another
     * process, and must treat a mismatch as an unusable region. */
    uint32_t nonce;

    ntsync_lock lock;
    uint32_t reserved[63];
} ntsync_header;

_Static_assert(sizeof(ntsync_slot) == 64, "slot must be one cache line");
_Static_assert(sizeof(ntsync_header) <= HEADER_BYTES, "header must fit one page");

typedef struct ntsync_region {
    uint8_t *base;
    size_t size;
} ntsync_region;

/* ------------------------------------------------------------------ */
/* Atomic helpers                                                      */
/* ------------------------------------------------------------------ */
/*
 * The shared mapping is plain memory, not a C11 _Atomic object, so the
 * __atomic builtins are used directly instead of atomic_load/store on a
 * casted _Atomic pointer. That keeps the generated code identical while
 * avoiding the type-punning question entirely.
 */

static inline uint32_t ld32(const uint32_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void st32(uint32_t *p, uint32_t v)
{
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static inline void st32_relaxed(uint32_t *p, uint32_t v)
{
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}

static inline uint64_t ld64(const uint64_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void st64(uint64_t *p, uint64_t v)
{
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

/*
 * CAS on a packed state word. On failure *old_out receives the value that
 * was actually there, so the caller's retry loop never reloads the word
 * (that is the whole point of the C11 strong-CAS contract).
 */
static inline bool cas64(uint64_t *p, uint64_t old, uint64_t new, uint64_t *old_out)
{
    uint64_t expected = old;
    bool ok = __atomic_compare_exchange_n(p, &expected, new, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (!ok) {
        *old_out = expected;
    }
    return ok;
}

static inline void fence_seqcst(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* ------------------------------------------------------------------ */
/* Internal API                                                        */
/* ------------------------------------------------------------------ */

/* region.c */
int ntsync_region_open(const char *path, ntsync_region **out);
ntsync_region *ntsync_region_get(void);
int ntsync_region_init_explicit(const char *path);
ntsync_header *ntsync_hdr(ntsync_region *r);
ntsync_slot *ntsync_slot_at(ntsync_region *r, uint32_t index);
ntsync_node *ntsync_node_at(ntsync_region *r, uint32_t index);
ntsync_holders *ntsync_holders_at(ntsync_region *r, uint32_t index);
/* Resolve a handle to a used slot, or NULL. */
ntsync_slot *ntsync_slot_by_handle(ntsync_region *r, uint32_t handle);

/* lock.c */
int ntsync_lock_acquire(ntsync_region *r);
void ntsync_lock_release(ntsync_region *r);
/* Repair the region after a stolen lock. Caller holds the lock. */
void ntsync_region_repair(ntsync_region *r);

/* object.c */
uint32_t ntsync_alloc_slot(ntsync_region *r);
void ntsync_slot_publish(ntsync_region *r, uint32_t handle, uint32_t type, uint64_t w0);
uint32_t ntsync_node_alloc(ntsync_region *r);
void ntsync_node_free(ntsync_region *r, uint32_t index);
void ntsync_node_detach(ntsync_region *r, uint32_t index);
void ntsync_node_register(ntsync_region *r, uint32_t index, uint32_t obj, uint32_t wait_word);
void ntsync_wake_object(ntsync_region *r, uint32_t obj);
void ntsync_wake_waiters_if_any(ntsync_region *r, uint32_t obj);
/* Pulse delivery to the registered waiters of an event (caller holds the
 * region lock): auto marks one node, manual marks all of them. */
void ntsync_pulse_deliver(ntsync_region *r, uint32_t obj, bool manual);
uint32_t ntsync_holder_alloc(ntsync_region *r);
void ntsync_holder_free(ntsync_region *r, uint32_t index);
bool ntsync_is_locked(const ntsync_slot *slot, uint32_t owner);
bool ntsync_try_acquire(ntsync_slot *slot, uint32_t owner, bool *owner_dead_out);
void ntsync_rollback_acquire(ntsync_slot *slot, uint32_t owner, bool owner_dead_was);

/* Packed per-object state words (see the layout comment on ntsync_slot). */
uint64_t ntsync_pack_sem(uint32_t count, uint32_t max);
uint64_t ntsync_pack_mutex(uint32_t owner, uint32_t count, bool ownerdead);
uint64_t ntsync_pack_event(bool signaled, bool manual);

/* sweep.c */
uint32_t ntsync_sweep_dead_locked(ntsync_region *r);
void ntsync_auto_sweep(ntsync_region *r);

/* fdtable.c - process-local doorbell fd bindings.
 *
 * A doorbell fd is an eventfd bound to a slot index in this process only.
 * Every transition that makes an object satisfiable writes one token to it
 * (monotonic: a token per edge, never drained by the writer). A consumer
 * polls it, drains it, then re-checks and acquires through the ordinary
 * non-blocking wait path. A spurious token only costs one re-check; a lost
 * one cannot happen on a state edge, because the write follows the CAS that
 * created the edge. A process that never bound an fd simply does not write
 * the doorbell; its transitions are still seen by every bound process.
 *
 * Bindings are reference counted per slot: bind again with a redundant fd
 * (the same eventfd description arriving a second time) closes the extra fd
 * number and bumps the count; unbind at zero closes and clears. Rebinding
 * with a different generation replaces the entry outright. */
int ntsync_fdtable_ref(uint32_t index, uint32_t gen, int fd);
int ntsync_fdtable_unref(uint32_t index);
int ntsync_fdtable_get(uint32_t index, uint32_t gen); /* -1 if absent/stale */
/* Write one doorbell token if this process has a live binding for index. */
void ntsync_doorbell(ntsync_region *r, uint32_t index);
/* Create an eventfd, bind it to the slot, seed one token when the object is
 * already satisfiable. Returns the fd or -errno. */
int32_t ntsync_doorbell_open(ntsync_region *r, ntsync_slot *slot, uint32_t index, int *out_fd);

/* diag.c */
bool ntsync_debug_enabled(void);
void ntsync_debug_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ntsync_stat_bump(unsigned index);
void ntsync_stat_add(unsigned index, uint64_t n);
void ntsync_stat_max(unsigned index, uint64_t n);
uint64_t ntsync_stat_get(unsigned index);
void ntsync_diag_arm(void);
int ntsync_diag_format(char *out, uint32_t out_len);
void ntsync_debug_dump_stuck_wait(ntsync_region *r, const uint32_t *handles, uint32_t count,
                                  uint32_t owner, uint32_t alert, bool all,
                                  uint64_t elapsed_ms);

/* Tunables, read once from the environment (diag.c). */
uint32_t ntsync_spin_max_iters(void);
int64_t ntsync_spin_tail_ns(void);
uint64_t ntsync_spin_tail_budget_ns(void);
uint64_t ntsync_sweep_interval_ns(void);
bool ntsync_sigusr1_block_enabled(void);

/* wait.c internals shared with api.c */
typedef enum {
    NTSYNC_WAIT_SIGNALED,
    NTSYNC_WAIT_TIMEOUT,
    NTSYNC_WAIT_INVALID,
} ntsync_wait_kind;

typedef struct ntsync_wait_result {
    ntsync_wait_kind kind;
    uint32_t index;
    bool owner_dead;
} ntsync_wait_result;

ntsync_wait_result ntsync_engine_wait_any(const uint32_t *handles, uint32_t count,
                                          uint32_t owner, bool has_timeout, int64_t timeout_ns,
                                          bool realtime, uint32_t alert);
ntsync_wait_result ntsync_engine_wait_all(const uint32_t *handles, uint32_t count,
                                          uint32_t owner, bool has_timeout, int64_t timeout_ns,
                                          bool realtime, uint32_t alert);
ntsync_wait_result ntsync_engine_try(const uint32_t *handles, uint32_t count, uint32_t owner,
                                     bool all);

/* Process liveness: kill(pid, 0), with ESRCH meaning gone. EPERM means the
 * process exists but belongs to another uid (a Wine helper can legitimately
 * do that), so only ESRCH proves it is dead. */
bool ntsync_pid_alive(uint32_t pid);

/* clock helpers */
static inline uint64_t ntsync_now_ns(int clock_id)
{
    struct timespec ts;
    clock_gettime(clock_id, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/*
 * The caller's tid. bionic has had gettid() since API 21; glibc only
 * declares it with _GNU_SOURCE, so the syscall is used directly when the
 * declaration is not visible. The host build exists only to run the tests
 * off-device, but it must still compile warning-free.
 */
static inline uint32_t ntsync_current_tid(void)
{
#if defined(__BIONIC__)
    return (uint32_t)gettid();
#else
    return (uint32_t)syscall(SYS_gettid);
#endif
}

#endif /* NTSYNC_INTERNAL_H */
