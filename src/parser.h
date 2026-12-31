#ifndef PARSER_H
#define PARSER_H
#include "tuplephant.h"
typedef enum { END, WORD, NUMBER, STRING, SYMBOL } Token;
typedef struct {
    DB *db;
    const char *input;
    char *token;
    Token kind;
    unsigned depth;
} Parser;
typedef struct {
    const char *alias;
    Table table;
    int offset;
} Source;
#define MAX_SOURCES 8
typedef struct {
    int n, fields;
    Source sources[MAX_SOURCES];
} Scope;
typedef enum {
    LITERAL,
    FIELD,
    NEG,
    NOT,
    IS_NULL,
    IS_NOT_NULL,
    ADD,
    SUB,
    MUL,
    DIV,
    EQ,
    NE,
    GT,
    GE,
    LT,
    LE,
    AND,
    OR,
    LIKE,
    IN_LIST,
    BETWEEN
} Op;
typedef struct Expr {
    Op op;
    Value literal;
    const char *name, *qualifier;
    int index;
    Type type;
    struct Expr *left, *right, *extra, *next;
    Type element;
    bool parameter;
    unsigned param_id;
} Expr;
void advance(Parser *p);
bool take(Parser *p, const char *s);
void need(Parser *p, const char *s);
void finish(Parser *p);
const char *identifier(Parser *p);
int64_t positive(Parser *p);
Expr *expression(Parser *p, int precedence);
void parameter_type(DB *db, Expr *e, Type type);
Type bind_expr(DB *db, Scope *scope, Expr *e);
void predicate(DB *db, Scope *scope, Expr *e);
Value evaluate(DB *db, Expr *e, const Value *row);
bool matches(DB *db, Expr *e, const Value *row);
void plan_scan(DB *db, Scan *scan, Expr *where);
void subquery(Parser *p, Expr *list);
void describe_table(Parser *p);
void show_catalog(Parser *p);
void copy_command(Parser *p);
void write_delimited(FILE *out, Value v, bool csv);
size_t read_delimited(DB *db, Table *t, FILE *in, bool csv, bool header);
void analyze_table(Parser *p);
void query(Parser *p, int explain);
#endif
