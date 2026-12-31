#include "parser.h"
#include <string.h>
volatile sig_atomic_t cancelled;
void check_cancel(DB *db) {
    if (cancelled)
        fail(db, "query cancelled by client");
}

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
    Version version;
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
    if (!db->describing)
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
            if (!db->describing)
                row[columns[i]] = evaluate(db, e, NULL);
        }
        need(p, ")");
        if (db->describing)
            continue;
        insert_row(db, &table, row);
        Change *c = reserve(db, sizeof *c + s->count * sizeof(Value));
        memcpy(c->values, row, s->count * sizeof(Value));
        *tail = c;
        tail = &c->next;
        count++;
    } while (take(p, ","));
    if (!db->describing)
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
    if (db->describing) {
        returning(p, s, NULL);
        return;
    }
    // Collect targets before changing slots. Each expression sees the old row.
    prepare_indexes(db, t);
    bool inplace = update;
    LockMode mode = update ? NO_KEY_UPDATE : ROW_UPDATE;
    for (unsigned i = 0; i < s->count; i++) {
        if (set[i] && (s->cols[i].unique || (s->primary & (1u << i))))
            mode = ROW_UPDATE;
        IndexKey key = s->keys[i];
        for (unsigned k = 0; k < key.n; k++)
            if (set[key.fields[k]]) {
                inplace = false;
                if (key.unique)
                    mode = ROW_UPDATE;
            }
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
        row_lock(db, tid, mode, WAIT);
        c->tid = tid;
        *tail = c;
        tail = &c->next;
        memcpy(c->values, row, s->count * sizeof(Value));
        count++;
    }
    const off_t *latest = count ? recheck_locks(db, false) : NULL;
    if (latest)
        for (Change *c = head; c; c = c->next)
            validate_target(db, latest, c->tid);
    // Evaluate assignments only after validation. A waiter can have read
    // stale values that would raise an error on the discarded attempt.
    if (update)
        for (Change *c = head; c; c = c->next) {
            c->version = next_version(db, c->tid);
            memcpy(row, c->values, s->count * sizeof(Value));
            for (unsigned i = 0; i < s->count; i++)
                if (set[i])
                    c->values[i] = evaluate(db, set[i], row);
        }
    for (Change *c = head; c; c = c->next) {
        if (inplace && overwrite_row(db, t, c->tid, c->values, c->version)) {
            c->tid.page = 0;
            continue;
        }
        fetch_row(db, t, c->tid, row);
        index_change(db, t, row, c->tid, false);
        remove_row(db, t, c->tid);
    }
    if (update)
        for (Change *c = head; c; c = c->next)
            if (c->tid.page)
                insert_version(db, t, c->values, c->version);
    if (count)
        check_constraints(db, *t);
    returning(p, s, head);
    snprintf(db->tag, sizeof db->tag, "%s %zu", update ? "UPDATE" : "DELETE", count);
}

// Describe must neither evaluate expressions nor acquire locks or mutate
// data. Use the SQL binder to resolve parameter types and result schemas.
static void describe_command(Parser *p) {
    advance(p);
    p->db->tx_control = !strcmp(p->token, "start") || !strcmp(p->token, "begin") ||
                        !strcmp(p->token, "commit") || !strcmp(p->token, "rollback") ||
                        !strcmp(p->token, "savepoint") || !strcmp(p->token, "release");
    if (take(p, "select"))
        query(p, false);
    else if (take(p, "explain")) {
        take(p, "analyze");
        need(p, "select");
        query(p, true);
    } else if (take(p, "insert"))
        insert(p);
    else if (take(p, "update"))
        modify(p, true);
    else if (take(p, "delete"))
        modify(p, false);
    else if (take(p, "copy"))
        copy_command(p);
    else if (take(p, "describe"))
        describe_table(p);
    else if (take(p, "show"))
        show_catalog(p);
    else {
        const char *commands[] = {"start", "create", "alter",    "drop",      "analyze", "set",
                                  "begin", "commit", "rollback", "savepoint", "release", NULL};
        bool valid = p->kind == END || !strcmp(p->token, ";");
        for (int i = 0; commands[i]; i++)
            if (!strcmp(p->token, commands[i]))
                valid = true;
        if (!valid)
            fail(p->db, "unsupported statement near '%s'", p->token);
        while (p->kind != END && (p->kind != SYMBOL || strcmp(p->token, ";")))
            advance(p);
        finish(p);
    }
}
bool describe_sql(DB *db, const char *source) {
    db->describing = true;
    db->error[0] = 0;
    if (setjmp(db->recover)) {
        db->describing = false;
        release_all(db);
        return false;
    }
    if (!db->transaction)
        refresh(db);
    Parser p = {.db = db, .input = source};
    describe_command(&p);
    release_all(db);
    db->describing = false;
    return true;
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
        db->ddl = db->failed = db->transaction = false;
        db->tx_readonly = false;
        db->isolation = SERIALIZABLE;
        return;
    }
    if (db->failed)
        fail(db, "transaction aborted, issue ROLLBACK");
    if (!db->transaction) {
        db->ddl = false;
        refresh(db);
    } else if (db->isolation == READ_COMMITTED)
        refresh_statement(db);
    bool start = take(p, "start");
    if (start || take(p, "begin")) {
        if (start)
            need(p, "transaction");
        else
            take(p, "transaction");
        Isolation level = SERIALIZABLE;
        if (take(p, "isolation")) {
            need(p, "level");
            if (take(p, "repeatable")) {
                need(p, "read");
                level = REPEATABLE_READ;
            } else if (take(p, "read")) {
                if (!take(p, "committed"))
                    need(p, "uncommitted");
                level = READ_COMMITTED;
            } else
                need(p, "serializable");
        }
        bool read_only = false;
        if (take(p, "read")) {
            read_only = take(p, "only");
            if (!read_only)
                need(p, "write");
        }
        finish(p);
        if (db->transaction)
            fail(db, "transaction already open");
        db->tx_readonly = read_only;
        db->transaction = true;
        db->isolation = level;
        strcpy(db->tag, "BEGIN");
        return;
    }
    if (take(p, "set")) {
        const char *name = identifier(p);
        if (!take(p, "="))
            need(p, "to");
        const char *value = p->token;
        if (!strcmp(name, "lock_timeout")) {
            int64_t ms = positive(p);
            if (ms > 3600000)
                fail(db, "invalid lock timeout");
            finish(p);
            db->lock_timeout = ms;
        } else {
            if (p->kind != WORD && p->kind != STRING)
                fail(db, "expected setting value");
            advance(p);
            finish(p);
            if (!strcmp(name, "application_name"))
                snprintf(db->application, sizeof db->application, "%.63s", value);
            else if (!((!strcmp(name, "client_encoding") &&
                        (!strcasecmp(value, "UTF8") || !strcasecmp(value, "UTF-8"))) ||
                       (!strcmp(name, "standard_conforming_strings") && !strcasecmp(value, "on")) ||
                       (!strcmp(name, "timezone") && !strcasecmp(value, "UTC"))))
                fail(db, "unsupported session setting");
        }
        strcpy(db->tag, "SET");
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
    if (strcmp(p->token, "copy") && strcmp(p->token, "describe") && strcmp(p->token, "select") &&
        strcmp(p->token, "show") && strcmp(p->token, "explain")) {
        if (db->readonly || db->tx_readonly)
            fail(db, "read-only role");
    }
    bool ddl = !strcmp(p->token, "create") || !strcmp(p->token, "drop") ||
               !strcmp(p->token, "alter") || !strcmp(p->token, "analyze");
    if (ddl || !strcmp(p->token, "insert") || !strcmp(p->token, "update") ||
        !strcmp(p->token, "delete"))
        schema_lock(db, ddl, WAIT);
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
        show_catalog(p);
    else if (take(p, "copy"))
        copy_command(p);
    else if (take(p, "describe"))
        describe_table(p);
    else if (take(p, "select"))
        query(p, false);
    else if (take(p, "explain")) {
        bool run = take(p, "analyze");
        need(p, "select");
        query(p, run ? 2 : 1);
    } else
        fail(db, "unsupported statement near '%s'", p->token);
    if (ddl) {
        db->ddl = true;
        edit_page(db, 0)->catalog.ddl_epoch++;
    }
    if (!db->transaction)
        commit(db);
}

const char *sqlstate(const DB *db) {
    const char *msg = db->error;
    if (strstr(msg, "invalid COPY"))
        return "22P04";
    if (strstr(msg, "query cancelled"))
        return "57014";
    if (strstr(msg, "serialization conflict"))
        return "40001";
    if (strstr(msg, "deadlock detected"))
        return "40P01";
    if (strstr(msg, "lock timeout") || strstr(msg, "lock not available"))
        return "55P03";
    if (strstr(msg, "read-only"))
        return "25006";
    if (strstr(msg, "duplicate key"))
        return "23505";
    if (strstr(msg, "foreign key violation"))
        return "23503";
    if (strstr(msg, "null value in column"))
        return "23502";
    if (strstr(msg, "unknown table"))
        return "42P01";
    if (strstr(msg, "unknown column"))
        return "42703";
    if (strstr(msg, "division by zero"))
        return "22012";
    if (strstr(msg, "transaction aborted"))
        return "25P02";
    if (strstr(msg, "expected") || strstr(msg, "unsupported statement"))
        return "42601";
    return "XX000";
}
bool sql(DB *db, const char *source) {
    cancelled = 0;
    unsigned held = db->held;
    for (volatile int attempt = 0;; attempt++) {
        db->retry = false;
        db->tag[0] = db->error[0] = 0;
        if (setjmp(db->recover)) {
            release_all(db);
            if (db->retry && attempt < 16) {
                retry_locks(db, held);
                if (!db->transaction)
                    discard(db);
                continue;
            }
            discard(db);
            unlock_to(db, saved_locks(db));
            db->failed = db->transaction;
            return false;
        }
        Parser p = {.db = db, .input = source};
        execute(&p);
        if (!db->transaction)
            unlock_to(db, 0);
        else if (attempt)
            finish_retry(db, held);
        release_all(db);
        return true;
    }
}
