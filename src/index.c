#include "tuplephant.h"
#include <string.h>

// Each internal entry stores the greatest TID (in key order) below it
// and a rank count. The key itself lives in the heap, including long text.
static void validate(DB *db, const IndexNode *p, unsigned level) {
    if (p->magic != TREE_MAGIC || p->level != level || level > 12 || p->used > FANOUT ||
        (level && !p->used))
        fail(db, "invalid index node");
}
static uint32_t node(DB *db, unsigned level) {
    uint32_t id = new_page(db);
    IndexNode *p = &edit_page(db, id)->node;
    p->magic = TREE_MAGIC;
    p->level = level;
    return id;
}

static Branch summary(DB *db, uint32_t id) {
    const IndexNode *p = &read_page(db, id)->node;
    if (!p->used || p->used > FANOUT)
        fail(db, "bad index child");
    return (Branch){p->items[p->used - 1].high, id, p->count};
}
static void recount(DB *db, IndexNode *p) {
    p->count = 0;
    for (unsigned i = 0; i < p->used; i++)
        if (__builtin_add_overflow(p->count, p->items[i].rows, &p->count))
            fail(db, "index too large");
}

typedef struct {
    Table *t;
    IndexKey key;
    Value *row;
    Tid tid;
    bool add;
} Mutation;

static int order(DB *db, Mutation *m, Tid other) {
    Value v[MAX_COLS];
    peek_row(db, m->t, other, v);
    bool unique = m->add && m->key.unique;
    for (unsigned k = 0; k < m->key.n; k++) {
        unsigned i = m->key.fields[k];
        int c = compare(v[i], m->row[i]);
        if (c)
            return c;
        if (!v[i].type)
            unique = false;
    }
    if (unique)
        fail(db, "duplicate key in %s", m->t->schema.name);
    if (other.page != m->tid.page)
        return other.page < m->tid.page ? -1 : 1;
    return (int)other.slot - m->tid.slot;
}
static void erase(IndexNode *p, unsigned i) {
    p->used--;
    memmove(p->items + i, p->items + i + 1, (p->used - i) * sizeof(Branch));
}
static void append_at(IndexNode *p, unsigned i, Branch b) {
    memmove(p->items + i + 1, p->items + i, (p->used - i) * sizeof(Branch));
    p->items[i] = b;
    p->used++;
}

// Return the new right sibling on split. Merge adjacent children on
// deletion if both fit. No live separator ever references a removed row.
static uint32_t change(DB *db, Mutation *m, uint32_t id, unsigned level) {
    IndexNode *p = &edit_page(db, id)->node;
    validate(db, p, level);
    unsigned lo = 0, hi = p->used;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (order(db, m, p->items[mid].high) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!level) {
        if (m->add)
            append_at(p, lo, (Branch){m->tid, 0, 1});
        else {
            if (lo == p->used || order(db, m, p->items[lo].high))
                fail(db, "missing index entry");
            erase(p, lo);
        }
    } else {
        if (lo == p->used)
            lo--;
        uint32_t child = p->items[lo].child;
        uint32_t right = change(db, m, child, level - 1);
        IndexNode *c = &edit_page(db, child)->node;
        if (!c->used) {
            recycle_page(db, child);
            erase(p, lo);
        } else {
            p->items[lo] = summary(db, child);
            if (right)
                append_at(p, lo + 1, summary(db, right));
            else if (!m->add && p->used > 1 && c->used < FANOUT / 2) {
                unsigned j = lo ? lo - 1 : 0;
                uint32_t a = p->items[j].child, b = p->items[j + 1].child;
                if (read_page(db, a)->node.used + read_page(db, b)->node.used <= FANOUT) {
                    IndexNode *x = &edit_page(db, a)->node, *y = &edit_page(db, b)->node;
                    validate(db, x, level - 1);
                    validate(db, y, level - 1);
                    memcpy(x->items + x->used, y->items, y->used * sizeof(Branch));
                    x->used += y->used;
                    recount(db, x);
                    p->items[j] = summary(db, a);
                    erase(p, j + 1);
                    recycle_page(db, b);
                }
            }
        }
    }
    uint32_t split = 0;
    if (p->used > FANOUT) {
        split = node(db, level);
        IndexNode *r = &edit_page(db, split)->node;
        r->used = p->used / 2;
        p->used -= r->used;
        memcpy(r->items, p->items + p->used, r->used * sizeof(Branch));
        recount(db, r);
    }
    recount(db, p);
    return split;
}

static void mutate(DB *db, uint32_t root, Mutation m) {
    IndexNode *p = &edit_page(db, root)->node;
    uint32_t split = change(db, &m, root, p->level);
    if (split) {
        uint32_t left = node(db, p->level);
        edit_page(db, left)->node = *p;
        p->level++;
        p->used = 2;
        p->items[0] = summary(db, left);
        p->items[1] = summary(db, split);
        recount(db, p);
    }
    while (p->level && p->used == 1) {
        uint32_t child = p->items[0].child;
        const IndexNode *q = &read_page(db, child)->node;
        validate(db, q, p->level - 1);
        *p = *q;
        recycle_page(db, child);
    }
}

void index_change(DB *db, Table *t, Value *row, Tid tid, bool add) {
    for (unsigned i = 0; i < t->schema.count; i++)
        if (t->schema.indexes[i])
            mutate(db, t->schema.indexes[i], (Mutation){t, t->schema.keys[i], row, tid, add});
}

static void release_tree(DB *db, uint32_t root, unsigned level) {
    IndexNode p = read_page(db, root)->node;
    validate(db, &p, level);
    if (level)
        for (unsigned i = 0; i < p.used; i++)
            release_tree(db, p.items[i].child, level - 1);
    recycle_page(db, root);
}
void release_index(DB *db, uint32_t root) {
    if (!root)
        return;
    const IndexNode *p = &read_page(db, root)->node;
    if (p->magic == TREE_MAGIC)
        return release_tree(db, root, p->level);
    Directory dir = read_page(db, root)->directory;
    if (dir.count > LEAVES * ENTRIES)
        fail(db, "invalid index size");
    for (size_t i = 0; i * ENTRIES < dir.count; i++)
        recycle_page(db, dir.leaves[i]);
    recycle_page(db, root);
}

// Lazily upgrade old sorted directories in the first writing transaction.
void prepare_indexes(DB *db, Table *t) {
    Schema *s = &t->schema;
    for (unsigned i = 0; i < s->count; i++) {
        Column *c = &s->cols[i];
        if (!c->unique && !c->index[0])
            continue;
        IndexKey *key = &s->keys[i];
        if (!key->n)
            *key = (IndexKey){1, c->unique, {i}};
        uint32_t root = s->indexes[i];
        if (root && read_page(db, root)->node.magic == TREE_MAGIC)
            continue;
        release_index(db, root);
        s->indexes[i] = root = node(db, 0);
        Scan scan = {.table = t};
        Tid tid;
        Value row[MAX_COLS];
        while (scan_next(db, &scan, row, &tid))
            mutate(db, root, (Mutation){t, *key, row, tid, true});
        edit_page(db, t->id)->schema = *s;
    }
}

void define_index(DB *db, const char *name, Table *table, IndexKey key) {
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
            s->keys[j] = (IndexKey){0};
            s->cols[j].index[0] = 0;
            return;
        }
    }
    if (!table)
        fail(db, "index not found");
    unsigned j = key.fields[0];
    Column *col = &table->schema.cols[j];
    if (col->index[0] || col->unique)
        fail(db, "column already indexed");
    strcpy(col->index, name);
    table->schema.keys[j] = key;
    prepare_indexes(db, table);
}

Tid index_tid(DB *db, uint32_t root, unsigned n) {
    const IndexNode *p = &read_page(db, root)->node;
    if (n >= p->count)
        fail(db, "bad index position");
    if (p->magic != TREE_MAGIC) {
        if (n >= ENTRIES * LEAVES)
            fail(db, "invalid legacy index");
        uint32_t page = read_page(db, root)->directory.leaves[n / ENTRIES];
        return read_page(db, page)->entries[n % ENTRIES];
    }
    unsigned level = p->level;
    for (;;) {
        validate(db, p, level);
        unsigned i = 0;
        while (i < p->used && n >= p->items[i].rows)
            n -= p->items[i++].rows;
        if (i == p->used)
            fail(db, "bad index rank");
        if (!level)
            return p->items[i].high;
        p = &read_page(db, p->items[i].child)->node;
        level--;
    }
}
void index_fetch(DB *db, Table *t, uint32_t root, unsigned n, Value *row) {
    fetch_row(db, t, index_tid(db, root, n), row);
}
