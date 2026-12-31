#include "tuplephant.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

// Bit 31 is outside the 24-column NULL mask. Rows predating MVCC derive
// their permanent identity from their original location on first update.
#define VERSIONED (1u << 31)
static Version version_at(DB *db, const Page *p, Tid tid) {
    if (tid.slot >= p->heap.count)
        return (Version){0};
    Slot slot = slot_at(db, p, tid.slot);
    if (!slot.size)
        return (Version){0};
    if (slot.size < 4)
        fail(db, "short tuple");
    uint32_t mask;
    memcpy(&mask, p->bytes + slot.offset, 4);
    if (!(mask & VERSIONED))
        return (Version){.id = LEGACY_ROW | ((uint64_t)tid.page << 10) | tid.slot};
    Version v;
    if (slot.size < 4 + sizeof v)
        fail(db, "short version header");
    memcpy(&v, p->bytes + slot.offset + 4, sizeof v);
    if (!v.id || !v.generation)
        fail(db, "invalid row version");
    return v;
}
Version row_version(DB *db, Tid tid) {
    return version_at(db, read_page(db, tid.page), tid);
}
// A changed page can contain many unrelated rows. Compare identities and
// generations, even when a concurrent writer restored the original value.
void validate_target(DB *db, const off_t *latest, Tid tid) {
    if (tid.page >= db->store.committed || !latest[tid.page])
        return;
    Version v = row_version(db, tid);
    if (v.generation & PENDING)
        return; // A private insert or a prior write already locked by us.
    Version current = version_at(db, read_image(db, latest[tid.page]), tid);
    if (v.id != current.id || v.generation != current.generation) {
        db->retry = db->isolation == READ_COMMITTED;
        fail(db, "serialization conflict, locked row changed");
    }
}
void check_chain(DB *db, Tid tid) {
    Version v = row_version(db, tid);
    if ((v.generation & PENDING) || (v.id & LOCAL_ROW))
        fail(db, "uncommitted row version");
    uint64_t limit = db->store.map[tid.page].offset;
    while (v.previous) {
        uint64_t pos = v.previous;
        Version prior;
        if (pos >= limit || limit - pos < sizeof prior + 4 ||
            pread(db->store.fd, &prior, sizeof prior, pos + 4) != (ssize_t)sizeof prior ||
            prior.id != v.id || !prior.generation || prior.generation != v.generation - 1)
            fail(db, "invalid tuple version chain");
        limit = pos;
        v = prior;
    }
}
Version next_version(DB *db, Tid tid) {
    Version v = row_version(db, tid);
    if (v.generation & PENDING)
        return v;
    if (v.generation == PENDING - 1)
        fail(db, "row generation exhausted");
    // Only previously published versions have a stable on-disk location.
    if (v.generation) {
        Page old;
        base_image(db, tid.page, &old);
        Slot s = slot_at(db, &old, tid.slot);
        v.previous = db->store.map[tid.page].offset + s.offset;
    }
    v.generation = (v.generation + 1) | PENDING;
    return v;
}
static void decode(DB *db, const Schema *s, const unsigned char *p, size_t size, Value *out,
                   bool copy) {
    const unsigned char *end = p + size;
    uint32_t nulls;
    if (size < sizeof nulls)
        fail(db, "short tuple");
    memcpy(&nulls, p, sizeof nulls);
    p += sizeof nulls;
    if (nulls & VERSIONED) {
        if ((size_t)(end - p) < sizeof(Version))
            fail(db, "short version header");
        p += sizeof(Version);
    }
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
    check_cancel(db);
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

static size_t encode(DB *db, Schema *s, Value *values, unsigned char *buf, Version version) {
    uint32_t nulls = VERSIONED;
    size_t size = sizeof nulls + sizeof version;
    memcpy(buf + sizeof nulls, &version, sizeof version);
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

bool overwrite_row(DB *db, Table *t, Tid tid, Value *row, Version v) {
    unsigned char bytes[PAGE_BYTES];
    size_t n = encode(db, &t->schema, row, bytes, v);
    Slot slot = slot_at(db, read_page(db, tid.page), tid.slot);
    if (slot.size != n)
        return false;
    memcpy(edit_page(db, tid.page)->bytes + slot.offset, bytes, n);
    db->store.map[tid.page].heap_table = t->id;
    return true;
}

static bool place(DB *db, Table *t, uint32_t id, const unsigned char *buf, size_t size, Tid *tid) {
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
    db->store.map[id].heap_table = t->id;
    if (i == out->heap.count)
        out->heap.count++;
    out->heap.end -= size;
    memcpy(out->bytes + out->heap.end, buf, size);
    set_slot(out, i, (Slot){out->heap.end, size});
    *tid = (Tid){id, i};
    return true;
}

void insert_row(DB *db, Table *table, Value *values) {
    check_cancel(db);
    insert_version(db, table, values, (Version){LOCAL_ROW | ++db->local_id, PENDING | 1, 0});
}
void insert_version(DB *db, Table *table, Value *values, Version v) {
    Schema *s = &table->schema;
    unsigned char buf[PAGE_BYTES];
    size_t size = encode(db, s, values, buf, v);
    Tid tid;
    if (s->last && place(db, table, s->last, buf, size, &tid))
        return index_change(db, table, values, tid, true);
    uint32_t id = s->first;
    for (unsigned n = 0; id && id != s->last; n++) {
        if (n >= db->store.count)
            fail(db, "invalid heap chain");
        if (place(db, table, id, buf, size, &tid))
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
    if (!place(db, table, page, buf, size, &tid))
        fail(db, "could not store row");
    index_change(db, table, values, tid, true);
}

void remove_row(DB *db, Table *t, Tid tid) {
    db->store.map[tid.page].heap_table = t->id;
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
    Tid tid;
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
        k->tid = tid;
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
                // Only a new reference in this transaction needs protection.
                // Publication revalidates under flock and must never wait here.
                if (!db->locked && db->held && t.id == table.id &&
                    (row_version(db, tid).generation & PENDING))
                    row_lock(db, k->tid, KEY_SHARE, WAIT);
            }
        }
    }
}

// The snapshot is a vector of committed page offsets. On a stale snapshot,
// extract the old versions to retire and the private versions to install.
// Reapply the values, never the SQL predicates, to avoid picking up phantoms.
typedef struct Edit {
    struct Edit *next;
    Tid tid;
    Version version;
    Value values[];
} Edit;
struct Delta {
    Delta *next;
    Table table;
    uint32_t epoch;
    Edit *retire, *install;
};
Delta *capture_writes(DB *db) {
    Store *s = &db->store;
    Delta *head = NULL;
    for (uint32_t id = 1; id < s->count; id++) {
        Mapping m = s->map[id];
        if (!m.heap_table || !m.dirty)
            continue;
        Delta *d = head;
        while (d && d->table.id != m.heap_table)
            d = d->next;
        if (!d) {
            d = reserve(db, sizeof *d);
            d->table = table_at(db, m.heap_table);
            d->epoch = read_page(db, 0)->catalog.ddl_epoch;
            d->next = head;
            head = d;
        }
        Page base = {0};
        if (!m.fresh)
            base_image(db, id, &base);
        for (unsigned i = 0; i < base.heap.count || i < m.dirty->heap.count; i++) {
            Tid tid = {id, i};
            Version old = version_at(db, &base, tid), v = version_at(db, m.dirty, tid);
            if (old.id && (old.id != v.id || old.generation != v.generation)) {
                Edit *e = reserve(db, sizeof *e);
                e->tid = tid;
                e->version = old;
                e->next = d->retire;
                d->retire = e;
            }
            if (v.generation & PENDING) {
                Edit *e = reserve(db, sizeof *e + d->table.schema.count * sizeof(Value));
                e->version = v;
                fetch_row(db, &d->table, tid, e->values);
                e->next = d->install;
                d->install = e;
            }
        }
    }
    return head;
}

void restore_writes(DB *db, Delta *head) {
    for (Delta *d = head; d; d = d->next) {
        if (read_page(db, 0)->catalog.ddl_epoch != d->epoch)
            fail(db, "serialization conflict, schema changed");
        Table *t = &d->table;
        *t = table_at(db, t->id);
        prepare_indexes(db, t);
        for (Edit *e = d->retire; e; e = e->next) {
            Version current = row_version(db, e->tid);
            if (current.id != e->version.id || current.generation != e->version.generation)
                fail(db, "serialization conflict, row changed");
            Value row[MAX_COLS];
            fetch_row(db, t, e->tid, row);
            index_change(db, t, row, e->tid, false);
            remove_row(db, t, e->tid);
        }
    }
    for (Delta *d = head; d; d = d->next)
        for (Edit *e = d->install; e; e = e->next)
            insert_version(db, &d->table, e->values, e->version);
    for (Delta *d = head; d; d = d->next)
        check_constraints(db, d->table);
}

static void rewrite_versions(DB *db, Page *p, bool compact) {
    for (unsigned i = 0; i < p->heap.count; i++) {
        Slot s = slot_at(db, p, i);
        if (!s.size)
            continue;
        Version v = version_at(db, p, (Tid){0, i});
        if (!v.generation)
            continue;
        if (compact)
            v.previous = 0;
        else if (v.generation & PENDING) {
            if (v.id & LOCAL_ROW) {
                Catalog *c = &edit_page(db, 0)->catalog;
                uint64_t id = ((uint64_t)c->next_hi << 32) | c->next_lo;
                if (++id >= LEGACY_ROW)
                    fail(db, "row identity space exhausted");
                c->next_hi = id >> 32;
                c->next_lo = (uint32_t)id;
                v.id = id;
            }
            v.generation &= ~PENDING;
        } else
            continue;
        memcpy(p->bytes + s.offset + 4, &v, sizeof v);
    }
}
void publish_versions(DB *db) {
    Store *s = &db->store;
    for (unsigned i = 1; i < s->count; i++)
        if (s->map[i].heap_table && s->map[i].dirty)
            rewrite_versions(db, s->map[i].dirty, false);
}
void prune_versions(DB *db, Page *page) {
    rewrite_versions(db, page, true);
}
