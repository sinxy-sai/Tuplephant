#include "parser.h"
#include <string.h>

static Value text(const char *s) {
    return (Value){.type = TEXT, .text = s};
}
static Value integer(int64_t v) {
    return (Value){.type = INTEGER, .number = v};
}
static Value boolean(bool v) {
    return (Value){.type = BOOLEAN, .number = v};
}

void describe_table(Parser *p) {
    DB *db = p->db;
    Table t = lookup(db, identifier(p));
    finish(p);
    Output o = db->output;
    const char *names[] = {"column_name", "type",        "nullable",        "primary_key",
                           "unique_key",  "has_default", "references_table"};
    Type types[] = {TEXT, TEXT, BOOLEAN, BOOLEAN, BOOLEAN, BOOLEAN, TEXT};
    o.columns(o.context, 7, names, types);
    const char *labels[] = {"null", "bigint", "text", "boolean", "double precision"};
    for (unsigned i = 0; i < t.schema.count; i++) {
        Column c = t.schema.cols[i];
        char width[32];
        snprintf(width, sizeof width, "varchar(%u)", c.width);
        Value v[] = {text(c.name),
                     text(c.width ? width : labels[c.type]),
                     boolean(!c.required),
                     boolean(t.schema.primary & (1u << i)),
                     boolean(c.unique),
                     boolean(t.schema.defaults[i].type),
                     {0}};
        Table parent;
        if (c.ref_table) {
            parent = table_at(db, c.ref_table);
            v[6] = text(parent.schema.name);
        }
        o.row(o.context, 7, v);
    }
    strcpy(db->tag, "DESCRIBE");
}
static void indexes(Output o, Table *t) {
    Schema *s = &t->schema;
    for (unsigned j = 0; j < s->count; j++) {
        Column *c = &s->cols[j];
        if (!c->unique && !c->index[0])
            continue;
        IndexKey k = s->keys[j];
        if (!k.n)
            k = (IndexKey){1, c->unique, {j}};
        char columns[8 * (NAME_LEN + 2)] = {0};
        for (unsigned i = 0; i < k.n; i++) {
            if (i)
                strcat(columns, ", ");
            strcat(columns, s->cols[k.fields[i]].name);
        }
        Value v[] = {text(s->name), text(c->index[0] ? c->index : "unique key"), boolean(k.unique),
                     text(columns)};
        o.row(o.context, 4, v);
    }
}

void show_catalog(Parser *p) {
    DB *db = p->db;
    Output o = db->output;
    strcpy(db->tag, "SHOW");
    if (take(p, "stats")) {
        finish(p);
        Store *s = &db->store;
        uint32_t dirty = 0;
        for (unsigned i = 0; i < s->count; i++)
            dirty += s->map[i].dirty != NULL;
        const char *names[] = {"pages",      "log_bytes",    "dirty_pages",
                               "cache_hits", "cache_misses", "savepoint_bytes"};
        Type types[] = {INTEGER, INTEGER, INTEGER, INTEGER, INTEGER, INTEGER};
        Value v[] = {integer(s->count), integer(s->revision), integer(dirty),
                     integer(s->hits),  integer(s->misses),   integer(db->saved_bytes)};
        o.columns(o.context, 6, names, types);
        o.row(o.context, 6, v);
        return;
    }
    const char *name = p->token;
    const char *setting = NULL;
    char timeout[32];
    if (take(p, "transaction_isolation"))
        setting = db->isolation == READ_COMMITTED    ? "read committed"
                  : db->isolation == REPEATABLE_READ ? "repeatable read"
                                                     : "serializable";
    else if (take(p, "default_transaction_isolation"))
        setting = "serializable";
    else if (take(p, "transaction_read_only"))
        setting = db->readonly || db->tx_readonly ? "on" : "off";
    else if (take(p, "server_version"))
        setting = TUPLEPHANT_VERSION " (Tuplephant)";
    else if (take(p, "client_encoding") || take(p, "server_encoding"))
        setting = "UTF8";
    else if (take(p, "timezone"))
        setting = "UTC";
    else if (take(p, "standard_conforming_strings") || take(p, "integer_datetimes"))
        setting = "on";
    else if (take(p, "application_name"))
        setting = db->application;
    else if (take(p, "lock_timeout")) {
        snprintf(timeout, sizeof timeout, "%u%s", db->lock_timeout, db->lock_timeout ? "ms" : "");
        setting = timeout;
    }
    if (setting) {
        finish(p);
        Type type = TEXT;
        Value v = text(setting);
        o.columns(o.context, 1, &name, &type);
        o.row(o.context, 1, &v);
        return;
    }
    bool list = take(p, "indexes");
    if (!list)
        need(p, "tables");
    finish(p);
    const char *names[] = {"table_name", "index_name", "is_unique", "columns"};
    Type types[] = {TEXT, TEXT, BOOLEAN, TEXT};
    o.columns(o.context, list ? 4 : 1, names, types);
    Catalog c = {0};
    if (db->store.count)
        c = read_page(db, 0)->catalog;
    if (c.count > MAX_TABLES)
        fail(db, "invalid catalog");
    for (unsigned i = 0; i < c.count; i++) {
        Table t = table_at(db, c.tables[i]);
        if (list)
            indexes(o, &t);
        else {
            Value v = text(t.schema.name);
            o.row(o.context, 1, &v);
        }
    }
}
