#include "tuplephant.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { META = 1, FREE, INDEX, HEAP };
static void claim(DB *db, unsigned char *owner, uint32_t id, unsigned kind) {
    if (!id || id >= db->store.count || owner[id])
        fail(db, "invalid or multiply referenced page %u", id);
    owner[id] = kind;
}
static size_t heap_rows(DB *db, Table *t, unsigned char *owner, unsigned kind) {
    uint32_t last = 0;
    size_t rows = 0;
    for (uint32_t id = t->schema.first; id;) {
        claim(db, owner, id, kind);
        last = id;
        const Page *p = read_page(db, id);
        HeapHeader h = p->heap;
        if (h.end > PAGE_BYTES || h.end < sizeof h + h.count * sizeof(Slot))
            fail(db, "bad heap header");
        bool occupied[PAGE_BYTES] = {0};
        size_t bytes = 0;
        for (unsigned i = 0; i < h.count; i++) {
            Slot slot;
            memcpy(&slot, p->bytes + sizeof h + i * sizeof slot, sizeof slot);
            if (!slot.size)
                continue;
            if (slot.offset < h.end || slot.offset + slot.size > PAGE_BYTES)
                fail(db, "bad tuple bounds");
            for (unsigned j = slot.offset; j < slot.offset + slot.size; j++) {
                if (occupied[j])
                    fail(db, "overlapping tuples");
                occupied[j] = true;
            }
            bytes += slot.size;
            rows++;
        }
        if (h.end + bytes != PAGE_BYTES)
            fail(db, "unexpected gap in heap");
        id = h.next;
    }
    if (last != t->schema.last)
        fail(db, "incorrect heap tail");
    Scan scan = {.table = t};
    Tid tid;
    Value v[MAX_COLS];
    Mark m = mark_memory(db);
    while (scan_next(db, &scan, v, &tid)) {
        check_chain(db, tid);
        for (unsigned i = 0; i < t->schema.count; i++) {
            Column c = t->schema.cols[i];
            if ((!v[i].type && c.required) ||
                (v[i].type == TEXT && c.width && strlen(v[i].text) > c.width) ||
                (v[i].type == REAL && !isfinite(v[i].real)) ||
                (v[i].type == BOOLEAN && v[i].number != 0 && v[i].number != 1))
                fail(db, "invalid value in %s.%s", t->schema.name, c.name);
        }
        rewind_memory(db, m);
    }
    return rows;
}
static Branch subtree(DB *db, unsigned char *owner, uint32_t id, unsigned level) {
    claim(db, owner, id, INDEX);
    IndexNode p = read_page(db, id)->node;
    if (p.magic != TREE_MAGIC || p.used > FANOUT || p.level != level || level > 12 ||
        (level && !p.used))
        fail(db, "invalid index structure");
    Branch sum = {.child = id};
    for (unsigned i = 0; i < p.used; i++) {
        Branch b = p.items[i];
        if (level) {
            Branch child = subtree(db, owner, b.child, level - 1);
            if (!child.rows || child.rows != b.rows || child.high.page != b.high.page ||
                child.high.slot != b.high.slot)
                fail(db, "incorrect index separator");
        } else if (b.child || b.rows != 1)
            fail(db, "bad index leaf");
        sum.high = b.high;
        if (__builtin_add_overflow(sum.rows, b.rows, &sum.rows))
            fail(db, "index count overflow");
    }
    if (sum.rows != p.count)
        fail(db, "incorrect index count");
    return sum;
}

static void verify_index(DB *db, Table *t, unsigned col, size_t rows, unsigned char *owner,
                         unsigned kind) {
    Schema *s = &t->schema;
    uint32_t root = s->indexes[col];
    IndexKey key = s->keys[col];
    if (!key.n)
        key = (IndexKey){1, s->cols[col].unique, {col}};
    const Page *p = read_page(db, root);
    if (p->node.count != rows)
        fail(db, "index row count mismatch");
    bool tree = p->node.magic == TREE_MAGIC;
    if (tree)
        subtree(db, owner, root, p->node.level);
    else {
        Directory dir = p->directory;
        claim(db, owner, root, INDEX);
        if (rows > LEAVES * ENTRIES)
            fail(db, "legacy index too large");
        for (size_t j = 0; j * ENTRIES < rows; j++)
            claim(db, owner, dir.leaves[j], INDEX);
    }
    // Matching cardinality and injective references to live rows prove
    // coverage. Check key ordering and uniqueness independently of probes.
    Mark start = mark_memory(db);
    unsigned char *seen = reserve(db, (size_t)db->store.count * 128);
    Tid prev = {0};
    for (size_t j = 0; j < rows; j++) {
        Tid tid = index_tid(db, root, j);
        if (tid.page >= db->store.count || owner[tid.page] != kind || tid.slot >= 1024)
            fail(db, "index references another table");
        unsigned char *byte = seen + (size_t)tid.page * 128 + tid.slot / 8;
        unsigned mask = 1u << (tid.slot % 8);
        if (*byte & mask)
            fail(db, "duplicate index reference");
        *byte |= mask;
        Mark row = mark_memory(db);
        Value a[MAX_COLS], b[MAX_COLS];
        fetch_row(db, t, tid, b);
        if (j) {
            peek_row(db, t, prev, a);
            bool unique = key.unique;
            int cmp = 0;
            for (unsigned k = 0; k < key.n && !cmp; k++) {
                unsigned f = key.fields[k];
                cmp = compare(a[f], b[f]);
                if (!a[f].type)
                    unique = false;
            }
            if (!cmp && unique)
                fail(db, "duplicate unique index key");
            if (!cmp && tree)
                cmp = prev.page == tid.page  ? (int)prev.slot - tid.slot
                      : prev.page > tid.page ? 1
                                             : -1;
            if (cmp > 0)
                fail(db, "index keys out of order");
        }
        prev = tid;
        rewind_memory(db, row);
    }
    rewind_memory(db, start);
}

static int inspect(DB *db, const char *path) {
    if (setjmp(db->recover)) {
        fprintf(stderr, "ERROR: %s\n", db->error);
        return 1;
    }
    open_existing(db, path, false);
    struct stat st;
    if (fstat(db->store.fd, &st) || db->store.revision != st.st_size)
        fail(db, "incomplete tail or concurrent append, retry offline");
    Catalog cat = {0};
    if (db->store.count)
        cat = read_page(db, 0)->catalog;
    if (cat.count > MAX_TABLES)
        fail(db, "bad catalog");
    unsigned char *owner = reserve(db, db->store.count + 1);
    owner[0] = META;
    for (uint32_t id = cat.free_head; id; id = read_page(db, id)->heap.next)
        claim(db, owner, id, FREE);
    size_t total = 0, indexes = 0;
    for (unsigned i = 0; i < cat.count; i++) {
        claim(db, owner, cat.tables[i], META);
        Table t = table_at(db, cat.tables[i]);
        size_t rows = heap_rows(db, &t, owner, HEAP + i);
        total += rows;
        for (unsigned j = 0; j < t.schema.count; j++) {
            Column c = t.schema.cols[j];
            if (!t.schema.indexes[j]) {
                if (c.index[0] || (rows && c.unique))
                    fail(db, "missing index on %s", c.name);
                continue;
            }
            verify_index(db, &t, j, rows, owner, HEAP + i);
            indexes++;
        }
        Mark m = mark_memory(db);
        check_constraints(db, t);
        rewind_memory(db, m);
    }
    for (uint32_t i = 0; i < db->store.count; i++)
        if (!owner[i])
            fail(db, "unreachable page %u", i);
    printf("ok: %u tables, %zu rows, %zu indexes, %u pages\n", cat.count, total, indexes,
           db->store.count);
    return 0;
}
int verify(const char *path) {
    DB *db = calloc(1, sizeof *db);
    if (!db)
        return 1;
    db->store.fd = -1;
    int rc = inspect(db, path);
    close_store(db);
    free(db);
    return rc;
}
