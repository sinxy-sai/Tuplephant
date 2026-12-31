#include "parser.h"
#include <string.h>

static void primary(Parser *p, Schema *s, uint32_t mask) {
    if (s->primary)
        fail(p->db, "multiple primary keys");
    s->primary = mask;
}
static void column(Parser *p, Schema *s) {
    DB *db = p->db;
    if (s->count == MAX_COLS)
        fail(db, "too many columns");
    const char *name = identifier(p);
    for (unsigned i = 0; i < s->count; i++)
        if (!strcmp(s->cols[i].name, name))
            fail(db, "duplicate column %s", name);
    Column *col = &s->cols[s->count];
    strcpy(col->name, name);
    if (take(p, "int") || take(p, "integer") || take(p, "bigint"))
        col->type = INTEGER;
    else if (take(p, "real") || take(p, "float8"))
        col->type = REAL;
    else if (take(p, "double")) {
        need(p, "precision");
        col->type = REAL;
    } else if (take(p, "text"))
        col->type = TEXT;
    else if (take(p, "bool") || take(p, "boolean"))
        col->type = BOOLEAN;
    else if (take(p, "varchar")) {
        col->type = TEXT;
        if (take(p, "(")) {
            int64_t width = positive(p);
            if (width < 1 || width > UINT16_MAX)
                fail(db, "invalid varchar size");
            col->width = width;
            need(p, ")");
        }
    } else
        fail(db, "unsupported data type");
    for (;;) {
        if (take(p, "default")) {
            Expr *e = expression(p, 4);
            if (e->op != LITERAL)
                fail(db, "expected literal default");
            Value v = e->literal;
            unsigned j = s->count;
            if (v.type == INTEGER && col->type == REAL)
                v = (Value){.type = REAL, .real = (double)v.number};
            if (v.type && v.type != col->type)
                fail(db, "default type mismatch");
            s->defaults[j].type = v.type;
            if (v.type == TEXT) {
                size_t n = strlen(v.text);
                if (n >= sizeof s->defaults[j].data || (col->width && n > col->width))
                    fail(db, "default too long");
                strcpy(s->defaults[j].data, v.text);
            } else
                memcpy(s->defaults[j].data, &v.number, sizeof v.number);
        } else if (take(p, "not")) {
            need(p, "null");
            col->required = true;
        } else if (take(p, "unique"))
            col->unique = true;
        else if (take(p, "primary")) {
            need(p, "key");
            primary(p, s, 1u << s->count);
        } else if (take(p, "references")) {
            if (col->ref_table)
                fail(db, "multiple references on one column");
            Table target = lookup(db, identifier(p));
            need(p, "(");
            int j = field(db, &target.schema, identifier(p));
            need(p, ")");
            Column ref = target.schema.cols[j];
            if (!ref.unique || ref.type != col->type)
                fail(db, "reference requires a unique column of the same type");
            col->ref_table = target.id;
            col->ref_col = j;
        } else
            break;
    }

    if (s->primary == (1u << s->count))
        col->unique = col->required = true;
    s->count++;
}
static Value default_value(Schema *s, unsigned j) {
    Value v = {.type = s->defaults[j].type};
    if (v.type == TEXT)
        v.text = s->defaults[j].data;
    else
        memcpy(&v.number, s->defaults[j].data, sizeof v.number);
    return v;
}

static void alter(Parser *p) {
    DB *db = p->db;
    need(p, "table");
    Table old = lookup(db, identifier(p)), updated = old;
    Schema *s = &updated.schema;
    need(p, "add");
    take(p, "column");
    column(p, s);
    finish(p);
    // Build a new heap before freeing old pages. Keep the table ID so
    // foreign keys and catalog entries remain valid even on rollback.
    s->first = s->last = 0;
    memset(s->indexes, 0, sizeof s->indexes);
    edit_page(db, old.id)->schema = *s;
    prepare_indexes(db, &updated);
    Scan scan = {.table = &old};
    Value row[MAX_COLS];
    Tid tid;
    while (scan_next(db, &scan, row, &tid)) {
        row[old.schema.count] = default_value(s, old.schema.count);
        insert_row(db, &updated, row);
    }
    check_constraints(db, updated);
    for (unsigned i = 0; i < old.schema.count; i++)
        release_index(db, old.schema.indexes[i]);
    uint32_t id = old.schema.first;
    while (id) {
        uint32_t next = read_page(db, id)->heap.next;
        recycle_page(db, id);
        id = next;
    }
    strcpy(db->tag, "ALTER TABLE");
}

static void create(Parser *p) {
    DB *db = p->db;
    bool unique = take(p, "unique");
    if (unique || take(p, "index")) {
        if (unique)
            need(p, "index");
        const char *name = identifier(p);
        need(p, "on");
        Table table = lookup(db, identifier(p));
        need(p, "(");
        IndexKey key = {.unique = unique};
        uint32_t seen = 0;
        do {
            if (key.n == sizeof key.fields)
                fail(db, "too many index columns");
            int j = field(db, &table.schema, identifier(p));
            if (seen & (1u << j))
                fail(db, "duplicate index column");
            seen |= 1u << j;
            key.fields[key.n++] = j;
        } while (take(p, ","));

        need(p, ")");
        finish(p);
        define_index(db, name, &table, key);
        strcpy(db->tag, "CREATE INDEX");
        return;
    }
    need(p, "table");
    Schema s = {0};
    strcpy(s.name, identifier(p));
    need(p, "(");
    do {
        if (take(p, "primary")) {
            need(p, "key");
            need(p, "(");
            uint32_t mask = 0;
            do {
                uint32_t bit = 1u << field(db, &s, identifier(p));
                if (mask & bit)
                    fail(db, "duplicate primary key column");
                mask |= bit;
            } while (take(p, ","));
            need(p, ")");
            primary(p, &s, mask);
            continue;
        }
        column(p, &s);
    } while (take(p, ","));
    need(p, ")");
    finish(p);
    create_table(db, &s);
    strcpy(db->tag, "CREATE TABLE");
}

typedef struct Change {
    struct Change *next;
    Tid tid;
    Value values[];
} Change;
static void returning(Parser *p, Schema *s, Change *head) {
    DB *db = p->db;
    if (!take(p, "returning")) {
        finish(p);
        return;
    }
    unsigned cols[MAX_COLS], n = 0;
    if (take(p, "*"))
        for (; n < s->count; n++)
            cols[n] = n;
    else
        do {
            if (n == MAX_COLS)
                fail(db, "too many RETURNING fields");
            cols[n++] = field(db, s, identifier(p));
        } while (take(p, ","));
    finish(p);
    Type types[MAX_COLS];
    const char *names[MAX_COLS];
    for (unsigned i = 0; i < n; i++) {
        types[i] = s->cols[cols[i]].type;
        names[i] = s->cols[cols[i]].name;
    }
    Output o = db->output;
    o.columns(o.context, n, names, types);
    for (Change *c = head; c; c = c->next) {
        Value row[MAX_COLS];
        for (unsigned i = 0; i < n; i++)
            row[i] = c->values[cols[i]];
        o.row(o.context, n, row);
    }
}

static void insert(Parser *p) {
    DB *db = p->db;
    need(p, "into");
    Table table = lookup(db, identifier(p));
    Schema *s = &table.schema;
    unsigned columns[MAX_COLS], n = 0;
    if (take(p, "(")) {
        uint32_t seen = 0;
        do {
            int col = field(db, s, identifier(p));
            if (seen & (1u << col))
                fail(db, "column specified twice");
            seen |= 1u << col;
            columns[n++] = col;
        } while (take(p, ","));
        need(p, ")");
    } else
        for (; n < s->count; n++)
            columns[n] = n;
    need(p, "values");
    prepare_indexes(db, &table);
    size_t count = 0;
    Scope empty = {0};
    Change *head = NULL, **tail = &head;
    do {
        Value row[MAX_COLS] = {0};
        for (unsigned j = 0; j < s->count; j++)
            row[j] = default_value(s, j);
        need(p, "(");
        for (unsigned i = 0; i < n; i++) {
            if (i)
                need(p, ",");
            if (take(p, "default"))
                continue;
            Expr *e = expression(p, 1);
            parameter_type(db, e, s->cols[columns[i]].type);
            bind_expr(db, &empty, e);
            row[columns[i]] = evaluate(db, e, NULL);
        }
        need(p, ")");
        insert_row(db, &table, row);
        Change *c = reserve(db, sizeof *c + s->count * sizeof(Value));
        memcpy(c->values, row, s->count * sizeof(Value));
        *tail = c;
        tail = &c->next;
        count++;
    } while (take(p, ","));
    check_constraints(db, table);
    returning(p, s, head);
    snprintf(db->tag, sizeof db->tag, "INSERT 0 %zu", count);
}

static void modify(Parser *p, bool update) {
    DB *db = p->db;
    if (!update)
        need(p, "from");
    const char *name = identifier(p);
    Scope scope = {.n = 1};
    Source *src = &scope.sources[0];
    src->alias = name;
    src->table = lookup(db, name);
    Table *t = &src->table;
    Schema *s = &t->schema;
    Expr *set[MAX_COLS] = {0};
    if (update) {
        need(p, "set");
        do {
            int j = field(db, s, identifier(p));
            if (set[j])
                fail(db, "column assigned twice");
            need(p, "=");
            set[j] = expression(p, 1);
            parameter_type(db, set[j], s->cols[j].type);
            Type type = bind_expr(db, &scope, set[j]);
            if (type && type != s->cols[j].type && !(type == INTEGER && s->cols[j].type == REAL))
                fail(db, "type mismatch for %s", s->cols[j].name);
        } while (take(p, ","));
    }
    Expr *where = take(p, "where") ? expression(p, 1) : NULL;
    predicate(db, &scope, where);
    // Collect targets before changing slots. Each expression sees the old row.
    prepare_indexes(db, t);
    bool inplace = update;
    if (db->write_table && db->write_table != t->id)
        db->row_merge = false;
    db->write_table = t->id;
    for (unsigned i = 0; i < s->count; i++)
        if (set[i] && (s->cols[i].ref_table || (s->primary & (1u << i))))
            db->row_merge = false;
    for (unsigned i = 0; i < s->count; i++) {
        IndexKey key = s->keys[i];
        for (unsigned k = 0; k < key.n; k++)
            if (set[key.fields[k]])
                inplace = false;
    }
    Scan scan = {.table = t};
    plan_scan(db, &scan, where);
    Tid tid;
    Value row[MAX_COLS];
    Change *head = NULL, **tail = &head;
    size_t count = 0;
    while (scan_next(db, &scan, row, &tid)) {
        if (!matches(db, where, row))
            continue;
        Change *c = reserve(db, sizeof *c + s->count * sizeof(Value));
        c->tid = tid;
        *tail = c;
        tail = &c->next;
        if (!update)
            memcpy(c->values, row, s->count * sizeof(Value));
        else
            for (unsigned i = 0; i < s->count; i++)
                c->values[i] = set[i] ? evaluate(db, set[i], row) : row[i];
        count++;
    }
    for (Change *c = head; c; c = c->next) {
        if (inplace && overwrite_row(db, t, c->tid, c->values)) {
            c->tid.page = 0;
            continue;
        }
        db->row_merge = false;
        fetch_row(db, t, c->tid, row);
        index_change(db, t, row, c->tid, false);
        remove_row(db, c->tid);
    }
    if (update)
        for (Change *c = head; c; c = c->next)
            if (c->tid.page)
                insert_row(db, t, c->values);
    if (count)
        check_constraints(db, *t);
    returning(p, s, head);
    snprintf(db->tag, sizeof db->tag, "%s %zu", update ? "UPDATE" : "DELETE", count);
}

static void show(Parser *p) {
    DB *db = p->db;
    need(p, "tables");
    finish(p);
    const char *names[] = {"table_name"};
    Type types[] = {TEXT};
    Output *o = &db->output;
    o->columns(o->context, 1, names, types);
    Catalog cat = {0};
    if (db->store.count)
        cat = read_page(db, 0)->catalog;
    if (cat.count > MAX_TABLES)
        fail(db, "invalid catalog");
    for (unsigned i = 0; i < cat.count; i++) {
        Table table = table_at(db, cat.tables[i]);
        Value v = {.type = TEXT, .text = table.schema.name};
        o->row(o->context, 1, &v);
    }
    strcpy(db->tag, "SHOW");
}

static void execute(Parser *p) {
    DB *db = p->db;
    advance(p);
    if (p->kind == END || take(p, ";")) {
        finish(p);
        return;
    }
    bool rollback = take(p, "rollback");
    if (rollback && take(p, "to")) {
        take(p, "savepoint");
        const char *name = identifier(p);
        finish(p);
        unwind(db, name, true);
        strcpy(db->tag, "ROLLBACK");
        return;
    }
    if (rollback || take(p, "commit")) {
        finish(p);
        if (!db->transaction)
            fail(db, "no active transaction");
        clear_marks(db);
        if (rollback || db->failed) {
            discard(db);
            strcpy(db->tag, "ROLLBACK");
        } else {
            commit(db);
            strcpy(db->tag, "COMMIT");
        }
        db->row_merge = db->failed = db->transaction = false;
        return;
    }
    if (db->failed)
        fail(db, "transaction aborted, issue ROLLBACK");
    if (!db->transaction)
        refresh(db);
    if (take(p, "begin")) {
        take(p, "transaction");
        bool repeatable = false;
        if (take(p, "isolation")) {
            need(p, "level");
            if (take(p, "repeatable")) {
                need(p, "read");
                repeatable = true;
            } else
                need(p, "serializable");
        }
        finish(p);
        if (db->transaction)
            fail(db, "transaction already open");
        db->transaction = true;
        db->row_merge = repeatable;
        db->write_table = 0;
        strcpy(db->tag, "BEGIN");
        return;
    }
    bool mark = take(p, "savepoint");
    if (mark || take(p, "release")) {
        if (!db->transaction)
            fail(db, "no active transaction");
        if (!mark)
            take(p, "savepoint");
        const char *name = identifier(p);
        finish(p);
        if (mark)
            savepoint(db, name);
        else
            unwind(db, name, false);
        strcpy(db->tag, mark ? "SAVEPOINT" : "RELEASE");
        return;
    }
    if (strcmp(p->token, "select") && strcmp(p->token, "show") && strcmp(p->token, "explain")) {
        if (strcmp(p->token, "update"))
            db->row_merge = false;
        if (db->readonly)
            fail(db, "read-only role");
    }
    if (take(p, "analyze"))
        analyze_table(p);
    else if (take(p, "alter"))
        alter(p);
    else if (take(p, "create"))
        create(p);
    else if (take(p, "drop")) {
        if (take(p, "index")) {
            const char *name = identifier(p);
            finish(p);
            define_index(db, name, NULL, (IndexKey){0});
            strcpy(db->tag, "DROP INDEX");
        } else {
            need(p, "table");
            Table t = lookup(db, identifier(p));
            finish(p);
            drop_table(db, t);
            strcpy(db->tag, "DROP TABLE");
        }
    } else if (take(p, "insert"))
        insert(p);
    else if (take(p, "update"))
        modify(p, true);
    else if (take(p, "delete"))
        modify(p, false);
    else if (take(p, "show"))
        show(p);
    else if (take(p, "select"))
        query(p, false);
    else if (take(p, "explain")) {
        bool run = take(p, "analyze");
        need(p, "select");
        query(p, run ? 2 : 1);
    } else
        fail(db, "unsupported statement near '%s'", p->token);
    if (!db->transaction)
        commit(db);
}

bool sql(DB *db, const char *source) {
    db->tag[0] = 0;
    db->error[0] = 0;
    if (setjmp(db->recover)) {
        discard(db);
        db->failed = db->transaction;
        release_all(db);
        return false;
    }
    Parser p = {.db = db, .input = source};
    execute(&p);
    release_all(db);
    return true;
}
