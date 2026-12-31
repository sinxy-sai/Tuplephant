#include "parser.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

// Header fields match the catalog order. Only unquoted empty fields
// denote NULL. Always quote text, including empty strings.
static void write_field(Value v) {
    switch (v.type) {
    case NIL:
        break;
    case BOOLEAN:
        fputs(v.number ? "true" : "false", stdout);
        break;
    case INTEGER:
        printf("%" PRId64, v.number);
        break;
    case REAL:
        printf("%.17g", v.real);
        break;
    case TEXT:
        putchar('"');
        for (const char *s = v.text; *s; s++) {
            if (*s == '"')
                putchar('"');
            putchar(*s);
        }
        putchar('"');
        break;
    }
}

static void export_csv(DB *db, Table *t) {
    unsigned n = t->schema.count;
    for (unsigned i = 0; i < n; i++)
        printf("%s%s", i ? "," : "", t->schema.cols[i].name);
    putchar('\n');
    Scan scan = {.table = t};
    Tid tid;
    Value row[MAX_COLS];
    Mark start = mark_memory(db);
    while (scan_next(db, &scan, row, &tid)) {
        for (unsigned i = 0; i < n; i++) {
            if (i)
                putchar(',');
            write_field(row[i]);
        }
        putchar('\n');
        rewind_memory(db, start);
    }
    if (fflush(stdout) || ferror(stdout))
        fail(db, "CSV output failed");
}

static int field_text(DB *db, char *buf, bool *quoted, size_t line) {
    int ch = getchar();
    *quoted = ch == '"';
    if (*quoted)
        ch = getchar();
    size_t n = 0;
    for (;;) {
        if (*quoted) {
            if (ch == EOF)
                fail(db, "unterminated quote at record %zu", line);
            if (ch == '"') {
                ch = getchar();
                if (ch != '"')
                    break;
            }
        } else {
            if (ch == ',' || ch == '\r' || ch == '\n' || ch == EOF)
                break;
            if (ch == '"')
                fail(db, "unexpected quote at record %zu", line);
        }
        if (n >= PAGE_BYTES || !ch)
            fail(db, "invalid field at record %zu", line);
        buf[n++] = ch;
        ch = getchar();
    }
    if (ch == '\r') {
        ch = getchar();
        if (ch != '\n')
            fail(db, "expected CRLF at record %zu", line);
    }
    if (ch != EOF && ch != ',' && ch != '\n')
        fail(db, "invalid delimiter at record %zu", line);
    buf[n] = 0;
    return ch;
}

static void import_csv(DB *db, Table *t) {
    prepare_indexes(db, t);
    char (*buf)[PAGE_BYTES + 1] = reserve(db, t->schema.count * (PAGE_BYTES + 1));
    size_t line = 0;
    int ch;
    while ((ch = getchar()) != EOF) {
        ungetc(ch, stdin);
        Value row[MAX_COLS] = {0};
        for (unsigned i = 0; i < t->schema.count; i++) {
            bool quoted;
            ch = field_text(db, buf[i], &quoted, line + 1);
            if ((ch == ',') != (i + 1 < t->schema.count))
                fail(db, "wrong field count at record %zu", line + 1);
            Column col = t->schema.cols[i];
            if (!line) {
                if (strcmp(col.name, buf[i]))
                    fail(db, "expected CSV header column %s", col.name);
            } else if (quoted || *buf[i]) {
                Expr e = {.parameter = true, .literal = {.type = TEXT, .text = buf[i]}};
                parameter_type(db, &e, col.type);
                row[i] = e.literal;
            }
        }
        if (line)
            insert_row(db, t, row);
        line++;
        if (ch == EOF)
            break;
    }
    if (ferror(stdin))
        fail(db, "CSV input failed");
    if (!line)
        fail(db, "missing CSV header");
    check_constraints(db, *t);
    commit(db);
    fprintf(stderr, "COPY %zu\n", line - 1);
}

static bool transfer(DB *db, const char *path, const char *name, bool load) {
    if (setjmp(db->recover)) {
        fprintf(stderr, "ERROR: %s\n", db->error);
        return false;
    }
    open_existing(db, path, load);
    Table t = lookup(db, name);
    if (load)
        import_csv(db, &t);
    else
        export_csv(db, &t);
    return true;
}
int csv(const char *path, const char *table, bool load) {
    DB *db = calloc(1, sizeof *db);
    if (!db)
        return 1;
    db->store.fd = -1;
    bool ok = transfer(db, path, table, load);
    close_store(db);
    free(db);
    return ok ? 0 : 1;
}
