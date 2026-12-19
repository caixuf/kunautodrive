#include "shm_arena.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <sys/file.h>
#endif

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t arena_id;
    uint32_t _pad0;
    uint64_t data_capacity;
    _Atomic uint64_t head_seq;
    _Atomic uint64_t epoch;  /* IPC channel generation this arena belongs to */
    _Atomic uint32_t ready;  /* release-stored last by creator; openers
                                acquire-load it before trusting any other
                                header field (atomic publish, R3 general) */
    uint8_t  _reserved[20];
} ShmArenaHeader;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(ShmArenaHeader) == 64, "ShmArenaHeader must be 64 bytes");
#endif

struct ShmArena {
    char            shm_name[SHM_ARENA_NAME_MAX];
    int             fd;
    dev_t           seg_dev;   /* identity for safe unlink */
    ino_t           seg_ino;
    void*           map_base;
    size_t          map_size;
    ShmArenaHeader* hdr;
    uint8_t*        data;
    bool            is_writer;
};

static _Atomic uint32_t g_auto_arena_seq = 1;

static void normalize_shm_name(const char* name, char* out, size_t out_sz) {
    if (!name || !name[0]) {
        snprintf(out, out_sz, "/flow_arena_default");
        return;
    }
    if (name[0] == '/') {
        snprintf(out, out_sz, "%s", name);
    } else {
        snprintf(out, out_sz, "/%s", name);
    }
}

#define SHM_ARENA_MAX_CAPACITY (256u * 1024u * 1024u)
#define SHM_ARENA_CREATE_LOCK_TIMEOUT_MS 1000

/* Per-name creation lock (R4 G4): unlink+O_EXCL create+init is
 * one critical section, so two direct creators cannot unlink
 * each other's segment mid-init. Bounded wait; squatted or
 * unownable lock files refuse creation explicitly. Returns the
 * lock fd (close to release) or -1. */
#if !defined(_WIN32)
static int arena_create_lock(const char* shm_name) {
    char base[SHM_ARENA_NAME_MAX];
    snprintf(base, sizeof(base), "%s",
             shm_name[0] == '/' ? shm_name + 1 : shm_name);
    for (char* q = base; *q; q++) {
        char c = *q;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) *q = '_';
    }
    char lock_path[SHM_ARENA_NAME_MAX + 32];
    snprintf(lock_path, sizeof(lock_path), "/dev/shm/%s_arena.lock", base);
    int fd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    struct stat lst;
    if (fstat(fd, &lst) != 0 || lst.st_uid != getuid() ||
        !S_ISREG(lst.st_mode) || fchmod(fd, 0600) != 0) {
        close(fd);
        return -1;
    }
    for (int waited = 0; waited <= SHM_ARENA_CREATE_LOCK_TIMEOUT_MS;
         waited += 10) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        if (errno != EWOULDBLOCK) break;
        usleep(10000);
    }
    close(fd);
    return -1;
}
#endif

#if !defined(_WIN32)
/* One name contract for create and open (R6): optional single
 * leading '/', no other '/', no backslash (Windows named-object
 * separator), no control characters, and the normalized name
 * must fit SHM_ARENA_NAME_MAX without truncation. Before R6
 * open only rejected backslash, so a name create refused could
 * still be probed through open (POSIX shm_open mostly failed
 * it anyway; the contract, not the OS, is the gate). */
static bool arena_name_valid(const char* name) {
    if (!name || !name[0]) return false;
    const char* p = name[0] == '/' ? name + 1 : name;
    if (!p[0]) return false;  /* "/" alone names nothing */
    for (const char* q = p; *q; q++) {
        unsigned char c = (unsigned char)*q;
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7f)
            return false;
    }
    if (strlen(name) + (name[0] == '/' ? 0 : 1) >= SHM_ARENA_NAME_MAX)
        return false;
    return true;
}
#endif

static size_t align_up_sz(size_t v, size_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

ShmArena* shm_arena_create_epoch(const char* name, uint32_t arena_id,
                                 size_t data_capacity, uint64_t epoch) {
#if defined(_WIN32)
    (void)name;
    (void)arena_id;
    (void)data_capacity;
    (void)epoch;
    return NULL;
#else
    if (!arena_name_valid(name)) return NULL;
    if (data_capacity == 0) data_capacity = SHM_ARENA_DEFAULT_CAPACITY;
    if (data_capacity > SHM_ARENA_MAX_CAPACITY) return NULL;
    data_capacity = align_up_sz(data_capacity, 4096u);

    ShmArena* a = (ShmArena*)calloc(1, sizeof(ShmArena));
    if (!a) return NULL;
    a->fd = -1;
    a->is_writer = true;
    normalize_shm_name(name, a->shm_name, sizeof(a->shm_name));

    int lock_fd = arena_create_lock(a->shm_name);
    if (lock_fd < 0) {
        free(a);
        return NULL;
    }

    /* Checked unlink (R3 M3): a stale segment we cannot remove
     * must not be silently adopted; ENOENT is the only benign
     * failure. Permissions unified to 0600 (R3 M5), same as the
     * channel segment — the arena carries the same payloads.
     * The whole replace+init runs under the creation lock (R4
     * G4), so a concurrent creator waits, then replaces a fully
     * initialized segment instead of unlinking a half-built one. */
    if (shm_unlink(a->shm_name) != 0 && errno != ENOENT) {
        close(lock_fd);
        free(a);
        return NULL;
    }
    a->fd = shm_open(a->shm_name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (a->fd < 0) {
        close(lock_fd);
        free(a);
        return NULL;
    }
    struct stat seg_st;
    if (fstat(a->fd, &seg_st) == 0) {
        a->seg_dev = seg_st.st_dev;
        a->seg_ino = seg_st.st_ino;
    }
    if (fchmod(a->fd, 0600) != 0) {
        close(a->fd);
        shm_unlink(a->shm_name);
        close(lock_fd);
        free(a);
        return NULL;
    }

    a->map_size = sizeof(ShmArenaHeader) + data_capacity;
    if (ftruncate(a->fd, (off_t)a->map_size) != 0) {
        close(a->fd);
        shm_unlink(a->shm_name);
        close(lock_fd);
        free(a);
        return NULL;
    }

    a->map_base = mmap(NULL, a->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, a->fd, 0);
    if (a->map_base == MAP_FAILED) {
        a->map_base = NULL;
        close(a->fd);
        shm_unlink(a->shm_name);
        close(lock_fd);
        free(a);
        return NULL;
    }

    a->hdr = (ShmArenaHeader*)a->map_base;
    a->data = (uint8_t*)a->map_base + sizeof(ShmArenaHeader);
    memset(a->hdr, 0, sizeof(ShmArenaHeader));
    a->hdr->magic = SHM_ARENA_MAGIC;
    a->hdr->version = SHM_ARENA_VERSION;
    a->hdr->arena_id = arena_id;
    atomic_init(&a->hdr->epoch, epoch);
    a->hdr->data_capacity = (uint64_t)data_capacity;
    atomic_init(&a->hdr->head_seq, 0);
    /* Publish: fence + release-store ready last. */
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&a->hdr->ready, 1, memory_order_release);
    close(lock_fd);  /* releases creation flock */
    return a;
#endif
}

ShmArena* shm_arena_create(const char* name, uint32_t arena_id, size_t data_capacity) {
    return shm_arena_create_epoch(name, arena_id, data_capacity, 0);
}

ShmArena* shm_arena_create_auto(uint32_t arena_id, size_t data_capacity) {
#if defined(_WIN32)
    (void)arena_id;
    (void)data_capacity;
    return NULL;
#else
    uint32_t idx = atomic_fetch_add_explicit(&g_auto_arena_seq, 1u, memory_order_relaxed);
    char name[SHM_ARENA_NAME_MAX];
    snprintf(name, sizeof(name), "/flow_arena_%ld_%u", (long)getpid(), idx);
    return shm_arena_create(name, arena_id, data_capacity);
#endif
}

ShmArena* shm_arena_open_epoch(const char* name, uint64_t epoch) {
#if defined(_WIN32)
    (void)name;
    return NULL;
#else
    if (!arena_name_valid(name)) return NULL;
    ShmArena* a = (ShmArena*)calloc(1, sizeof(ShmArena));
    if (!a) return NULL;
    a->fd = -1;
    a->is_writer = false;
    normalize_shm_name(name, a->shm_name, sizeof(a->shm_name));

    a->fd = shm_open(a->shm_name, O_RDONLY, 0);
    if (a->fd < 0) {
        free(a);
        return NULL;
    }

    struct stat st;
    if (fstat(a->fd, &st) == 0) {
        a->seg_dev = st.st_dev;
        a->seg_ino = st.st_ino;
    }
    if (fstat(a->fd, &st) != 0 || (size_t)st.st_size <= sizeof(ShmArenaHeader)) {
        close(a->fd);
        free(a);
        return NULL;
    }

    a->map_size = (size_t)st.st_size;
    a->map_base = mmap(NULL, a->map_size, PROT_READ, MAP_SHARED, a->fd, 0);
    if (a->map_base == MAP_FAILED) {
        a->map_base = NULL;
        close(a->fd);
        free(a);
        return NULL;
    }

    a->hdr = (ShmArenaHeader*)a->map_base;
    /* Acquire-load ready first: creator release-stored it after
     * writing every identity field, so the plain fields below
     * are not torn. Not-ready (creator mid-init) is rejected;
     * callers retry via channel reconnect/open loops. */
    if (atomic_load_explicit(&a->hdr->ready, memory_order_acquire) != 1 ||
        a->hdr->magic != SHM_ARENA_MAGIC ||
        a->hdr->version != SHM_ARENA_VERSION ||
        (epoch != 0 &&
         atomic_load_explicit(&a->hdr->epoch, memory_order_acquire) != epoch) ||
        sizeof(ShmArenaHeader) + a->hdr->data_capacity > a->map_size) {
        munmap(a->map_base, a->map_size);
        close(a->fd);
        free(a);
        return NULL;
    }

    a->data = (uint8_t*)a->map_base + sizeof(ShmArenaHeader);
    return a;
#endif
}

ShmArena* shm_arena_open(const char* name) {
    return shm_arena_open_epoch(name, 0);
}

uint64_t shm_arena_epoch(const ShmArena* arena) {
    return (arena && arena->hdr)
        ? atomic_load_explicit(&arena->hdr->epoch, memory_order_acquire)
        : 0;
}

void shm_arena_destroy(ShmArena* arena, bool unlink_shm) {
#if defined(_WIN32)
    (void)unlink_shm;
    free(arena);
#else
    if (!arena) return;
    if (arena->map_base) {
        munmap(arena->map_base, arena->map_size);
    }
    if (arena->fd >= 0) {
        close(arena->fd);
    }
    if (unlink_shm && arena->shm_name[0] && arena->seg_ino != 0) {
        /* Only unlink if the name still points at our inode: a
         * replaced arena's destroy must not unlink its successor. */
        char path[SHM_ARENA_NAME_MAX + 16];
        snprintf(path, sizeof(path), "/dev/shm/%s",
                 arena->shm_name[0] == '/' ? arena->shm_name + 1
                                           : arena->shm_name);
        struct stat st;
        if (stat(path, &st) == 0 && st.st_dev == arena->seg_dev &&
            st.st_ino == arena->seg_ino)
            shm_unlink(arena->shm_name);
    }
    free(arena);
#endif
}

const char* shm_arena_name(const ShmArena* arena) {
    return arena ? arena->shm_name : "";
}

size_t shm_arena_capacity(const ShmArena* arena) {
    return (arena && arena->hdr) ? (size_t)arena->hdr->data_capacity : 0;
}

uint32_t shm_arena_id(const ShmArena* arena) {
    return (arena && arena->hdr) ? arena->hdr->arena_id : 0;
}

int shm_arena_alloc(ShmArena* arena, uint32_t size, uint32_t align,
                    ShmPayloadRef* out_ref, void** out_ptr) {
    if (!arena || !arena->is_writer || !arena->hdr || !out_ref || !out_ptr || size == 0) {
        return -1;
    }
    if (align < 8u) align = 8u;
    /* Require power of two alignment */
    if ((align & (align - 1u)) != 0u) return -1;

    uint64_t cap = arena->hdr->data_capacity;
    uint64_t aligned_sz = align_up_sz((size_t)size, (size_t)align);
    if (aligned_sz > cap) return -1;

    uint64_t cur = atomic_load_explicit(&arena->hdr->head_seq, memory_order_relaxed);
    for (;;) {
        uint64_t lap = cur / cap;
        uint64_t pos_in_lap = cur % cap;
        uint64_t aligned_pos = (pos_in_lap + (uint64_t)align - 1u) & ~((uint64_t)align - 1u);

        uint64_t start_off;
        uint64_t next_seq;
        uint32_t gen;
        if (aligned_pos + aligned_sz <= cap) {
            start_off = aligned_pos;
            next_seq = lap * cap + aligned_pos + aligned_sz;
            gen = (uint32_t)lap;
        } else {
            /* Wrap cleanly to start of next lap so payload is contiguous */
            start_off = 0u;
            next_seq = (lap + 1u) * cap + aligned_sz;
            gen = (uint32_t)(lap + 1u);
        }

        if (atomic_compare_exchange_weak_explicit(
                &arena->hdr->head_seq, &cur, next_seq,
                memory_order_acq_rel, memory_order_relaxed)) {
            out_ref->arena_id = arena->hdr->arena_id;
            out_ref->generation = gen;
            out_ref->offset = start_off;
            out_ref->size = size;
            out_ref->flags = 0u;
            out_ref->seq_end = next_seq;
            *out_ptr = arena->data + start_off;
            return 0;
        }
    }
}

bool shm_arena_is_valid(const ShmArena* arena, const ShmPayloadRef* ref) {
    if (!arena || !arena->hdr || !ref) return false;
    if (ref->arena_id != arena->hdr->arena_id) return false;
    uint64_t cap = arena->hdr->data_capacity;
    if (ref->size == 0 || ref->offset + (uint64_t)ref->size > cap) return false;

    uint64_t head = atomic_load_explicit(&arena->hdr->head_seq, memory_order_acquire);
    /* Allocation starts at (seq_end - size) or earlier; if head moved > cap past start, overwritten */
    uint64_t alloc_start_seq = (uint64_t)ref->generation * cap + ref->offset;
    if (head < ref->seq_end) return false;
    if (head - alloc_start_seq > cap) return false;
    return true;
}

const void* shm_arena_resolve(const ShmArena* arena, const ShmPayloadRef* ref) {
    if (!shm_arena_is_valid(arena, ref)) return NULL;
    return (const void*)(arena->data + ref->offset);
}
