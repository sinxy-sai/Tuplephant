#include "tuplephant.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t id;
    Page page;
} Image;

struct Savepoint {
    char name[NAME_LEN];
    Savepoint *prev;
    uint32_t count, n, committed;
    off_t revision;
    bool ddl;
    unsigned held;
    Mapping *snapshot;
    Image images[];
};

unsigned saved_locks(DB *db) {
    return db->marks ? db->marks->held : 0;
}
static void pop(DB *db) {
    Savepoint *p = db->marks;
    db->marks = p->prev;
    db->saved_bytes -= sizeof *p + p->n * sizeof(Image) + p->count * sizeof(Mapping);
    free(p);
}
void clear_marks(DB *db) {
    while (db->marks)
        pop(db);
}

void savepoint(DB *db, const char *name) {
    Store *s = &db->store;
    size_t n = 0;
    for (unsigned i = 0; i < s->count; i++)
        n += s->map[i].dirty != NULL;
    size_t size = sizeof(Savepoint) + n * sizeof(Image) + s->count * sizeof(Mapping);
    if (size > 64u * 1024 * 1024 - db->saved_bytes)
        fail(db, "savepoint memory limit exceeded");
    Savepoint *p = malloc(size);
    if (!p)
        fail(db, "out of memory");
    db->saved_bytes += size;
    p->prev = db->marks;
    db->marks = p;
    strcpy(p->name, name);
    p->count = s->count;
    p->n = 0;
    for (unsigned i = 0; i < s->count; i++)
        if (s->map[i].dirty)
            p->images[p->n++] = (Image){i, *s->map[i].dirty};
    p->snapshot = (Mapping *)(p->images + n);
    if (s->count)
        memcpy(p->snapshot, s->map, s->count * sizeof(Mapping));
    for (unsigned i = 0; i < s->count; i++)
        p->snapshot[i].dirty = NULL;
    p->committed = s->committed;
    p->revision = s->revision;
    p->ddl = db->ddl;
    p->held = db->held;
}

void unwind(DB *db, const char *name, bool restore) {
    Savepoint *p = db->marks;
    while (p && strcmp(p->name, name))
        p = p->prev;
    if (!p)
        fail(db, "unknown savepoint %s", name);
    while (db->marks != p)
        pop(db);
    if (!restore) {
        pop(db);
        return;
    }
    unlock_to(db, p->held);
    discard(db);
    Store *s = &db->store;
    s->count = p->count;
    s->committed = p->committed;
    s->revision = p->revision;
    db->ddl = p->ddl;
    if (s->count)
        memcpy(s->map, p->snapshot, s->count * sizeof(Mapping));
    for (unsigned i = 0; i < p->n; i++)
        *edit_page(db, p->images[i].id) = p->images[i].page;
    db->failed = false;
}
