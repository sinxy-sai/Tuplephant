#define _GNU_SOURCE
#include "parser.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MAX_KEYS 8
#define GROUP_BUCKETS 1024
typedef enum { PLAIN, COUNT, SUM, AVG, MINIMUM, MAXIMUM } Aggregate;
typedef struct {
    Expr *expr;
    Aggregate agg;
} Target;
typedef struct {
    int output;
    Expr *extra;
    bool desc;
} SortKey;

typedef struct {
    Expr *on, *probe;
    Op op;
    int column;
    uint32_t root;
    bool outer;
} Access;

typedef struct Result {
    struct Result *next;
    Value *group;
    size_t *counts;
    Value data[]; // projected values, followed by sort keys
} Result;

typedef struct {
    Scope scope;
    Access path[MAX_SOURCES];
    Target targets[MAX_FIELDS];
    const char *names[MAX_FIELDS];
    Type types[MAX_FIELDS];
    Expr *where, *group[MAX_KEYS];
    SortKey order[MAX_KEYS];
    int n, ngroup, norder;
    bool aggregate, distinct;
    int64_t limit, offset;
    Value row[MAX_FIELDS];
    Result *buckets[GROUP_BUCKETS];
    Result **results;
    size_t count, capacity;
} Query;

static Aggregate aggregate(Parser *p) {
    if (p->kind != WORD)
        return PLAIN;
    Parser look = *p;
    const char *name = look.token;
    advance(&look);
    if (!take(&look, "("))
        return PLAIN;
    const char *functions[] = {"", "count", "sum", "avg", "min", "max"};
    for (int i = COUNT; i <= MAXIMUM; i++) {
        if (!strcmp(name, functions[i])) {
            *p = look;
            return (Aggregate)i;
        }
    }
    return PLAIN;
}

static void add_source(Parser *p, Query *q, bool outer) {
    DB *db = p->db;
    Scope *scope = &q->scope;
    int n = scope->n;
    if (n == MAX_SOURCES)
        fail(db, "too many tables in join");
    Source *src = &scope->sources[n];
    src->alias = identifier(p);
    src->table = lookup(db, src->alias);
    if (take(p, "as"))
        src->alias = identifier(p);
    else if (p->kind == WORD) {
        const char *keywords[] = {"on",    "left",   "inner", "join",  "where",
                                  "limit", "offset", "order", "group", NULL};
        bool reserved = false;
        for (int i = 0; keywords[i]; i++)
            if (!strcmp(p->token, keywords[i]))
                reserved = true;
        if (!reserved)
            src->alias = identifier(p);
    }
    for (int i = 0; i < n; i++)
        if (!strcmp(scope->sources[i].alias, src->alias))
            fail(db, "duplicate table alias");
    src->offset = scope->fields;
    scope->fields += src->table.schema.count;
    if (scope->fields > MAX_FIELDS)
        fail(db, "too many joined columns");
    scope->n++;
    if (n) {
        need(p, "on");
        q->path[n].outer = outer;
        q->path[n].on = expression(p, 1);
        predicate(db, scope, q->path[n].on);
    }
}

static bool grouped(Query *q, Expr *e) {
    if (!e)
        return true;
    for (Expr *x = e->extra; x; x = x->next)
        if (!grouped(q, x))
            return false;
    if (e->op != FIELD)
        return grouped(q, e->left) && grouped(q, e->right);
    for (int j = 0; j < q->ngroup; j++)
        if (e->index == q->group[j]->index)
            return true;
    return false;
}

static void parse_order(Parser *p, Query *q) {
    need(p, "by");
    do {
        if (q->norder == MAX_KEYS)
            fail(p->db, "too many sort keys");
        SortKey *key = &q->order[q->norder++];
        key->output = -1;
        Expr *e = expression(p, 1);
        if (e->op == FIELD && !e->qualifier) {
            for (int i = 0; i < q->n; i++)
                if (!strcmp(e->name, q->names[i])) {
                    if (key->output >= 0)
                        fail(p->db, "ambiguous ORDER BY column");
                    key->output = i;
                }
        }
        if (e->op == LITERAL && e->literal.type == INTEGER) {
            if (e->literal.number < 1 || e->literal.number > q->n)
                fail(p->db, "invalid ORDER BY position");
            key->output = e->literal.number - 1;
        }
        if (key->output < 0) {
            if (q->distinct)
                fail(p->db, "ORDER BY must use a projected field with DISTINCT");
            bind_expr(p->db, &q->scope, e);
            if (q->aggregate && !grouped(q, e))
                fail(p->db, "ungrouped sort key");
            key->extra = e;
        }
        key->desc = take(p, "desc");
        if (!key->desc)
            take(p, "asc");
    } while (take(p, ","));
}

static void parse_query(Parser *p, Query *q) {
    DB *db = p->db;
    q->distinct = take(p, "distinct");
    bool all = take(p, "*");
    if (!all)
        do {
            int i = q->n++;
            if (i == MAX_FIELDS)
                fail(db, "too many fields");
            Target *t = &q->targets[i];
            q->names[i] = p->token;
            t->agg = aggregate(p);
            if (t->agg) {
                q->aggregate = true;
                if (t->agg != COUNT || !take(p, "*"))
                    t->expr = expression(p, 1);
                need(p, ")");
            } else {
                t->expr = expression(p, 1);
                q->names[i] = t->expr->name ? t->expr->name : "?column?";
            }
            if (take(p, "as"))
                q->names[i] = identifier(p);
        } while (take(p, ","));
    if (take(p, "from")) {
        add_source(p, q, false);
        for (;;) {
            bool left = take(p, "left");
            if (left)
                take(p, "outer");
            if (left || take(p, "inner"))
                need(p, "join");
            else if (!take(p, "join"))
                break;
            add_source(p, q, left);
        }
    }
    if (all) {
        if (!q->scope.n)
            fail(db, "expected table after SELECT *");
        for (int i = 0; i < q->scope.n; i++) {
            Source *src = &q->scope.sources[i];
            for (unsigned j = 0; j < src->table.schema.count; j++) {
                Expr *e = reserve(db, sizeof *e);
                e->op = FIELD;
                e->qualifier = src->alias;
                e->name = src->table.schema.cols[j].name;
                q->names[q->n] = e->name;
                q->targets[q->n++].expr = e;
            }
        }
    }
    if (take(p, "where"))
        q->where = expression(p, 1);
    predicate(db, &q->scope, q->where);
    if (take(p, "group")) {
        need(p, "by");
        q->aggregate = true;
        do {
            if (q->ngroup == MAX_KEYS)
                fail(db, "too many grouping keys");
            Expr *e = expression(p, 1);
            if (e->op != FIELD)
                fail(db, "expected grouping column");
            bind_expr(db, &q->scope, e);
            q->group[q->ngroup++] = e;
        } while (take(p, ","));
    }
    for (int i = 0; i < q->n; i++) {
        Target *t = &q->targets[i];
        Type type = bind_expr(db, &q->scope, t->expr);
        if ((t->agg == SUM || t->agg == AVG) && type && type != INTEGER && type != REAL)
            fail(db, "aggregate requires numbers");
        if (!t->agg && q->aggregate && !grouped(q, t->expr))
            fail(db, "ungrouped output column");
        q->types[i] = t->agg == COUNT ? INTEGER : t->agg == AVG ? REAL : type;
    }
    if (take(p, "order"))
        parse_order(p, q);
    q->limit = take(p, "limit") ? positive(p) : INT64_MAX;
    if (take(p, "offset"))
        q->offset = positive(p);
    if (!p->depth)
        finish(p);
}

// Match a conjunct of the form indexed_key OP literal/outer_column.
// Always recheck the original predicate, including its NULL semantics.
static void plan(Query *q, int level, Expr *condition) {
    Access *path = &q->path[level];
    Source *src = &q->scope.sources[level];
    if (!condition || path->root)
        return;
    if (condition->op == AND) {
        plan(q, level, condition->left);
        plan(q, level, condition->right);
        return;
    }
    if (condition->op < EQ || condition->op > LE || condition->op == NE)
        return;
    for (int side = 0; side < 2; side++) {
        Expr *key = side ? condition->right : condition->left;
        Expr *probe = side ? condition->left : condition->right;
        if (key->op != FIELD || key->index < src->offset ||
            key->index >= src->offset + (int)src->table.schema.count)
            continue;
        if (probe->op != LITERAL && !(probe->op == FIELD && probe->index < src->offset))
            continue;
        int column = key->index - src->offset;
        uint32_t root = src->table.schema.indexes[column];
        if (!root)
            continue;
        Op reverse[] = {EQ, NE, LT, LE, GT, GE};
        path->root = root;
        path->probe = probe;
        path->op = side ? reverse[condition->op - EQ] : condition->op;
        path->column = column;
        return;
    }
}

static unsigned bound(DB *db, Table *t, Access *path, Value key, unsigned size, bool upper) {
    unsigned lo = 0, hi = size;
    Value row[MAX_COLS];
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        index_fetch(db, t, path->root, mid, row);
        int cmp = compare(row[path->column], key);
        if (cmp < 0 || (upper && cmp == 0))
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static Result *append(DB *db, Query *q) {
    if (q->count == q->capacity) {
        q->capacity = q->capacity ? 2 * q->capacity : 64;
        Result **tmp = reserve(db, q->capacity * sizeof(Result *));
        if (q->count)
            memcpy(tmp, q->results, q->count * sizeof(Result *));
        q->results = tmp;
    }
    Result *r = reserve(db, sizeof *r + (q->n + q->norder) * sizeof(Value));
    q->results[q->count++] = r;
    return r;
}

static Result *group(DB *db, Query *q) {
    unsigned hash = 0;
    Value keys[MAX_KEYS];
    for (int i = 0; i < q->ngroup; i++) {
        Value v = keys[i] = q->row[q->group[i]->index];
        hash = hash_value(hash, v);
    }
    Result **bucket = &q->buckets[hash % GROUP_BUCKETS];
    for (Result *r = *bucket; r; r = r->next) {
        int i = 0;
        while (i < q->ngroup && !compare(r->group[i], keys[i]))
            i++;
        if (i == q->ngroup)
            return r;
    }
    Result *r = append(db, q);
    r->counts = reserve(db, q->n * sizeof(size_t));
    r->group = memcpy(reserve(db, q->ngroup * sizeof(Value)), keys, q->ngroup * sizeof(Value));
    r->next = *bucket;
    *bucket = r;
    for (int i = 0; i < q->n; i++)
        if (q->targets[i].agg == COUNT)
            r->data[i].type = INTEGER;
    return r;
}

static void project(DB *db, Query *q, bool empty) {
    Result *r = q->aggregate ? group(db, q) : append(db, q);
    for (int i = 0; i < q->n; i++) {
        Target *t = &q->targets[i];
        if (empty && t->agg)
            continue;
        Value v = evaluate(db, t->expr, q->row);
        Value *dest = &r->data[i];
        if (!t->agg)
            *dest = v;
        else if (t->agg == COUNT)
            dest->number += !t->expr || v.type != NIL;
        else if (v.type) {
            if (t->agg == AVG || (t->agg == SUM && v.type == REAL)) {
                long double x = v.type == REAL ? (long double)v.real : (long double)v.number;
                long double y = dest->type ? dest->real : 0;
                dest->type = REAL;
                dest->real = t->agg == SUM ? y + x : y + (x - y) / ++r->counts[i];
                if (!isfinite(dest->real))
                    fail(db, "aggregate overflow");
            } else if (!dest->type)
                *dest = v;
            else if (t->agg == SUM) {
                if (__builtin_add_overflow(dest->number, v.number, &dest->number))
                    fail(db, "SUM overflow");
            } else if (t->agg == MINIMUM ? compare(v, *dest) < 0 : compare(v, *dest) > 0)
                *dest = v;
        }
    }
    for (int i = 0; i < q->norder; i++) {
        SortKey k = q->order[i];
        r->data[q->n + i] = k.extra ? evaluate(db, k.extra, q->row) : r->data[k.output];
    }
}

static void range(DB *db, Scan *scan, Access *path, Value *row) {
    Table *t = scan->table;
    unsigned from = 0, to = 0;
    if (path->root) {
        Value key = evaluate(db, path->probe, row);
        if (key.type) {
            to = read_page(db, path->root)->directory.count;
            if (path->op == EQ || path->op == GT || path->op == GE)
                from = bound(db, t, path, key, to, path->op == GT);
            if (path->op == EQ || path->op == LT || path->op == LE)
                to = bound(db, t, path, key, to, path->op != LT);
        }
    }
    scan->root = path->root;
    scan->from = from;
    scan->to = to;
}
void plan_scan(DB *db, Scan *scan, Expr *where) {
    Query *q = reserve(db, sizeof *q);
    q->scope.sources[0].table = *scan->table;
    plan(q, 0, where);
    range(db, scan, &q->path[0], NULL);
}

static bool enough(Query *q) {
    return !q->distinct && !q->norder && !q->aggregate &&
           q->count >= (uint64_t)q->offset + (uint64_t)q->limit;
}
static void join(DB *db, Query *q, int level) {
    if (enough(q))
        return;
    if (level == q->scope.n) {
        if (matches(db, q->where, q->row))
            project(db, q, false);
        return;
    }
    Source *src = &q->scope.sources[level];
    Table *t = &src->table;
    Access *path = &q->path[level];
    Value *row = q->row + src->offset;
    Scan scan = {.table = t};
    range(db, &scan, path, q->row);
    Tid tid;
    bool found = false;
    while (!enough(q) && scan_next(db, &scan, row, &tid)) {
        if (!matches(db, path->on, q->row))
            continue;
        found = true;
        join(db, q, level + 1);
    }
    if (path->outer && !found) {
        memset(row, 0, t->schema.count * sizeof(Value));
        join(db, q, level + 1);
    }
}
static int sort_results(const void *a, const void *b, void *ctx) {
    Query *q = ctx;
    const Result *left = *(Result *const *)a, *right = *(Result *const *)b;
    for (int i = 0; i < q->norder; i++) {
        int j = q->n + i;
        Value x = left->data[j], y = right->data[j];
        int cmp = q->order[i].desc ? compare(y, x) : compare(x, y);
        if (cmp)
            return cmp;
    }
    return 0;
}

static void distinct(Query *q) {
    // Aggregate groups are complete. Reuse their chains to deduplicate
    // projected rows, treating two NULL values as equal for this purpose.
    memset(q->buckets, 0, sizeof q->buckets);
    size_t count = 0;
    for (size_t i = 0; i < q->count; i++) {
        Result *r = q->results[i];
        unsigned hash = 0;
        for (int j = 0; j < q->n; j++)
            hash = hash_value(hash, r->data[j]);
        Result **bucket = &q->buckets[hash % GROUP_BUCKETS];
        Result *other = *bucket;
        for (; other; other = other->next) {
            int j = 0;
            while (j < q->n && !compare(r->data[j], other->data[j]))
                j++;
            if (j == q->n)
                break;
        }
        if (!other) {
            q->results[count++] = r;
            r->next = *bucket;
            *bucket = r;
        }
    }
    q->count = count;
}

static void explain_plan(DB *db, Query *q) {
    const char *name = "QUERY PLAN";
    Type type = TEXT;
    Output o = db->output;
    o.columns(o.context, 1, &name, &type);
    char line[200];
    Value v = {.type = TEXT, .text = line};
    for (int i = 0; i < q->scope.n; i++) {
        Source *src = &q->scope.sources[i];
        Access *path = &q->path[i];
        const char *join = i ? (path->outer ? "Left Nested Loop -> " : "Nested Loop -> ") : "";
        if (path->root) {
            Column *c = &src->table.schema.cols[path->column];
            snprintf(line, sizeof line, "%sIndex Scan on %s.%s using %s", join, src->alias, c->name,
                     c->index[0] ? c->index : "unique key");
        } else
            snprintf(line, sizeof line, "%sSeq Scan on %s", join, src->alias);
        o.row(o.context, 1, &v);
    }
    const char *steps[] = {
        q->scope.n ? NULL : "Result",      q->where ? "Filter" : NULL,
        q->aggregate ? "Aggregate" : NULL, q->distinct ? "Distinct" : NULL,
        q->norder ? "Sort" : NULL,         q->limit < INT64_MAX ? "Limit" : NULL};
    for (unsigned i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        if (!steps[i])
            continue;
        v.text = steps[i];
        o.row(o.context, 1, &v);
    }
    strcpy(db->tag, "EXPLAIN");
}

static void select_rows(Parser *p, bool explain, Expr *list) {
    DB *db = p->db;
    Query *q = reserve(db, sizeof *q);
    parse_query(p, q);
    for (int i = 0; i < q->scope.n; i++)
        plan(q, i, i ? q->path[i].on : q->where);
    if (explain) {
        explain_plan(db, q);
        return;
    }
    if (q->limit) {
        join(db, q, 0);
        if (!q->count && q->aggregate && !q->ngroup)
            project(db, q, true);
        if (q->distinct)
            distinct(q);
        if (q->norder && q->count)
            qsort_r(q->results, q->count, sizeof(Result *), sort_results, q);
    }
    if (list) {
        if (q->n != 1)
            fail(db, "IN subquery must return one column");
        list->element = q->types[0];
        size_t n = 0;
        for (size_t i = q->offset; i < q->count && n < (uint64_t)q->limit; i++, n++) {
            Expr *x = reserve(db, sizeof *x);
            x->literal = q->results[i]->data[0];
            x->next = list->extra;
            list->extra = x;
        }
        return;
    }
    Output o = db->output;
    o.columns(o.context, q->n, q->names, q->types);
    size_t n = 0;
    for (size_t i = q->offset; i < q->count && n < (uint64_t)q->limit; i++, n++)
        o.row(o.context, q->n, q->results[i]->data);
    snprintf(db->tag, sizeof db->tag, "SELECT %zu", n);
}

void query(Parser *p, bool explain) {
    select_rows(p, explain, NULL);
}
void subquery(Parser *p, Expr *list) {
    select_rows(p, false, list);
}
