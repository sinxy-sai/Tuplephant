#include "parser.h"
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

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
    if (p->kind != NUMBER)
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
static const Operator ops[] = {{"or", OR, 1}, {"and", AND, 2}, {"is", IS_NULL, 3}, {"=", EQ, 3},
                               {"!=", NE, 3}, {"<>", NE, 3},   {">", GT, 3},       {">=", GE, 3},
                               {"<", LT, 3},  {"<=", LE, 3},   {"+", ADD, 4},      {"-", SUB, 4},
                               {"*", MUL, 5}, {"/", DIV, 5},   {NULL, 0, 0}};

Expr *expression(Parser *p, int precedence) {
    DB *db = p->db;
    if (++p->depth > 64)
        fail(db, "expression too deep");
    Expr *e = reserve(db, sizeof *e);
    if (take(p, "(")) {
        e = expression(p, 1);
        need(p, ")");
    } else if (take(p, "not")) {
        e->op = NOT;
        e->left = expression(p, 3);
    } else if (take(p, "-")) {
        if (p->kind == NUMBER)
            e->literal = (Value){.type = INTEGER, .number = integer(p, true)};
        else {
            e->op = NEG;
            e->left = expression(p, 6);
        }
    } else if (p->kind == NUMBER)
        e->literal = (Value){.type = INTEGER, .number = positive(p)};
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
        if (take(p, ".")) {
            e->qualifier = e->name;
            e->name = identifier(p);
        }
    }
    for (int chain = 0;; chain++) {
        const Operator *op = ops;
        while (op->name && (p->kind == STRING || strcmp(op->name, p->token)))
            op++;
        if (!op->name || op->precedence < precedence)
            break;
        if (chain >= 64)
            fail(db, "expression too long");
        advance(p);
        Expr *parent = reserve(db, sizeof *parent);
        parent->left = e;
        parent->op = op->op;
        if (op->op == IS_NULL) {
            if (take(p, "not"))
                parent->op = IS_NOT_NULL;
            need(p, "null");
        } else
            parent->right = expression(p, op->precedence + 1);
        e = parent;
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

Type bind_expr(DB *db, Scope *scope, Expr *e) {
    if (!e)
        return NIL;
    if (e->op == LITERAL)
        return e->type = e->literal.type;
    if (e->op == FIELD)
        return e->type = resolve(db, scope, e);
    Type a = bind_expr(db, scope, e->left), b = bind_expr(db, scope, e->right);
    Type expected = INTEGER;
    if (e->op == IS_NULL || e->op == IS_NOT_NULL)
        return e->type = BOOLEAN;
    if (e->op >= EQ && e->op <= LE) {
        if (a && b && a != b)
            fail(db, "cannot compare different types");
        return e->type = BOOLEAN;
    }
    if (e->op == NOT || e->op == AND || e->op == OR)
        expected = BOOLEAN;
    if ((a && a != expected) || (b && b != expected))
        fail(db, "wrong operand type");
    return e->type = expected;
}
void predicate(DB *db, Scope *scope, Expr *e) {
    Type t = bind_expr(db, scope, e);
    if (t && t != BOOLEAN)
        fail(db, "expected boolean predicate");
}

static Value boolean(bool b) {
    return (Value){.type = BOOLEAN, .number = b};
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
