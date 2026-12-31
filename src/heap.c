#include "tuplephant.h"
#include <stdlib.h>
#include <string.h>

static Catalog catalog(DB *db) {
    if (!db->store.count)
        return (Catalog){0};
    Catalog c = read_page(db, 0)->catalog;
    if (c.count > MAX_TABLES)
        fail(db, "invalid catalog");
    return c;
}

int field(DB *db, const Schema *s, const char *name) {
    for (unsigned i = 0; i < s->count; i++)
        if (!strcmp(name, s->cols[i].name))
            return i;
    fail(db, "unknown column %s", name);
}

Table table_at(DB *db, uint32_t id) {
    Table t = {id, read_page(db, id)->schema};
    Schema *s = &t.schema;
    if (!id || !s->count || s->count > MAX_COLS || !memchr(s->name, 0, NAME_LEN) ||
        s->primary >> s->count)
        fail(db, "invalid schema");
    for (unsigned i = 0; i < s->count; i++) {
        Column *col = &s->cols[i];
        if (!memchr(col->name, 0, NAME_LEN) || !memchr(col->index, 0, NAME_LEN) ||
            col->type < INTEGER || col->type > REAL)
            fail(db, "invalid column");
        if (s->defaults[i].type &&
            (s->defaults[i].type != col->type ||
             (col->type == TEXT && !memchr(s->defaults[i].data, 0, sizeof s->defaults[i].data))))
            fail(db, "invalid default");
        IndexKey k = s->keys[i];
        if (k.n > sizeof k.fields || (k.n && k.fields[0] != i))
            fail(db, "invalid index key");
        for (unsigned j = 0; j < k.n; j++)
            if (k.fields[j] >= s->count)
                fail(db, "invalid index column");
    }
    return t;
}
Table lookup(DB *db, const char *name) {
    Catalog c = catalog(db);
    for (unsigned i = 0; i < c.count; i++) {
        Table t = table_at(db, c.tables[i]);
        if (!strcmp(t.schema.name, name))
            return t;
    }
    fail(db, "unknown table %s", name);
}

void create_table(DB *db, Schema *s) {
    if (!db->store.count)
        new_page(db);
    Catalog c = catalog(db);
    if (c.count == MAX_TABLES)
        fail(db, "too many tables");
    for (unsigned i = 0; i < c.count; i++) {
        Table t = table_at(db, c.tables[i]);
        if (!strcmp(t.schema.name, s->name))
            fail(db, "table already exists");
    }
    for (unsigned i = 0; i < s->count; i++) {
        if (s->primary & (1u << i))
            s->cols[i].required = true;
        if (s->primary == (1u << i))
            s->cols[i].unique = true;
    }
    uint32_t id = new_page(db);
    edit_page(db, id)->schema = *s;
    Catalog *root = &edit_page(db, 0)->catalog;
    root->tables[root->count++] = id;
}

void drop_table(DB *db, Table table) {
    Catalog c = catalog(db);
    unsigned idx = c.count;
    for (unsigned i = 0; i < c.count; i++) {
        Table other = table_at(db, c.tables[i]);
        if (other.id == table.id)
            idx = i;
        for (unsigned j = 0; j < other.schema.count; j++)
            if (other.schema.cols[j].ref_table == table.id)
                fail(db, "table is referenced by %s", other.schema.name);
    }
    if (idx == c.count)
        fail(db, "unknown table");
    uint32_t page = table.schema.first;
    for (uint32_t visits = 0; page; visits++) {
        if (visits >= db->store.count)
            fail(db, "invalid heap chain");
        uint32_t next = read_page(db, page)->heap.next;
        recycle_page(db, page);
        page = next;
    }
    for (unsigned i = 0; i < table.schema.count; i++)
        release_index(db, table.schema.indexes[i]);
    recycle_page(db, table.id);
    Catalog *root = &edit_page(db, 0)->catalog;
    root->count--;
    root->tables[idx] = root->tables[root->count];
}

// A heap page grows the slot directory forward and packed tuples backward.
// Dead slots keep their number, so another row's TID never changes on delete.
static size_t directory(unsigned count) {
    return sizeof(HeapHeader) + sizeof(Slot) * count;
}
static Slot slot_at(DB *db, const Page *p, unsigned i) {
    if (p->heap.end > PAGE_BYTES || p->heap.end < directory(p->heap.count) || i >= p->heap.count)
        fail(db, "invalid slot directory");
    Slot slot;
    memcpy(&slot, p->bytes + directory(i), sizeof slot);
    if (slot.size && (slot.offset < p->heap.end || slot.offset + slot.size > PAGE_BYTES))
        fail(db, "invalid tuple offset");
    return slot;
}
static void set_slot(Page *p, unsigned i, Slot slot) {
    memcpy(p->bytes + directory(i), &slot, sizeof slot);
}

static void decode(DB *db, const Schema *s, const unsigned char *p, size_t size, Value *out,
                   bool copy) {
    const unsigned char *end = p + size;
    uint32_t nulls;
    if (size < sizeof nulls)
        fail(db, "short tuple");
    memcpy(&nulls, p, sizeof nulls);
    p += sizeof nulls;
    for (unsigned i = 0; i < s->count; i++) {
        out[i] = (Value){0};
        if (nulls & (1u << i))
            continue;
        out[i].type = s->cols[i].type;
        if (out[i].type == TEXT) {
            const unsigned char *z = memchr(p, 0, end - p);
            if (!z)
                fail(db, "invalid text field");
            size_t len = z - p + 1;
            out[i].text = copy ? memcpy(reserve(db, len), p, len) : (const char *)p;
            p += len;
        } else {
            if ((size_t)(end - p) < sizeof(int64_t))
                fail(db, "short integer field");
            memcpy(&out[i].number, p, sizeof(int64_t));
            p += sizeof(int64_t);
        }
    }
    if (p != end)
        fail(db, "tuple length mismatch");
}

void fetch_row(DB *db, Table *t, Tid tid, Value *out) {
    const Page *p = read_page(db, tid.page);
    Slot slot = slot_at(db, p, tid.slot);
    if (!slot.size)
        fail(db, "invalid index reference");
    decode(db, &t->schema, p->bytes + slot.offset, slot.size, out, true);
}

// Borrow text from the page only until the next page access.
void peek_row(DB *db, Table *t, Tid tid, Value *out) {
    const Page *p = read_page(db, tid.page);
    Slot slot = slot_at(db, p, tid.slot);
    if (!slot.size)
        fail(db, "invalid index reference");
    decode(db, &t->schema, p->bytes + slot.offset, slot.size, out, false);
}

bool scan_next(DB *db, Scan *scan, Value *values, Tid *tid) {
    if (scan->root) {
        if (scan->from >= scan->to)
            return false;
        *tid = index_tid(db, scan->root, scan->from++);
        fetch_row(db, scan->table, *tid, values);
        return true;
    }
    if (!scan->visited) {
        scan->next.page = scan->table->schema.first;
        scan->visited = 1;
    }
    while (scan->next.page) {
        if (scan->visited > db->store.count)
            fail(db, "invalid heap chain");
        const Page *p = read_page(db, scan->next.page);
        while (scan->next.slot < p->heap.count) {
            *tid = scan->next;
            Slot slot = slot_at(db, p, scan->next.slot++);
            if (!slot.size)
                continue;
            decode(db, &scan->table->schema, p->bytes + slot.offset, slot.size, values, true);
            return true;
        }
        scan->next = (Tid){.page = p->heap.next};
        scan->visited++;
    }
    return false;
}

static size_t encode(DB *db, Schema *s, Value *values, unsigned char *buf) {
    uint32_t nulls = 0;
    size_t size = sizeof nulls;
    for (uint32_t i = 0; i < s->count; i++) {
        Value v = values[i];
        Column *c = &s->cols[i];
        if (v.type == NIL) {
            if (c->required)
                fail(db, "null value in column %s", c->name);
            nulls |= 1u << i;
            continue;
        }
        if (v.type == INTEGER && c->type == REAL) {
            v = (Value){.type = REAL, .real = (double)v.number};
            values[i] = v;
        }
        if (v.type != c->type)
            fail(db, "type mismatch for %s", c->name);
        size_t n = sizeof v.number;
        const void *data = &v.number;
        if (v.type == TEXT) {
            n = strlen(v.text) + 1;
            if (c->width && n - 1 > c->width)
                fail(db, "value too long for %s", c->name);
            data = v.text;
        }
        if (size + n > PAGE_BYTES - directory(1))
            fail(db, "row too large for one page");
        memcpy(buf + size, data, n);
        size += n;
    }
    memcpy(buf, &nulls, sizeof nulls);
    return size;
}

bool overwrite_row(DB *db, Table *t, Tid tid, Value *row) {
    unsigned char bytes[PAGE_BYTES];
    size_t n = encode(db, &t->schema, row, bytes);
    Slot slot = slot_at(db, read_page(db, tid.page), tid.slot);
    if (slot.size != n)
        return false;
    memcpy(edit_page(db, tid.page)->bytes + slot.offset, bytes, n);
    if (db->row_merge)
        db->store.map[tid.page].writes[tid.slot / 64] |= UINT64_C(1) << (tid.slot % 64);
    return true;
}

// Under the commit lock compare each touched slot with every committed
// version since BEGIN. Reapply only local bytes to the newer heap image.
void merge_rows(DB *db, Mapping *map, const Page *old, Page *latest) {
    size_t header = directory(old->heap.count);
    if (header > PAGE_BYTES || memcmp(old, latest, header) || memcmp(old, map->dirty, header))
        fail(db, "serialization conflict, heap changed");
    bool any = false;
    for (unsigned i = 0; i < old->heap.count; i++) {
        if (!(map->writes[i / 64] & (UINT64_C(1) << (i % 64))))
            continue;
        Slot slot = slot_at(db, old, i);
        if (!slot.size || memcmp(old->bytes + slot.offset, latest->bytes + slot.offset, slot.size))
            fail(db, "serialization conflict, row changed");
        memcpy(latest->bytes + slot.offset, map->dirty->bytes + slot.offset, slot.size);
        any = true;
    }
    if (!any)
        fail(db, "serialization conflict, not a row update");
    *map->dirty = *latest;
}

static bool place(DB *db, uint32_t id, const unsigned char *buf, size_t size, Tid *tid) {
    const Page *p = read_page(db, id);
    if (p->heap.end > PAGE_BYTES || p->heap.end < directory(p->heap.count))
        fail(db, "invalid heap header");
    if (p->heap.end < directory(p->heap.count) + size)
        return false;
    unsigned i = 0;
    while (i < p->heap.count && slot_at(db, p, i).size)
        i++;
    if (i == p->heap.count && p->heap.end < directory(i + 1) + size)
        return false;
    Page *out = edit_page(db, id);
    if (i == out->heap.count)
        out->heap.count++;
    out->heap.end -= size;
    memcpy(out->bytes + out->heap.end, buf, size);
    set_slot(out, i, (Slot){out->heap.end, size});
    *tid = (Tid){id, i};
    return true;
}

void insert_row(DB *db, Table *table, Value *values) {
    Schema *s = &table->schema;
    unsigned char buf[PAGE_BYTES];
    size_t size = encode(db, s, values, buf);
    Tid tid;
    if (s->last && place(db, s->last, buf, size, &tid))
        return index_change(db, table, values, tid, true);
    uint32_t id = s->first;
    for (unsigned n = 0; id && id != s->last; n++) {
        if (n >= db->store.count)
            fail(db, "invalid heap chain");
        if (place(db, id, buf, size, &tid))
            return index_change(db, table, values, tid, true);
        id = read_page(db, id)->heap.next;
    }
    uint32_t page = new_page(db);
    edit_page(db, page)->heap.end = PAGE_BYTES;
    if (s->last)
        edit_page(db, s->last)->heap.next = page;
    else
        s->first = page;
    s->last = page;
    edit_page(db, table->id)->schema = *s;
    if (!place(db, page, buf, size, &tid))
        fail(db, "could not store row");
    index_change(db, table, values, tid, true);
}

void remove_row(DB *db, Tid tid) {
    Page *p = edit_page(db, tid.page);
    Slot deleted = slot_at(db, p, tid.slot);
    unsigned char *start = p->bytes + p->heap.end;
    memmove(start + deleted.size, start, deleted.offset - p->heap.end);
    memset(start, 0, deleted.size);
    for (unsigned i = 0; i < p->heap.count; i++) {
        Slot slot = slot_at(db, p, i);
        if (slot.size && slot.offset < deleted.offset) {
            slot.offset += deleted.size;
            set_slot(p, i, slot);
        }
    }
    set_slot(p, tid.slot, (Slot){0});
    p->heap.end += deleted.size;
}

unsigned hash_value(unsigned hash, Value v) {
    if (v.type == TEXT) {
        for (const unsigned char *s = (const unsigned char *)v.text; *s; s++)
            hash = hash * 31 + *s;
        return hash;
    }
    // Fold the exponent and high mantissa into the bucket number.
    // Whole-valued doubles often have zeroes in all 32 low bits.
    uint64_t bits = (v.type == REAL && v.real == 0) ? 0 : (uint64_t)v.number;
    unsigned h = (unsigned)(bits ^ (bits >> 32));
    return hash * 31 + (h ^ (h >> 16));
}

int compare(Value a, Value b) {
    if (!a.type || !b.type)
        return (a.type == NIL) - (b.type == NIL);
    if (a.type == TEXT)
        return strcmp(a.text, b.text);
    if (a.type == REAL || b.type == REAL) {
        long double x = a.type == REAL ? (long double)a.real : (long double)a.number;
        long double y = b.type == REAL ? (long double)b.real : (long double)b.number;
        return (x > y) - (x < y);
    }
    return (a.number > b.number) - (a.number < b.number);
}

// Build statement-local key sets so constraints see the final state of a
// multi-row change, including rows that swapped keys in a single UPDATE.
typedef struct Key {
    struct Key *next;
    Value values[];
} Key;
#define BUCKETS 1024
static Key **keys(DB *db, Table *t, uint32_t mask) {
    Key **buckets = reserve(db, BUCKETS * sizeof(Key *));
    Scan scan = {.table = t};
    Value row[MAX_COLS], key[MAX_COLS];
    Tid tid;
    while (scan_next(db, &scan, row, &tid)) {
        int n = 0;
        unsigned hash = 0;
        bool missing = false;
        for (unsigned i = 0; i < t->schema.count; i++) {
            if (!(mask & (1u << i)))
                continue;
            Value v = row[i];
            if (v.type == NIL)
                missing = true;
            key[n++] = v;
            hash = hash_value(hash, v);
        }
        if (missing)
            continue;
        Key **head = &buckets[hash % BUCKETS];
        for (Key *k = *head; k; k = k->next) {
            int j = 0;
            while (j < n && !compare(k->values[j], key[j]))
                j++;
            if (j == n)
                fail(db, "duplicate key in %s", t->schema.name);
        }
        Key *k = reserve(db, sizeof(Key) + n * sizeof(Value));
        k->next = *head;
        memcpy(k->values, key, n * sizeof(Value));
        *head = k;
    }
    return buckets;
}

void check_constraints(DB *db, Table table) {
    uint32_t primary = table.schema.primary;
    if (primary && (primary & (primary - 1)))
        keys(db, &table, primary);
    Catalog cat = catalog(db);
    for (unsigned j = 0; j < cat.count; j++) {
        Table t = table_at(db, cat.tables[j]);
        for (unsigned i = 0; i < t.schema.count; i++) {
            Column col = t.schema.cols[i];
            if (!col.ref_table || (t.id != table.id && col.ref_table != table.id))
                continue;
            Table target = table_at(db, col.ref_table);
            if (col.ref_col >= target.schema.count ||
                col.type != target.schema.cols[col.ref_col].type)
                fail(db, "invalid reference");
            Key **index = keys(db, &target, 1u << col.ref_col);
            Scan scan = {.table = &t};
            Value row[MAX_COLS];
            Tid tid;
            while (scan_next(db, &scan, row, &tid)) {
                Value v = row[i];
                if (!v.type)
                    continue;
                unsigned hash = hash_value(0, v);
                Key *k = index[hash % BUCKETS];
                while (k && compare(k->values[0], v))
                    k = k->next;
                if (!k)
                    fail(db, "foreign key violation on %s.%s", t.schema.name, col.name);
            }
        }
    }
}
