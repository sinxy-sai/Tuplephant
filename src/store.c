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

Mark mark_memory(DB *db) {
    return (Mark){db->arena, db->arena ? db->arena->left : 0, db->temporary};
}
void rewind_memory(DB *db, Mark mark) {
    db->temporary = mark.bytes;
    while (db->arena != mark.block) {
        Arena *block = db->arena;
        db->arena = block->prev;
        free(block);
    }
    if (mark.block) {
        memset((char *)mark.block->data + mark.block->left, 0, mark.left - mark.block->left);
        mark.block->left = mark.left;
    }
}
void release_all(DB *db) {
    if (db->spool)
        fclose(db->spool);
    db->spool = NULL;
    rewind_memory(db, (Mark){0});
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
// Old readers reject new commits before attempting to mutate a tree
// or a schema whose representation they do not understand.
#define LEGACY_FRAME 0x3142444dU
#define V2_FRAME 0x3242444dU
#define FRAME_MAGIC 0x3342444dU
static bool valid_header(Header h) {
    return (h.magic == FRAME_MAGIC || h.magic == LEGACY_FRAME || h.magic == V2_FRAME) && h.count &&
           h.count == ~h.inverse;
}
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

static void load_store(DB *db, const char *path, bool readonly, bool create) {
    uint16_t probe = 1;
    if (*(unsigned char *)&probe != 1)
        fail(db, "little endian required");
    db->store.fd =
        open(path, (readonly ? O_RDONLY : O_RDWR | (create ? O_CREAT : 0)) | O_CLOEXEC, 0600);
    if (db->store.fd < 0)
        fail(db, "cannot open %s: %s", path, strerror(errno));
    if (!readonly)
        sync_directory(db, path);
    refresh(db);
}

void open_existing(DB *db, const char *path, bool writable) {
    load_store(db, path, !writable, false);
}
void open_store(DB *db, const char *path) {
    load_store(db, path, false, true);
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

static void reset_pages(DB *db) {
    Store *s = &db->store;
    for (uint32_t i = 0; i < s->count; i++) {
        s->map[i].heap_table = 0;
        s->map[i].fresh = false;
        free(s->map[i].dirty);
        s->map[i].dirty = NULL;
    }
    s->count = s->committed;
}
void discard(DB *db) {
    Store *s = &db->store;
    reset_pages(db);
    if (db->locked)
        flock(s->fd, LOCK_UN);
    db->locked = false;
}
void close_store(DB *db) {
    unlock_to(db, 0);
    free(db->events);
    clear_marks(db);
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
    return read_image(db, m.offset);
}

const Page *read_image(DB *db, off_t offset) {
    Store *s = &db->store;
    if (!offset)
        fail(db, "missing page");
    // Clean versions are immutable. The log offset uniquely identifies each
    // image. Dirty copies live in the private write set and stay pinned.
    for (unsigned i = 0; i < CACHE_SIZE; i++) {
        if (s->cache[i].offset == offset) {
            s->hits++;
            s->cache[i].recent = true;
            return &s->cache[i].data;
        }
    }
    s->misses++;
    unsigned slot;
    do {
        slot = s->hand++ % CACHE_SIZE;
        if (!s->cache[slot].recent)
            break;
        s->cache[slot].recent = false;
    } while (true);
    s->cache[slot].offset = 0;
    io(db, s->fd, false, offset, &s->cache[slot].data, PAGE_BYTES);
    s->cache[slot].offset = offset;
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
    db->store.map[id].fresh = true;
    db->store.map[id].heap_table = 0;
    return id;
}
void recycle_page(DB *db, uint32_t id) {
    Catalog *catalog = &edit_page(db, 0)->catalog;
    Page *page = edit_page(db, id);
    db->store.map[id].heap_table = 0;
    memset(page, 0, PAGE_BYTES);
    page->heap.next = catalog->free_head;
    catalog->free_head = id;
}

static off_t file_size(DB *db) {
    struct stat st;
    if (fstat(db->store.fd, &st) < 0 || st.st_size < db->store.revision)
        fail(db, "database was truncated");
    if (!st.st_nlink)
        fail(db, "database replaced by checkpoint, reconnect");
    return st.st_size;
}

// Rebuild the logical-to-physical page map from the committed prefix only.
// Reject damaged complete frames. A torn final append is safe to ignore.
// With latest supplied, collect only offsets of changed committed pages.
// This probes the tail without mutating the transaction's original snapshot.
static void replay(DB *db, off_t *latest) {
    Store *s = &db->store;
    off_t end = file_size(db), revision = s->revision;
    uint32_t count = s->committed;
    // Never treat a small unrelated file as a torn first commit.
    if (!s->revision && end && end < (off_t)sizeof(Header)) {
        uint32_t prefix = 0, magic = FRAME_MAGIC, legacy = LEGACY_FRAME, v2 = V2_FRAME;
        size_t n = end < 4 ? end : 4;
        io(db, db->store.fd, false, 0, &prefix, n);
        if (memcmp(&prefix, &magic, n) && memcmp(&prefix, &legacy, n) && memcmp(&prefix, &v2, n))
            fail(db, "unrecognized database file");
    }
    while (end - revision >= (off_t)sizeof(Header)) {
        off_t pos = revision;
        Header header;
        io(db, db->store.fd, false, pos, &header, sizeof header);
        if (!valid_header(header))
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
            if (id > count)
                fail(db, "noncontiguous page allocation");
            if (id == count) {
                if (!latest)
                    allocate(db);
                count++;
            }
            if (!latest)
                s->map[id].offset = pos + sizeof id;
            else if (id < s->committed)
                latest[id] = pos + sizeof id;
            pos += sizeof(Record);
        }
        revision = pos + sizeof expected;
        if (!latest) {
            s->revision = revision;
            s->committed = s->count;
        }
    }
}
void refresh(DB *db) {
    lock(db, LOCK_SH);
    replay(db, NULL);
    lock(db, LOCK_UN);
}

void base_image(DB *db, uint32_t id, Page *page) {
    Mapping m = db->store.map[id];
    if (!m.offset)
        fail(db, "missing original page");
    io(db, db->store.fd, false, m.offset, page, PAGE_BYTES);
}
// Caller holds a file lock. Keep it across validation and publication.
static void advance_snapshot(DB *db) {
    Mark mark = mark_memory(db);
    Delta *changes = capture_writes(db);
    reset_pages(db);
    replay(db, NULL);
    restore_writes(db, changes);
    rewind_memory(db, mark);
}
void refresh_statement(DB *db) {
    lock(db, LOCK_SH);
    if (file_size(db) != db->store.revision) {
        if (db->ddl)
            fail(db, "serialization conflict, schema changed");
        advance_snapshot(db);
    }
    lock(db, LOCK_UN);
}
// Resolve the race between reading a snapshot and obtaining row locks.
// All targets are locked before the first mutation or result is emitted.
const off_t *recheck_locks(DB *db, bool locking_read) {
    Store *s = &db->store;
    lock(db, LOCK_SH);
    off_t len = file_size(db) - s->revision;
    bool changed = false;
    if (len >= (off_t)sizeof(Header)) {
        Header h;
        io(db, s->fd, false, s->revision, &h, sizeof h);
        if (!valid_header(h))
            fail(db, "invalid transaction header");
        changed = (uint64_t)len >= sizeof h + (uint64_t)h.count * sizeof(Record) + 4;
    }
    if (changed && db->transaction && db->isolation != SERIALIZABLE) {
        if (db->ddl || !s->committed)
            fail(db, "serialization conflict, schema changed");
        off_t *latest = reserve(db, s->committed * sizeof *latest);
        replay(db, latest);
        lock(db, LOCK_UN);
        if (latest[0]) {
            uint32_t epoch = read_page(db, 0)->catalog.ddl_epoch;
            if (read_image(db, latest[0])->catalog.ddl_epoch != epoch) {
                db->retry = db->isolation == READ_COMMITTED;
                fail(db, "serialization conflict, schema changed");
            }
        }
        return latest;
    }
    lock(db, LOCK_UN);
    if (!changed)
        return NULL;
    if (!db->transaction) {
        db->retry = true;
        fail(db, "serialization conflict, snapshot advanced");
    }
    if (locking_read)
        fail(db, "serialization conflict, stale locking read");
    return NULL;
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
        if (all && s->map[i].heap_table)
            prune_versions(db, &record.page);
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
    bool dirty = false;
    for (unsigned i = 0; i < s->count; i++)
        dirty |= s->map[i].dirty != NULL;
    if (!dirty)
        return;
    lock(db, LOCK_EX);
    off_t end = file_size(db);
    if (end != s->revision && db->isolation != SERIALIZABLE && !db->ddl)
        advance_snapshot(db);
    if (end != s->revision) {
        Header next;
        if (end - s->revision >= (off_t)sizeof next) {
            io(db, db->store.fd, false, s->revision, &next, sizeof next);
            if (!valid_header(next) || (uint64_t)(end - s->revision) >=
                                           sizeof next + (uint64_t)next.count * sizeof(Record) + 4)
                fail(db, "serialization conflict, retry transaction");
        }
        if (ftruncate(s->fd, s->revision) < 0)
            fail(db, "cannot trim incomplete transaction");
    }
    publish_versions(db);
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->count; i++)
        n += s->map[i].dirty != NULL;
    if (!n) {
        discard(db);
        return;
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
// Keep logical IDs stable. Only free pages beyond the last live ID
// can be omitted. Rebuild links for the remaining reusable pages.
static void trim_free_pages(DB *db) {
    Store *s = &db->store;
    if (!s->count)
        return;
    bool *unused = reserve(db, s->count * sizeof *unused);
    uint32_t id = read_page(db, 0)->catalog.free_head;
    if (!id)
        return;
    while (id) {
        if (id >= s->count || unused[id])
            fail(db, "invalid free list");
        unused[id] = true;
        id = read_page(db, id)->heap.next;
    }
    while (s->count > 1 && unused[s->count - 1])
        s->count--;
    for (uint32_t i = 1; i < s->count; i++)
        if (unused[i]) {
            edit_page(db, i)->heap.next = id;
            id = i;
        }
    edit_page(db, 0)->catalog.free_head = id;
}

static int copy_snapshot(DB *db, const char *source, const char *target, char *temp, bool compact) {
    volatile int fd = -1;
    if (setjmp(db->recover)) {
        if (fd >= 0) {
            close(fd);
            unlink(temp);
        }
        fprintf(stderr, "ERROR: %s\n", db->error);
        return 1;
    }
    load_store(db, source, true, false);
    struct stat original;
    if (compact) {
        // Serialize the final replay and atomic replacement with appends.
        lock(db, LOCK_EX);
        checkpoint_guard(db);
        replay(db, NULL);
        struct stat named;
        if (fstat(db->store.fd, &original) || lstat(source, &named) || !S_ISREG(named.st_mode) ||
            named.st_ino != original.st_ino || named.st_dev != original.st_dev ||
            original.st_nlink != 1 || original.st_uid != geteuid())
            fail(db, "checkpoint requires an owned regular file with one link");
        trim_free_pages(db);
    }
    if (!db->store.count && file_size(db))
        fail(db, "no complete snapshot");
    fd = mkstemp(temp);
    if (fd < 0)
        fail(db, "cannot create backup: %s", strerror(errno));
    if (compact &&
        (fchown(fd, original.st_uid, original.st_gid) || fchmod(fd, original.st_mode & 0777)))
        fail(db, "cannot preserve database permissions");
    if (db->store.count) {
        // A compact image has no history. Active snapshots still read
        // immutable versions through their original open file descriptors.
        Catalog c = read_page(db, 0)->catalog;
        if (c.count > MAX_TABLES)
            fail(db, "invalid catalog");
        for (unsigned i = 0; i < c.count; i++) {
            Table t = table_at(db, c.tables[i]);
            for (uint32_t id = t.schema.first; id; id = read_page(db, id)->heap.next) {
                if (id >= db->store.count || db->store.map[id].heap_table)
                    fail(db, "invalid heap chain");
                db->store.map[id].heap_table = t.id;
            }
        }
        write_frame(db, fd, 0, db->store.count, true);
    } else if (fdatasync(fd) < 0)
        fail(db, "cannot sync empty backup");
    if (compact) {
        if (fsync(fd) || rename(temp, target))
            fail(db, "cannot publish checkpoint: %s", strerror(errno));
    } else {
        if (link(temp, target) < 0)
            fail(db, "cannot publish backup: %s", strerror(errno));
        if (unlink(temp) < 0)
            fail(db, "cannot remove backup staging file");
    }
    close(fd);
    fd = -1;
    sync_directory(db, target);
    return 0;
}

static int snapshot(const char *source, const char *target, bool compact) {
    DB *db = calloc(1, sizeof *db);
    char *temp = malloc(strlen(target) + sizeof ".XXXXXX");
    if (!db || !temp) {
        free(temp);
        free(db);
        return 1;
    }
    db->store.fd = -1;
    sprintf(temp, "%s.XXXXXX", target);
    int rc = copy_snapshot(db, source, target, temp, compact);
    close_store(db);
    free(db);
    free(temp);
    return rc;
}

int backup(const char *source, const char *target) {
    return snapshot(source, target, false);
}
int checkpoint(const char *path) {
    return snapshot(path, path, true);
}
