#include "parser.h"
#include <string.h>

void query(Parser *p) {
    DB *db = p->db;
    Scope scope = {0};
    Expr *fields[MAX_FIELDS] = {0};
    Type types[MAX_FIELDS];
    const char *names[MAX_FIELDS];
    int n = 0;
    bool all = take(p, "*");
    if (!all) {
        do {
            if (n == MAX_FIELDS)
                fail(db, "too many fields");
            fields[n] = expression(p, 1);
            names[n] = take(p, "as") ? identifier(p) : fields[n]->name;
            if (!names[n])
                names[n] = "?column?";
            n++;
        } while (take(p, ","));
    }
    Source *src = &scope.sources[0];
    if (take(p, "from")) {
        src->alias = identifier(p);
        src->table = lookup(db, src->alias);
        scope.n = 1;
        if (take(p, "as"))
            src->alias = identifier(p);
    }
    if (all) {
        if (!scope.n)
            fail(db, "expected table after SELECT *");
        n = src->table.schema.count;
        for (int i = 0; i < n; i++) {
            Column *c = &src->table.schema.cols[i];
            names[i] = c->name;
            types[i] = c->type;
        }
    } else
        for (int i = 0; i < n; i++)
            types[i] = bind_expr(db, &scope, fields[i]);
    Expr *where = take(p, "where") ? expression(p, 1) : NULL;
    predicate(db, &scope, where);
    int64_t limit = take(p, "limit") ? positive(p) : INT64_MAX;
    finish(p);
    Output *out = &db->output;
    out->columns(out->context, n, names, types);
    Scan scan = {.table = &src->table};
    Tid tid;
    Value row[MAX_COLS], result[MAX_FIELDS];
    size_t count = 0;
    while (limit && (!scope.n || scan_next(db, &scan, row, &tid))) {
        if (matches(db, where, row)) {
            for (int j = 0; j < n; j++)
                result[j] = all ? row[j] : evaluate(db, fields[j], row);
            out->row(out->context, n, result);
            count++;
            limit--;
        }
        if (!scope.n)
            break;
    }
    snprintf(db->tag, sizeof db->tag, "SELECT %zu", count);
}
