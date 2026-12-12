/*
 * ntsync-android-bionic - shared region setup.
 *
 * Copyright (C) 2026 Waim908 <waimxj449@foxmail.com>
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Every process that opens the same path maps the same file and therefore
 * sees the same objects. The first opener creates and initializes it under
 * flock; later ones only verify the header and map it.
 *
 * Two rules keep version transitions safe, and both exist because of bugs
 * the Rust implementation hit first:
 *
 *   1. The layout version is part of the *filename*, not just the header.
 *      Builds with different layouts never open the same file at all.
 *   2. A file whose size or header does not match is unlinked and
 *      recreated, never truncated or zeroed in place. An in-place
 *      truncate would SIGBUS any process that still has the old inode
 *      mapped (a wineserver from the previous build, mid-transition).
 *      Unlinking leaves those processes on their own ghost inode, which
 *      keeps working until they exit.
 *
 * Initialization writes only the header and reserved slot 0. Slots and
 * waiter nodes are handed out by cursor (next_scan / node_fresh), so a
 * freshly created ~1 MB region costs about two pages of RSS and grows
 * only as objects and waiters actually arrive.
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ntsync_internal.h"

/* One lock for the one-time open. Never held across a region operation. */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static ntsync_region *g_region;
static int g_region_err;
static char g_region_path[512];
/* Path handed to ntsync_init, or empty for the environment default. Read
 * exactly once inside open_default. */
static char g_requested_path[512];

static size_t region_size(void)
{
    return (size_t)HEADER_BYTES + SLOT_BYTES + NODE_BYTES + HOLDER_BYTES;
}

ntsync_header *ntsync_hdr(ntsync_region *r)
{
    return (ntsync_header *)r->base;
}

ntsync_slot *ntsync_slot_at(ntsync_region *r, uint32_t index)
{
    return (ntsync_slot *)(r->base + HEADER_BYTES + (size_t)index * sizeof(ntsync_slot));
}

ntsync_node *ntsync_node_at(ntsync_region *r, uint32_t index)
{
    return (ntsync_node *)(r->base + HEADER_BYTES + SLOT_BYTES +
                           (size_t)index * sizeof(ntsync_node));
}

ntsync_holders *ntsync_holders_at(ntsync_region *r, uint32_t index)
{
    return (ntsync_holders *)(r->base + HEADER_BYTES + SLOT_BYTES + NODE_BYTES +
                              (size_t)index * sizeof(ntsync_holders));
}

ntsync_slot *ntsync_slot_by_handle(ntsync_region *r, uint32_t handle)
{
    uint32_t index = handle & INDEX_MASK;
    uint32_t generation = handle >> INDEX_BITS;

    if (index >= SLOT_COUNT) {
        return NULL;
    }
    ntsync_slot *slot = ntsync_slot_at(r, index);
    /* state and generation only change under the region lock, so an
     * acquire load here is enough to reject a stale handle without it. */
    if (ld32(&slot->state) != SLOT_USED || ld32(&slot->generation) != generation) {
        return NULL;
    }
    return slot;
}

/*
 * Resolve the region path: explicit argument, else $NTSYNC_SHM, else
 * $TMPDIR/ntsync_userspace.shm.
 *
 * NTSYNC_SHM exists for containerized setups (GameNative and friends) where
 * wineserver and the game run with different TMPDIRs and would otherwise
 * map different files and never see each other's objects. Termux exports
 * TMPDIR for every process, so the default already shares a region across
 * all Wine processes there.
 */
static int resolve_path(const char *path, char *out, size_t out_len)
{
    const char *p = path;

    if (p == NULL || p[0] == '\0') {
        p = getenv("NTSYNC_SHM");
    }
    if (p == NULL || p[0] == '\0') {
        const char *tmp = getenv("TMPDIR");
        if (tmp == NULL || tmp[0] == '\0') {
            return EINVAL;
        }
        int n = snprintf(out, out_len, "%s/ntsync_userspace.shm", tmp);
        return (n > 0 && (size_t)n < out_len) ? 0 : ENAMETOOLONG;
    }
    size_t len = strlen(p);
    if (len + 1 > out_len) {
        return ENAMETOOLONG;
    }
    memcpy(out, p, len + 1);
    return 0;
}

/*
 * Insert the layout version before the final extension so the filename
 * carries it: ntsync_userspace.v1.shm. Keeping .shm as the real extension
 * means a directory listing still groups the regions together.
 */
static void versioned_name(const char *path, char *out, size_t out_len)
{
    const char *dot = strrchr(path, '.');
    if (dot != NULL && strcmp(dot, ".shm") == 0) {
        int stem = (int)(dot - path);
        snprintf(out, out_len, "%.*s.v%u.shm", stem, path, NTSYNC_VERSION);
    } else {
        snprintf(out, out_len, "%s.v%u", path, NTSYNC_VERSION);
    }
}

static void init_lock(ntsync_lock *lock)
{
    lock->word = 0;
    lock->owner_pid = 0;
    lock->owner_tid = 0;
    lock->steal_count = 0;
    lock->repair_count = 0;
    memset(lock->reserved, 0, sizeof(lock->reserved));
}

static void init_header(ntsync_region *r)
{
    ntsync_header *h = ntsync_hdr(r);

    /* The file was ftruncate'd, so everything reads as zero already. Only
     * the fields that are not zero need writing; leaving the rest
     * untouched is what keeps the pages sparse (no page-cache allocation,
     * no flash writeback for memory nobody may ever use). */
    h->magic = NTSYNC_MAGIC;
    h->version = NTSYNC_VERSION;
    h->capacity = SLOT_COUNT;
    h->node_capacity = NODE_COUNT;
    h->holder_capacity = HOLDER_COUNT;
    h->node_free_head = NIL;
    h->node_fresh = 0;
    h->holder_free_head = NIL;
    h->holder_fresh = 0;
    h->next_scan = 0;
    h->sweep_ns = 0;
    /* Region identity for the split-brain check (see ntsync_user.h).
     * arc4random is in bionic's stdlib and glibc >= 2.36; the fallback is
     * only for older host glibc used to run the unit tests. */
#if defined(__BIONIC__) || !defined(__GLIBC__) || __GLIBC__ > 2 || \
    (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 36)
    h->nonce = arc4random();
#else
    {
        uint64_t mix = ntsync_now_ns(CLOCK_MONOTONIC) ^
                       ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)&h;
        h->nonce = (uint32_t)(mix ^ (mix >> 32));
    }
#endif
    init_lock(&h->lock);

    /* Reserve slot 0: handle 0 is the "no alert" sentinel in
     * ntsync_wait_args.alert, so it must never name a real object. pid 0
     * keeps sweep_dead away from it. */
    ntsync_slot *slot0 = ntsync_slot_at(r, 0);
    slot0->w0 = 0;
    slot0->waiter_head = NIL;
    slot0->state = SLOT_USED;
    slot0->generation = 0;
    slot0->obj_type = TYPE_RESERVED;
    slot0->pid = 0;
    slot0->holders_idx = NIL;
    slot0->d = 0;
    slot0->refcount = 0; /* reserved slot: never allocated, never closed */
}

static bool header_matches(ntsync_region *r)
{
    ntsync_header *h = ntsync_hdr(r);
    return h->magic == NTSYNC_MAGIC && h->version == NTSYNC_VERSION &&
           h->capacity == SLOT_COUNT && h->node_capacity == NODE_COUNT &&
           h->holder_capacity == HOLDER_COUNT;
}

/* Returns 0, or ESTALE when the existing file does not match this build. */
static int try_open_and_map(const char *c_path, ntsync_region **out)
{
    int fd = open(c_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        return errno;
    }
    /* Serialize initialization across processes. */
    if (flock(fd, LOCK_EX) != 0) {
        int e = errno;
        close(fd);
        return e;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        flock(fd, LOCK_UN);
        close(fd);
        return e;
    }

    size_t size = region_size();
    if (st.st_size != 0 && (size_t)st.st_size != size) {
        flock(fd, LOCK_UN);
        close(fd);
        return ESTALE;
    }

    bool need_init = (st.st_size == 0);
    if (need_init && ftruncate(fd, (off_t)size) != 0) {
        int e = errno;
        flock(fd, LOCK_UN);
        close(fd);
        return e;
    }

    void *base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        int e = errno;
        flock(fd, LOCK_UN);
        close(fd);
        return e;
    }

    ntsync_region *r = (ntsync_region *)calloc(1, sizeof(*r));
    if (r == NULL) {
        munmap(base, size);
        flock(fd, LOCK_UN);
        close(fd);
        return ENOMEM;
    }
    r->base = (uint8_t *)base;
    r->size = size;

    if (need_init) {
        init_header(r);
    } else if (!header_matches(r)) {
        munmap(base, size);
        free(r);
        flock(fd, LOCK_UN);
        close(fd);
        return ESTALE;
    }

    flock(fd, LOCK_UN);
    close(fd);
    *out = r;
    return 0;
}

int ntsync_region_open(const char *path, ntsync_region **out)
{
    char raw[512];
    char name[512];

    int err = resolve_path(path, raw, sizeof(raw));
    if (err != 0) {
        return err;
    }
    versioned_name(raw, name, sizeof(name));

    /* A stale file from an older layout of the same version number is
     * unlinked and recreated. Processes that still have it mapped keep
     * their ghost inode, unharmed. */
    for (int attempt = 0; attempt < 4; attempt++) {
        err = try_open_and_map(name, out);
        if (err == 0) {
            snprintf(g_region_path, sizeof(g_region_path), "%s", name);
            return 0;
        }
        if (err != ESTALE) {
            return err;
        }
        unlink(name);
    }
    return ESTALE;
}

static void open_default(void)
{
    const char *path = g_requested_path[0] != '\0' ? g_requested_path : NULL;
    g_region_err = ntsync_region_open(path, &g_region);
    if (g_region_err == 0) {
        ntsync_diag_arm();
        ntsync_debug_log("region ready: %s (pid %d)", g_region_path, (int)getpid());
    }
}

ntsync_region *ntsync_region_get(void)
{
    pthread_once(&g_once, open_default);
    return g_region_err == 0 ? g_region : NULL;
}

/*
 * ntsync_init(path). The first call decides which region this process
 * attaches to; later calls are idempotent no-ops, because every other
 * function has already been routing to that region. A second call with a
 * different path is deliberately ignored rather than silently moving live
 * handles to another file.
 */
int ntsync_region_init_explicit(const char *path)
{
    pthread_mutex_lock(&g_init_mutex);
    if (g_requested_path[0] == '\0' && path != NULL && path[0] != '\0') {
        snprintf(g_requested_path, sizeof(g_requested_path), "%s", path);
    }
    pthread_mutex_unlock(&g_init_mutex);

    ntsync_region *r = ntsync_region_get();
    if (r == NULL) {
        return g_region_err != 0 ? g_region_err : EINVAL;
    }
    return 0;
}
