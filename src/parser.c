#include "parser.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void advance(Parser *p) {
    const unsigned char *s = (const unsigned char *)p->input;
    for (;;) {
        while (isspace(*s))
            s++;
        if (s[0] != '-' || s[1] != '-')
            break;
        while (*s && *s != '\n')
            s++;
    }
    const unsigned char *begin = s;
    if (!*s)
        p->kind = END;
    else if (*s == '\'') {
        p->kind = STRING;
        s++;
        while (*s) {
            if (*s++ == '\'') {
                if (*s != '\'') {
                    p->token = reserve(p->db, s - begin);
                    char *out = p->token;
                    for (const unsigned char *t = begin + 1; t < s - 1; t++) {
                        *out++ = *t;
                        if (*t == '\'')
                            t++;
                    }
                    p->input = (const char *)s;
                    return;
                }
                s++;
            }
        }
        fail(p->db, "unterminated string");
    } else if (isalpha(*s) || *s == '_') {
        p->kind = WORD;
        while (isalnum(*s) || *s == '_')
            s++;
    } else if (isdigit(*s)) {
        p->kind = NUMBER;
        while (isdigit(*s))
            s++;
        if (*s == '.' && isdigit(s[1])) {
            s++;
            while (isdigit(*s))
                s++;
        }
        if (*s == 'e' || *s == 'E') {
            s++;
            if (*s == '-' || *s == '+')
                s++;
            if (!isdigit(*s))
                fail(p->db, "invalid exponent");
            while (isdigit(*s))
                s++;
        }
    } else {
        p->kind = SYMBOL;
        s++;
        if ((strchr("<>!", *begin) && *s == '=') || (*begin == '<' && *s == '>'))
            s++;
    }
    p->token = reserve(p->db, s - begin + 1);
    for (size_t i = 0; i < (size_t)(s - begin); i++)
        p->token[i] = tolower(begin[i]);
    p->input = (const char *)s;
}
bool take(Parser *p, const char *s) {
    if (p->kind == STRING || strcmp(p->token, s))
        return false;
    advance(p);
    return true;
}
void need(Parser *p, const char *s) {
    if (!take(p, s))
        fail(p->db, "expected %s near '%s'", s, p->token);
}
void finish(Parser *p) {
    take(p, ";");
    if (p->kind != END)
        fail(p->db, "unexpected token '%s'", p->token);
}
const char *identifier(Parser *p) {
    if (p->kind != WORD || strlen(p->token) >= NAME_LEN)
        fail(p->db, "expected identifier (max 31 bytes)");
    char *name = p->token;
    advance(p);
    return name;
}
static int64_t integer(Parser *p, bool negative) {
    if (p->kind != NUMBER || strpbrk(p->token, ".e"))
        fail(p->db, "expected integer");
    errno = 0;
    uint64_t value = strtoull(p->token, NULL, 10);
    if (errno || value > (uint64_t)INT64_MAX + negative)
        fail(p->db, "integer out of range");
    advance(p);
    if (value > (uint64_t)INT64_MAX)
        return INT64_MIN;
    return negative ? -(int64_t)value : (int64_t)value;
}
int64_t positive(Parser *p) {
    return integer(p, false);
}

typedef struct {
    const char *name;
    Op op;
    int precedence;
} Operator;
static Value numeric(Parser *p, bool neg) {
    if (!strpbrk(p->token, ".e"))
        return (Value){.type = INTEGER, .number = integer(p, neg)};
    double x = strtod(p->token, NULL);
    if (!isfinite(x))
        fail(p->db, "real out of range");
    advance(p);
    return (Value){.type = REAL, .real = neg ? -x : x};
}
static const Operator ops[] = {{"like", LIKE, 3}, {"between", BETWEEN, 3}, {"in", IN_LIST, 3},
                               {"or", OR, 1},     {"and", AND, 2},         {"is", IS_NULL, 3},
                               {"=", EQ, 3},      {"!=", NE, 3},           {"<>", NE, 3},
                               {">", GT, 3},      {">=", GE, 3},           {"<", LT, 3},
                               {"<=", LE, 3},     {"+", ADD, 4},           {"-", SUB, 4},
                               {"*", MUL, 5},     {"/", DIV, 5},           {NULL, 0, 0}};

Expr *expression(Parser *p, int precedence) {
    DB *db = p->db;
    if (++p->depth > 64)
        fail(db, "expression too deep");
    Expr *e = reserve(db, sizeof *e);
    if (take(p, "$")) {
        int64_t j = positive(p);
        if (j < 1 || j > MAX_PARAMS || (!db->describing && j > db->nparams))
            fail(db, "unbound parameter");
        if (j > db->nparams)
            db->nparams = j;
        e->parameter = true;
        e->param_id = j;
        if (db->describing)
            e->literal.type = db->param_types[j - 1];
        else {
            e->literal = db->params[j - 1];
            parameter_type(db, e, db->param_types[j - 1]);
        }
    } else if (take(p, "(")) {
        e = expression(p, 1);
        need(p, ")");
    } else if (take(p, "not")) {
        e->op = NOT;
        e->left = expression(p, 3);
    } else if (take(p, "-")) {
        if (p->kind == NUMBER)
            e->literal = numeric(p, true);
        else {
            e->op = NEG;
            e->left = expression(p, 6);
        }
    } else if (p->kind == NUMBER)
        e->literal = numeric(p, false);
    else if (p->kind == STRING) {
        e->literal = (Value){.type = TEXT, .text = p->token};
        advance(p);
    } else if (take(p, "true"))
        e->literal = (Value){.type = BOOLEAN, .number = 1};
    else if (take(p, "false"))
        e->literal = (Value){.type = BOOLEAN};
    else if (!take(p, "null")) {
        e->op = FIELD;
        e->name = identifier(p);
        if (!strcmp(e->name, "current_user") || !strcmp(e->name, "session_user")) {
            e->op = LITERAL;
            e->literal = (Value){.type = TEXT, .text = *db->username ? db->username : "local"};
        } else if (take(p, "(")) {
            need(p, ")");
            e->op = LITERAL;
            if (!strcmp(e->name, "pg_backend_pid"))
                e->literal = (Value){.type = INTEGER, .number = getpid()};
            else if (!strcmp(e->name, "current_database"))
                e->literal =
                    (Value){.type = TEXT, .text = *db->database ? db->database : "tuplephant"};
            else if (!strcmp(e->name, "version"))
                e->literal = (Value){.type = TEXT, .text = "Tuplephant " TUPLEPHANT_VERSION};
            else
                fail(db, "unknown function %s", e->name);
        } else if (take(p, ".")) {
            e->qualifier = e->name;
            e->name = identifier(p);
        }
    }
    if (take(p, ":")) {
        need(p, ":");
        Type target = NIL;
        if (take(p, "integer") || take(p, "int") || take(p, "bigint") || take(p, "int8") ||
            take(p, "int4") || take(p, "int2"))
            target = INTEGER;
        else if (take(p, "bool") || take(p, "boolean"))
            target = BOOLEAN;
        else if (take(p, "text") || take(p, "varchar"))
            target = TEXT;
        else if (take(p, "float8") || take(p, "float4") || take(p, "real"))
            target = REAL;
        else if (take(p, "double")) {
            need(p, "precision");
            target = REAL;
        }
        if (!target || e->op != LITERAL)
            fail(db, "unsupported cast");
        e->parameter = true;
        parameter_type(db, e, target);
        if (e->literal.type && e->literal.type != target)
            fail(db, "unsupported cast");
        e->type = target;
    }
    for (int chain = 0;; chain++) {
        bool negate = precedence <= 3 && take(p, "not");
        const Operator *op = ops;
        while (op->name && (p->kind == STRING || strcmp(op->name, p->token)))
            op++;
        if (negate && op->op != IN_LIST && op->op != LIKE && op->op != BETWEEN)
            fail(db, "expected IN, LIKE or BETWEEN");
        if (!op->name || op->precedence < precedence)
            break;
        if (chain >= 64)
            fail(db, "expression too long");
        advance(p);
        Expr *parent = reserve(db, sizeof *parent);
        parent->left = e;
        parent->op = op->op;
        if (op->op == IN_LIST) {
            need(p, "(");
            if (take(p, "select"))
                subquery(p, parent);
            else {
                Expr **tail = &parent->extra;
                do {
                    *tail = expression(p, 1);
                    tail = &(*tail)->next;
                } while (take(p, ","));
            }
            need(p, ")");
        } else if (op->op == BETWEEN) {
            parent->right = expression(p, 4);
            need(p, "and");
            parent->extra = expression(p, 4);
        } else if (op->op == IS_NULL) {
            if (take(p, "not"))
                parent->op = IS_NOT_NULL;
            need(p, "null");
        } else
            parent->right = expression(p, op->precedence + 1);
        e = parent;
        if (negate) {
            e = reserve(db, sizeof *e);
            e->op = NOT;
            e->left = parent;
        }
    }
    p->depth--;
    return e;
}

static Type resolve(DB *db, Scope *scope, Expr *e) {
    Type result = NIL;
    for (int i = 0; i < scope->n; i++) {
        Source *src = &scope->sources[i];
        if (e->qualifier && strcmp(e->qualifier, src->alias))
            continue;
        Schema *s = &src->table.schema;
        for (unsigned j = 0; j < s->count; j++) {
            if (strcmp(e->name, s->cols[j].name))
                continue;
            if (result)
                fail(db, "ambiguous column %s", e->name);
            e->index = src->offset + j;
            result = s->cols[j].type;
        }
    }
    if (!result)
        fail(db, "unknown column %s", e->name);
    return result;
}

static bool number_type(Type t) {
    return t == REAL || t == INTEGER;
}
static bool compatible(Type a, Type b) {
    return !a || !b || a == b || (number_type(a) && number_type(b));
}
void parameter_type(DB *db, Expr *e, Type type) {
    if (!e || !e->parameter || !type)
        return;
    if (db->describing && e->param_id) {
        Type *t = &db->param_types[e->param_id - 1];
        if (!*t)
            *t = type;
        if (*t != type && !compatible(*t, type))
            fail(db, "inconsistent parameter type");
        e->type = e->literal.type = *t;
        return;
    }
    if (e->literal.type != TEXT || type == TEXT)
        return;
    if (e->param_id && db->param_types[e->param_id - 1] == TEXT)
        fail(db, "inconsistent parameter type");
    const char *s = e->literal.text;
    char *end = NULL;
    Value v = {.type = type};
    errno = 0;
    if (type == INTEGER)
        v.number = strtoll(s, &end, 10);
    else if (type == REAL)
        v.real = strtod(s, &end);
    else if (type == BOOLEAN) {
        if (!strcasecmp(s, "true") || !strcasecmp(s, "t") || !strcmp(s, "1"))
            v.number = 1;
        else if (strcasecmp(s, "false") && strcasecmp(s, "f") && strcmp(s, "0"))
            fail(db, "invalid boolean parameter");
    }
    if (errno || (end && (end == s || *end)) || (type == REAL && !isfinite(v.real)))
        fail(db, "invalid numeric parameter");
    e->literal = v;
    e->type = type;
}

Type bind_expr(DB *db, Scope *scope, Expr *e) {
    if (!e)
        return NIL;
    if (e->op == LITERAL) {
        if (e->param_id && db->param_types[e->param_id - 1])
            return e->type = db->param_types[e->param_id - 1];
        if (!e->literal.type && e->type)
            return e->type;
        return e->type = e->literal.type;
    }
    if (e->op == FIELD)
        return e->type = resolve(db, scope, e);
    Type a = bind_expr(db, scope, e->left), b = bind_expr(db, scope, e->right);
    if (e->op >= ADD && e->op <= LE) {
        if ((!a || a == TEXT) && b)
            parameter_type(db, e->left, b);
        if ((!b || b == TEXT) && a)
            parameter_type(db, e->right, a);
        if (e->left)
            a = e->left->type;
        if (e->right)
            b = e->right->type;
    }
    if (e->op == LIKE || e->op == AND || e->op == OR || e->op == NOT) {
        Type want = e->op == LIKE ? TEXT : BOOLEAN;
        parameter_type(db, e->left, want);
        parameter_type(db, e->right, want);
    }
    Type expected = INTEGER;
    if (e->op == IS_NULL || e->op == IS_NOT_NULL)
        return e->type = BOOLEAN;
    if (e->op >= EQ && e->op <= LE) {
        if (!compatible(a, b))
            fail(db, "cannot compare different types");
        return e->type = BOOLEAN;
    }
    if (e->op == LIKE) {
        if ((a && a != TEXT) || (b && b != TEXT))
            fail(db, "LIKE requires text");
        return e->type = BOOLEAN;
    }
    if (e->op == IN_LIST || e->op == BETWEEN) {
        Type key = a ? a : b;
        if (!compatible(a, b) || !compatible(key, e->element))
            fail(db, "cannot compare different types");
        for (Expr *x = e->extra; x; x = x->next) {
            Type t = bind_expr(db, scope, x);
            if (!compatible(key, t))
                fail(db, "cannot compare different types");
            if (!key)
                key = t;
        }
        return e->type = BOOLEAN;
    }
    if (e->op >= NEG && e->op <= DIV && e->op != NOT && (a == REAL || b == REAL) &&
        (!a || number_type(a)) && (!b || number_type(b)))
        return e->type = REAL;
    if (e->op == NOT || e->op == AND || e->op == OR)
        expected = BOOLEAN;
    if ((a && a != expected) || (b && b != expected))
        fail(db, "wrong operand type");
    return e->type = expected;
}
void predicate(DB *db, Scope *scope, Expr *e) {
    parameter_type(db, e, BOOLEAN);
    Type t = bind_expr(db, scope, e);
    if (t && t != BOOLEAN)
        fail(db, "expected boolean predicate");
}

static Value boolean(bool b) {
    return (Value){.type = BOOLEAN, .number = b};
}
static const char *next_char(const char *s) {
    s++;
    while (((unsigned char)*s & 0xc0) == 0x80)
        s++;
    return s;
}
static bool like(const char *s, const char *p) {
    const char *star = NULL, *start = NULL;
    while (*s) {
        if (*p == '%') {
            star = ++p;
            start = s;
        } else if (*p == '_') {
            p++;
            s = next_char(s);
        } else if (*s == *p) {
            s++;
            p++;
        } else if (star) {
            p = star;
            s = start = next_char(start);
        } else
            return false;
    }
    while (*p == '%')
        p++;
    return !*p;
}
Value evaluate(DB *db, Expr *e, const Value *row) {
    if (!e)
        return (Value){0};
    if (e->op == LITERAL)
        return e->literal;
    if (e->op == FIELD)
        return row[e->index];
    Value a = evaluate(db, e->left, row);
    if (e->op == IS_NULL)
        return boolean(!a.type);
    if (e->op == IS_NOT_NULL)
        return boolean(a.type);
    if (a.type && ((e->op == AND && !a.number) || (e->op == OR && a.number)))
        return a;
    Value b = evaluate(db, e->right, row);
    if (e->op == IN_LIST) {
        bool unknown = false;
        for (Expr *x = e->extra; x; x = x->next) {
            Value v = evaluate(db, x, row);
            if (!a.type || !v.type)
                unknown = true;
            else if (!compare(a, v))
                return boolean(true);
        }
        return unknown ? (Value){0} : boolean(false);
    }
    if (e->op == BETWEEN) {
        Value c = evaluate(db, e->extra, row);
        if (a.type && ((b.type && compare(a, b) < 0) || (c.type && compare(a, c) > 0)))
            return boolean(false);
        return a.type && b.type && c.type ? boolean(true) : (Value){0};
    }
    if (b.type && ((e->op == AND && !b.number) || (e->op == OR && b.number)))
        return b;
    if (!a.type || (e->right && !b.type))
        return (Value){0};
    if (e->op == NOT)
        return boolean(!a.number);
    if (e->op == AND || e->op == OR)
        return b;
    if (e->op >= EQ && e->op <= LE) {
        int c = compare(a, b);
        bool result[] = {c == 0, c != 0, c > 0, c >= 0, c < 0, c <= 0};
        return boolean(result[e->op - EQ]);
    }
    if (e->op == LIKE)
        return boolean(like(a.text, b.text));
    if (e->type == REAL) {
        double x = a.type == REAL ? a.real : (double)a.number,
               y = b.type == REAL ? b.real : (double)b.number;
        if (e->op == DIV && !y)
            fail(db, "division by zero");
        double z = e->op == NEG   ? -x
                   : e->op == ADD ? x + y
                   : e->op == SUB ? x - y
                   : e->op == MUL ? x * y
                                  : x / y;
        if (!isfinite(z))
            fail(db, "real overflow");
        return (Value){.type = REAL, .real = z};
    }
    int64_t n = 0;
    bool overflow = false;
    switch (e->op) {
    case NEG:
        overflow = __builtin_sub_overflow(0, a.number, &n);
        break;
    case ADD:
        overflow = __builtin_add_overflow(a.number, b.number, &n);
        break;
    case SUB:
        overflow = __builtin_sub_overflow(a.number, b.number, &n);
        break;
    case MUL:
        overflow = __builtin_mul_overflow(a.number, b.number, &n);
        break;
    case DIV:
        if (!b.number)
            fail(db, "division by zero");
        if (a.number == INT64_MIN && b.number == -1)
            overflow = true;
        else
            n = a.number / b.number;
        break;
    default:
        fail(db, "invalid expression");
    }
    if (overflow)
        fail(db, "integer overflow");
    return (Value){.type = INTEGER, .number = n};
}
bool matches(DB *db, Expr *e, const Value *row) {
    if (!e)
        return true;
    Value v = evaluate(db, e, row);
    return v.type && v.number;
}

char *statement_end(char *line) {
    bool quoted = false;
    for (char *s = line; *s; s++) {
        if (*s == '\'') {
            if (quoted && s[1] == '\'')
                s++;
            else
                quoted = !quoted;
        } else if (!quoted && *s == '-' && s[1] == '-') {
            s = strchr(s, '\n');
            if (!s)
                return NULL;
        } else if (!quoted && *s == ';')
            return s;
    }
    return NULL;
}
