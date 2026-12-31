#include "parser.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

// Header fields match the catalog order. Only unquoted empty fields
// denote NULL. Always quote text, including empty strings.
void write_delimited(FILE *out, Value v, bool csv) {
    if (!v.type) {
        if (!csv)
            fputs("\\N", out);
        return;
    }
    if (v.type == INTEGER)
        fprintf(out, "%" PRId64, v.number);
    else if (v.type == REAL)
        fprintf(out, "%.17g", v.real);
    else if (v.type == BOOLEAN)
        fputs(v.number ? "true" : "false", out);
    else {
        if (csv)
            fputc('"', out);
        for (const char *s = v.text; *s; s++) {
            if (csv && *s == '"')
                fputc('"', out);
            if (!csv) {
                if (*s == '\n') {
                    fputs("\\n", out);
                    continue;
                }
                if (*s == '\r') {
                    fputs("\\r", out);
                    continue;
                }
                if (*s == '\t') {
                    fputs("\\t", out);
                    continue;
                }
                if (*s == '\\')
                    fputc('\\', out);
            }
            fputc(*s, out);
        }
        if (csv)
            fputc('"', out);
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
            write_delimited(stdout, row[i], true);
        }
        putchar('\n');
        rewind_memory(db, start);
    }
    if (fflush(stdout) || ferror(stdout))
        fail(db, "CSV output failed");
}

static int text_field(DB *db, FILE *in, char *buf, bool *present, size_t line) {
    size_t n = 0;
    *present = true;
    int ch;
    while ((ch = fgetc(in)) != EOF && ch != '\t' && ch != '\n' && ch != '\r') {
        if (!*present)
            fail(db, "invalid NULL marker at record %zu", line);
        if (ch == '\\') {
            ch = fgetc(in);
            if (ch == 'N' && !n) {
                *present = false;
                continue;
            }
            if (ch == 't')
                ch = '\t';
            else if (ch == 'n')
                ch = '\n';
            else if (ch == 'r')
                ch = '\r';
            else if (ch == 'b')
                ch = '\b';
            else if (ch == 'f')
                ch = '\f';
            else if (ch == 'v')
                ch = '\v';
            else if (ch != '\\')
                fail(db, "unsupported COPY escape at record %zu", line);
        }
        if (!ch || n >= PAGE_BYTES)
            fail(db, "invalid text field at record %zu", line);
        buf[n++] = ch;
    }
    if (ch == '\r' && fgetc(in) != '\n')
        fail(db, "invalid CRLF at record %zu", line);
    buf[n] = 0;
    return ch;
}
static int field_text(DB *db, FILE *in, char *buf, bool *quoted, size_t line) {
    int ch = fgetc(in);
    *quoted = ch == '"';
    if (*quoted)
        ch = fgetc(in);
    size_t n = 0;
    for (;;) {
        if (*quoted) {
            if (ch == EOF)
                fail(db, "unterminated quote at record %zu", line);
            if (ch == '"') {
                ch = fgetc(in);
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
        ch = fgetc(in);
    }
    if (ch == '\r') {
        ch = fgetc(in);
        if (ch != '\n')
            fail(db, "expected CRLF at record %zu", line);
    }
    if (ch != EOF && ch != ',' && ch != '\n')
        fail(db, "invalid delimiter at record %zu", line);
    buf[n] = 0;
    return ch;
}

size_t read_delimited(DB *db, Table *t, FILE *in, bool csv, bool header) {
    prepare_indexes(db, t);
    char (*buf)[PAGE_BYTES + 1] = reserve(db, t->schema.count * (PAGE_BYTES + 1));
    size_t line = 0;
    int ch;
    while ((ch = fgetc(in)) != EOF) {
        check_cancel(db);
        ungetc(ch, in);
        Value row[MAX_COLS] = {0};
        for (unsigned i = 0; i < t->schema.count; i++) {
            bool quoted;
            ch = csv ? field_text(db, in, buf[i], &quoted, line + 1)
                     : text_field(db, in, buf[i], &quoted, line + 1);
            if ((ch == (csv ? ',' : '\t')) != (i + 1 < t->schema.count))
                fail(db, "wrong field count at record %zu", line + 1);
            Column col = t->schema.cols[i];
            if (header && !line) {
                if (strcmp(col.name, buf[i]))
                    fail(db, "expected CSV header column %s", col.name);
            } else if (quoted || *buf[i]) {
                Expr e = {.parameter = true, .literal = {.type = TEXT, .text = buf[i]}};
                parameter_type(db, &e, col.type);
                row[i] = e.literal;
            }
        }
        if (!header || line)
            insert_row(db, t, row);
        line++;
        if (ch == EOF)
            break;
    }
    if (ferror(in))
        fail(db, "CSV input failed");
    if (header && !line)
        fail(db, "missing CSV header");
    check_constraints(db, *t);
    return line - header;
}

static bool transfer(DB *db, const char *path, const char *name, bool load) {
    if (setjmp(db->recover)) {
        fprintf(stderr, "ERROR: %s\n", db->error);
        return false;
    }
    open_existing(db, path, load);
    Table t = lookup(db, name);
    if (load) {
        schema_lock(db, false, WAIT);
        size_t count = read_delimited(db, &t, stdin, true, true);
        commit(db);
        fprintf(stderr, "COPY %zu\n", count);
    } else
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
