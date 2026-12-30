#include "tuplephant.h"
#include <stdlib.h>
#include <string.h>

// A directory points to dense pages of TIDs sorted by a single column.
// Probe the heap for comparison keys; even large TEXT keys fit this layout.
typedef struct {
    Value key;
    Tid tid;
} Entry;
static int by_key(const void *left, const void *right) {
    const Entry *a = left, *b = right;
    return compare(a->key, b->key);
}

void release_index(DB *db, uint32_t root) {
    if (!root)
        return;
    Directory dir = read_page(db, root)->directory;
    if (dir.count > LEAVES * ENTRIES)
        fail(db, "invalid index size");
    for (size_t i = 0; i * ENTRIES < dir.count; i++)
        recycle_page(db, dir.leaves[i]);
    recycle_page(db, root);
}

static uint32_t build(DB *db, Table *t, int col) {
    size_t count = 0, cap = 0;
    Entry *entries = NULL;
    Scan scan = {.table = t};
    Value row[MAX_COLS];
    Tid tid;
    while (scan_next(db, &scan, row, &tid)) {
        if (count == LEAVES * ENTRIES)
            fail(db, "index capacity exceeded");
        if (count == cap) {
            cap = cap ? cap * 2 : 128;
            Entry *tmp = reserve(db, cap * sizeof(Entry));
            if (entries)
                memcpy(tmp, entries, count * sizeof(Entry));
            entries = tmp;
        }
        entries[count++] = (Entry){row[col], tid};
    }
    if (count)
        qsort(entries, count, sizeof(Entry), by_key);
    uint32_t root = new_page(db);
    Directory *dir = &edit_page(db, root)->directory;
    dir->count = count;
    for (size_t i = 0; i < count; i += ENTRIES) {
        uint32_t leaf = new_page(db);
        dir->leaves[i / ENTRIES] = leaf;
        Tid *out = edit_page(db, leaf)->entries;
        for (size_t j = 0; j < ENTRIES && i + j < count; j++)
            out[j] = entries[i + j].tid;
    }
    return root;
}

void rebuild_indexes(DB *db, Table *t) {
    // Rebuild only after constraints pass. The new directory and modified
    // heap pages share one commit, so readers never mix TIDs across versions.
    for (unsigned i = 0; i < t->schema.count; i++) {
        Column *col = &t->schema.cols[i];
        if (!col->unique && !col->index[0])
            continue;
        release_index(db, t->schema.indexes[i]);
        t->schema.indexes[i] = build(db, t, i);
        edit_page(db, t->id)->schema.indexes[i] = t->schema.indexes[i];
    }
}

void define_index(DB *db, const char *name, Table *table, int column) {
    Catalog cat = {0};
    if (db->store.count)
        cat = read_page(db, 0)->catalog;
    if (cat.count > MAX_TABLES)
        fail(db, "invalid catalog");
    for (unsigned i = 0; i < cat.count; i++) {
        Table t = table_at(db, cat.tables[i]);
        for (unsigned j = 0; j < t.schema.count; j++) {
            if (strcmp(name, t.schema.cols[j].index))
                continue;
            if (table)
                fail(db, "index already exists");
            release_index(db, t.schema.indexes[j]);
            Schema *s = &edit_page(db, t.id)->schema;
            s->indexes[j] = 0;
            s->cols[j].index[0] = 0;
            return;
        }
    }
    if (!table)
        fail(db, "index not found");
    Column *col = &table->schema.cols[column];
    if (col->index[0] || col->unique)
        fail(db, "column already indexed");
    uint32_t root = build(db, table, column);
    Schema *s = &edit_page(db, table->id)->schema;
    strcpy(s->cols[column].index, name);
    s->indexes[column] = root;
}

void index_fetch(DB *db, Table *t, uint32_t root, unsigned n, Value *row) {
    const Directory *dir = &read_page(db, root)->directory;
    if (n >= dir->count || n >= ENTRIES * LEAVES)
        fail(db, "bad index position");
    uint32_t page = dir->leaves[n / ENTRIES];
    Tid tid = read_page(db, page)->entries[n % ENTRIES];
    fetch_row(db, t, tid, row);
}
