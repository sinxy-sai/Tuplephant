#include "tuplephant.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

struct Arena {
    Arena *prev;
    size_t left;
    max_align_t data[];
};

_Noreturn void fail(DB *db, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(db->error, sizeof db->error, fmt, ap);
    va_end(ap);
    longjmp(db->recover, 1);
}

void *reserve(DB *db, size_t bytes) {
    const size_t align = _Alignof(max_align_t);
    if (bytes > SIZE_MAX - sizeof(Arena) - align)
        fail(db, "allocation too large");
    bytes = (bytes + align - 1) / align * align;
    Arena *block = db->arena;
    if (!block || block->left < bytes) {
        size_t size = bytes > 16384 ? bytes : 16384;
        if (size > 128u * 1024 * 1024 - db->temporary)
            fail(db, "statement memory limit exceeded");
        db->temporary += size;
        block = calloc(1, sizeof *block + size);
        if (!block)
            fail(db, "out of memory");
        block->prev = db->arena;
        block->left = size;
        db->arena = block;
    }
    block->left -= bytes;
    return (char *)block->data + block->left;
}

void release_all(DB *db) {
    db->temporary = 0;
    while (db->arena) {
        Arena *block = db->arena;
        db->arena = block->prev;
        free(block);
    }
}

// A transaction is a header, N (logical page number, full page image) pairs,
// and a CRC32 footer. The file itself is the redo log. A new snapshot becomes
// visible only at a complete frame boundary. Version 1 uses little endian.
typedef struct {
    uint32_t magic, count, inverse;
} Header;
typedef struct {
    uint32_t id;
    Page page;
} Record;
#define FRAME_MAGIC 0x3142444dU
_Static_assert(sizeof(Record) == 4100 && sizeof(Header) == 12, "unexpected frame layout");
static uint32_t crc(uint32_t c, const void *bytes, size_t n) {
    const unsigned char *p = bytes;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++)
            c = (c >> 1) ^ ((c & 1) ? 0xedb88320u : 0);
    }
    return c;
}
static void io(DB *db, int fd, bool write, off_t at, void *buf, size_t n) {
    while (n) {
        ssize_t r = write ? pwrite(fd, buf, n, at) : pread(fd, buf, n, at);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            fail(db, "database %s failed", write ? "write" : "read");
        buf = (char *)buf + r;
        at += r;
        n -= r;
    }
}

static void lock(DB *db, int mode) {
    while (flock(db->store.fd, mode) < 0)
        if (errno != EINTR)
            fail(db, "database lock failed");
    db->locked = mode != LOCK_UN;
}

static void sync_directory(DB *db, const char *path) {
    // Sync the directory entry as well as the first commit's file contents.
    char *dir = reserve(db, strlen(path) + 2);
    strcpy(dir, path);
    char *slash = strrchr(dir, '/');
    if (slash)
        slash[1] = 0;
    else
        strcpy(dir, ".");
    int parent = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0)
        fail(db, "cannot open database directory");
    int rc = fsync(parent);
    close(parent);
    if (rc < 0)
        fail(db, "cannot sync database directory");
}

static void load_store(DB *db, const char *path, bool readonly) {
    uint16_t probe = 1;
    if (*(unsigned char *)&probe != 1)
        fail(db, "little endian required");
    db->store.fd = open(path, (readonly ? O_RDONLY : O_RDWR | O_CREAT) | O_CLOEXEC, 0600);
    if (db->store.fd < 0)
        fail(db, "cannot open %s: %s", path, strerror(errno));
    if (!readonly)
        sync_directory(db, path);
    refresh(db);
}

void open_store(DB *db, const char *path) {
    load_store(db, path, false);
}

static uint32_t allocate(DB *db) {
    Store *s = &db->store;
    if (s->count == s->capacity) {
        if (s->capacity >= UINT32_MAX / 2)
            fail(db, "database too large");
        uint32_t cap = s->capacity ? 2 * s->capacity : 16;
        Mapping *map = realloc(s->map, sizeof(Mapping) * cap);
        if (!map)
            fail(db, "out of memory");
        s->map = map;
        s->capacity = cap;
    }
    s->map[s->count] = (Mapping){0};
    return s->count++;
}

void discard(DB *db) {
    Store *s = &db->store;
    for (uint32_t i = 0; i < s->count; i++) {
        free(s->map[i].dirty);
        s->map[i].dirty = NULL;
    }
    s->count = s->committed;
    if (db->locked)
        flock(s->fd, LOCK_UN);
    db->locked = false;
}
void close_store(DB *db) {
    discard(db);
    release_all(db);
    free(db->store.map);
    if (db->store.fd >= 0)
        close(db->store.fd);
}

const Page *read_page(DB *db, uint32_t id) {
    Store *s = &db->store;
    if (id >= s->count)
        fail(db, "bad page number");
    Mapping m = s->map[id];
    if (m.dirty)
        return m.dirty;
    if (!m.offset)
        fail(db, "missing page");
    // Clean versions are immutable. The log offset uniquely identifies each
    // image. Dirty copies live in the private write set and stay pinned.
    for (unsigned i = 0; i < CACHE_SIZE; i++) {
        if (s->cache[i].offset == m.offset) {
            s->cache[i].recent = true;
            return &s->cache[i].data;
        }
    }
    unsigned slot;
    do {
        slot = s->hand++ % CACHE_SIZE;
        if (!s->cache[slot].recent)
            break;
        s->cache[slot].recent = false;
    } while (true);
    s->cache[slot].offset = 0;
    io(db, s->fd, false, m.offset, &s->cache[slot].data, PAGE_BYTES);
    s->cache[slot].offset = m.offset;
    s->cache[slot].recent = true;
    return &s->cache[slot].data;
}
Page *edit_page(DB *db, uint32_t id) {
    Store *s = &db->store;
    if (id >= s->count)
        fail(db, "bad page number");
    Mapping *m = &s->map[id];
    if (!m->dirty) {
        const Page *old = m->offset ? read_page(db, id) : NULL;
        m->dirty = calloc(1, sizeof(Page));
        if (!m->dirty)
            fail(db, "out of memory");
        if (old)
            *m->dirty = *old;
    }
    return m->dirty;
}
uint32_t new_page(DB *db) {
    uint32_t id;
    if (db->store.count && (id = read_page(db, 0)->catalog.free_head)) {
        uint32_t next = read_page(db, id)->heap.next;
        edit_page(db, 0)->catalog.free_head = next;
    } else
        id = allocate(db);
    memset(edit_page(db, id), 0, PAGE_BYTES);
    return id;
}
void recycle_page(DB *db, uint32_t id) {
    Catalog *catalog = &edit_page(db, 0)->catalog;
    Page *page = edit_page(db, id);
    memset(page, 0, PAGE_BYTES);
    page->heap.next = catalog->free_head;
    catalog->free_head = id;
}

static off_t file_size(DB *db) {
    struct stat st;
    if (fstat(db->store.fd, &st) < 0 || st.st_size < db->store.revision)
        fail(db, "database was truncated");
    return st.st_size;
}

// Rebuild the logical-to-physical page map from the committed prefix only.
// Reject damaged complete frames. A torn final append is safe to ignore.
void refresh(DB *db) {
    Store *s = &db->store;
    lock(db, LOCK_SH);
    off_t end = file_size(db);
    // Never treat a small unrelated file as a torn first commit.
    if (!s->revision && end && end < (off_t)sizeof(Header)) {
        uint32_t prefix = 0, magic = FRAME_MAGIC;
        size_t n = end < 4 ? end : 4;
        io(db, db->store.fd, false, 0, &prefix, n);
        if (memcmp(&prefix, &magic, n))
            fail(db, "unrecognized database file");
    }
    while (end - s->revision >= (off_t)sizeof(Header)) {
        off_t pos = s->revision;
        Header header;
        io(db, db->store.fd, false, pos, &header, sizeof header);
        if (header.magic != FRAME_MAGIC || !header.count || header.count != ~header.inverse)
            fail(db, "invalid Tuplephant transaction header");
        pos += sizeof header;
        off_t length = (off_t)header.count * sizeof(Record) + sizeof(uint32_t);
        if (length > end - pos)
            break;
        uint32_t sum = crc(~0u, &header, sizeof header);
        // Validate before mutating the map. This also bounds recovery memory.
        for (uint32_t i = 0; i < header.count; i++) {
            Record r;
            io(db, db->store.fd, false, pos + i * sizeof r, &r, sizeof r);
            sum = crc(sum, &r, sizeof r);
        }
        uint32_t expected;
        io(db, db->store.fd, false, pos + length - sizeof expected, &expected, sizeof expected);
        if (expected != ~sum)
            fail(db, "transaction checksum mismatch");
        for (uint32_t i = 0; i < header.count; i++) {
            uint32_t id;
            io(db, db->store.fd, false, pos, &id, sizeof id);
            if (id > s->count)
                fail(db, "noncontiguous page allocation");
            if (id == s->count)
                allocate(db);
            s->map[id].offset = pos + sizeof id;
            pos += sizeof(Record);
        }
        s->revision = pos + sizeof expected;
        s->committed = s->count;
    }
    lock(db, LOCK_UN);
}

static void write_frame(DB *db, int fd, off_t pos, uint32_t n, bool all) {
    Store *s = &db->store;
    Header header = {FRAME_MAGIC, n, ~n};
    io(db, fd, true, pos, &header, sizeof header);
    pos += sizeof header;
    uint32_t sum = crc(~0u, &header, sizeof header);
    for (uint32_t i = 0; i < s->count; i++) {
        if (!all && !s->map[i].dirty)
            continue;
        Record record = {i, *read_page(db, i)};
        io(db, fd, true, pos, &record, sizeof record);
        sum = crc(sum, &record, sizeof record);
        pos += sizeof record;
    }
    uint32_t footer = ~sum;
    io(db, fd, true, pos, &footer, sizeof footer);
    if (fdatasync(fd) < 0)
        fail(db, "sync failed, commit outcome unknown");
}

void commit(DB *db) {
    Store *s = &db->store;
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->count; i++)
        if (s->map[i].dirty)
            n++;
    if (!n)
        return;
    lock(db, LOCK_EX);
    // An intervening complete transaction wins. Never replace its bytes.
    off_t end = file_size(db);
    if (end != s->revision) {
        Header next;
        if (end - s->revision >= (off_t)sizeof next) {
            io(db, db->store.fd, false, s->revision, &next, sizeof next);
            if (next.magic != FRAME_MAGIC || !next.count || next.count != ~next.inverse ||
                (uint64_t)(end - s->revision) >=
                    sizeof next + (uint64_t)next.count * sizeof(Record) + 4)
                fail(db, "serialization conflict, retry transaction");
        }
        if (ftruncate(s->fd, s->revision) < 0)
            fail(db, "cannot trim incomplete transaction");
    }
    write_frame(db, s->fd, s->revision, n, false);
    off_t pos = s->revision + sizeof(Header);
    for (uint32_t i = 0; i < s->count; i++) {
        if (!s->map[i].dirty)
            continue;
        s->map[i].offset = pos + sizeof(uint32_t);
        pos += sizeof(Record);
    }
    s->committed = s->count;
    s->revision = pos + sizeof(uint32_t);
    discard(db);
}

// The source is append-only. Its committed offsets remain valid after
// refresh releases the shared lock, even if another writer commits.
static int copy_snapshot(DB *db, const char *source, const char *target, char *temp) {
    volatile int fd = -1;
    if (setjmp(db->recover)) {
        if (fd >= 0) {
            close(fd);
            unlink(temp);
        }
        fprintf(stderr, "ERROR: %s\n", db->error);
        return 1;
    }
    load_store(db, source, true);
    if (!db->store.count && file_size(db))
        fail(db, "no complete snapshot");
    fd = mkstemp(temp);
    if (fd < 0)
        fail(db, "cannot create backup: %s", strerror(errno));
    if (db->store.count)
        write_frame(db, fd, 0, db->store.count, true);
    else if (fdatasync(fd) < 0)
        fail(db, "cannot sync empty backup");
    // Publish a complete file atomically. link never replaces an existing name.
    if (link(temp, target) < 0)
        fail(db, "cannot publish backup: %s", strerror(errno));
    if (unlink(temp) < 0)
        fail(db, "cannot remove backup staging file");
    close(fd);
    fd = -1;
    sync_directory(db, target);
    return 0;
}

int backup(const char *source, const char *target) {
    DB *db = calloc(1, sizeof *db);
    char *temp = malloc(strlen(target) + sizeof ".XXXXXX");
    if (!db || !temp) {
        free(temp);
        free(db);
        return 1;
    }
    db->store.fd = -1;
    sprintf(temp, "%s.XXXXXX", target);
    int rc = copy_snapshot(db, source, target, temp);
    close_store(db);
    free(db);
    free(temp);
    return rc;
}
