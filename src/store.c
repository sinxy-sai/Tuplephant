#include "mini.h"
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
static void io(DB *db, bool write, off_t at, void *buf, size_t n) {
    int fd = db->store.fd;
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

void open_store(DB *db, const char *path) {
    uint16_t probe = 1;
    if (*(unsigned char *)&probe != 1)
        fail(db, "little endian required");
    db->store.fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (db->store.fd < 0)
        fail(db, "cannot open %s: %s", path, strerror(errno));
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
    refresh(db);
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
    size_t slot = id % CACHE_SIZE;
    if (s->cache[slot].offset != m.offset) {
        s->cache[slot].offset = 0;
        io(db, false, m.offset, &s->cache[slot].data, PAGE_BYTES);
        s->cache[slot].offset = m.offset;
    }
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
        io(db, false, 0, &prefix, n);
        if (memcmp(&prefix, &magic, n))
            fail(db, "unrecognized database file");
    }
    while (end - s->revision >= (off_t)sizeof(Header)) {
        off_t pos = s->revision;
        Header header;
        io(db, false, pos, &header, sizeof header);
        if (header.magic != FRAME_MAGIC || !header.count || header.count != ~header.inverse)
            fail(db, "invalid miniDB transaction header");
        pos += sizeof header;
        off_t length = (off_t)header.count * sizeof(Record) + sizeof(uint32_t);
        if (length > end - pos)
            break;
        uint32_t sum = crc(~0u, &header, sizeof header);
        // Validate before mutating the map. This also bounds recovery memory.
        for (uint32_t i = 0; i < header.count; i++) {
            Record r;
            io(db, false, pos + i * sizeof r, &r, sizeof r);
            sum = crc(sum, &r, sizeof r);
        }
        uint32_t expected;
        io(db, false, pos + length - sizeof expected, &expected, sizeof expected);
        if (expected != ~sum)
            fail(db, "transaction checksum mismatch");
        for (uint32_t i = 0; i < header.count; i++) {
            uint32_t id;
            io(db, false, pos, &id, sizeof id);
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
            io(db, false, s->revision, &next, sizeof next);
            if (next.magic != FRAME_MAGIC || !next.count || next.count != ~next.inverse ||
                (uint64_t)(end - s->revision) >=
                    sizeof next + (uint64_t)next.count * sizeof(Record) + 4)
                fail(db, "serialization conflict, retry transaction");
        }
        if (ftruncate(s->fd, s->revision) < 0)
            fail(db, "cannot trim incomplete transaction");
    }
    off_t pos = s->revision;
    Header header = {FRAME_MAGIC, n, ~n};
    io(db, true, pos, &header, sizeof header);
    pos += sizeof header;
    uint32_t sum = crc(~0u, &header, sizeof header);
    for (uint32_t i = 0; i < s->count; i++) {
        if (!s->map[i].dirty)
            continue;
        Record record = {i, *s->map[i].dirty};
        io(db, true, pos, &record, sizeof record);
        sum = crc(sum, &record, sizeof record);
        pos += sizeof record;
    }
    uint32_t footer = ~sum;
    io(db, true, pos, &footer, sizeof footer);
    if (fdatasync(s->fd) < 0)
        fail(db, "sync failed, commit outcome unknown");
    pos = s->revision + sizeof header;
    for (uint32_t i = 0; i < s->count; i++) {
        if (!s->map[i].dirty)
            continue;
        s->map[i].offset = pos + sizeof(uint32_t);
        pos += sizeof(Record);
    }
    s->committed = s->count;
    s->revision = pos + sizeof footer;
    discard(db);
}
