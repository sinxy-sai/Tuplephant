#include "parser.h"
#include "pgwire.h"
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

// Standard binary signature, zero flags and no header extension.
static const unsigned char signature[19] = "PGCOPY\n\377\r\n";
typedef enum { F_TEXT, F_CSV, F_BINARY } Format;

static void read_exact(DB *db, void *bytes, size_t length) {
    if (fread(bytes, 1, length, db->spool) != length)
        fail(db, "invalid COPY binary stream (truncated)");
}
static size_t read_binary(DB *db, Table *t) {
    unsigned char header[sizeof signature];
    read_exact(db, header, sizeof header);
    if (memcmp(header, signature, sizeof header))
        fail(db, "invalid COPY binary header or unsupported flags");
    prepare_indexes(db, t);
    unsigned n = t->schema.count;
    char (*buf)[PAGE_BYTES + 1] = reserve(db, n * (PAGE_BYTES + 1));
    size_t count = 0;
    for (;;) {
        check_cancel(db);
        uint16_t fields;
        read_exact(db, &fields, 2);
        if (ntohs(fields) == UINT16_MAX)
            break;
        if (ntohs(fields) != n)
            fail(db, "invalid COPY binary field count");
        Value row[MAX_COLS] = {0};
        for (unsigned i = 0; i < n; i++) {
            uint32_t len;
            read_exact(db, &len, 4);
            len = ntohl(len);
            if (len == UINT32_MAX)
                continue;
            if (len > PAGE_BYTES)
                fail(db, "invalid COPY binary field size");
            read_exact(db, buf[i], len);
            Type type = t->schema.cols[i].type;
            if (type == TEXT) {
                if (memchr(buf[i], 0, len))
                    fail(db, "invalid COPY text field");
                buf[i][len] = 0;
                row[i] = (Value){.type = TEXT, .text = buf[i]};
            } else if (!binary_value(&row[i], pg_type(type), buf[i], len))
                fail(db, "invalid COPY binary value");
        }
        insert_row(db, t, row);
        count++;
    }
    if (fgetc(db->spool) != EOF || ferror(db->spool))
        fail(db, "invalid COPY binary trailer");
    check_constraints(db, *t);
    return count;
}

// A CopyData frame can end anywhere, even inside a length or a quoted field.
// Read through CopyDone before validating rows, so a failed batch cannot leave
// stray data frames in the next command. The temporary file is statement-owned.
static size_t copy_in(DB *db, Table *t, Format format, bool header) {
    size_t left = 128u * 1024 * 1024;
    bool full = false;
    for (;;) {
        char tag;
        size_t len;
        if (!receive(db->wire, &tag, 1))
            fail(db, "COPY disconnected");
        char *data = packet(db->wire, &len);
        if (!data)
            fail(db, "invalid COPY packet");
        if (tag == 'd' && !full) {
            full = len > left || fwrite(data, 1, len, db->spool) != len;
            if (!full)
                left -= len;
        }
        free(data);
        if (tag == 'd' || ((tag == 'H' || tag == 'S') && !len))
            continue;
        if (tag == 'c' && !len)
            break;
        if (tag == 'f')
            fail(db, "query cancelled by COPY client");
        fail(db, "invalid COPY message");
    }
    check_cancel(db);
    if (full || fseek(db->spool, 0, SEEK_SET))
        fail(db, "COPY input limit or temporary file error");
    if (format == F_BINARY)
        return read_binary(db, t);
    return read_delimited(db, t, db->spool, format == F_CSV, header);
}

static void send_record(DB *db, const char *buf) {
    FILE *f = db->spool;
    fputc('\n', f);
    long n;
    if (fflush(f) || ferror(f) || (n = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET))
        fail(db, "COPY output field too long");
    message(db->pg_output, 'd', n);
    fwrite(buf, 1, n, db->pg_output);
}
static size_t copy_out(DB *db, Table *t, Format format, bool header) {
    unsigned n = t->schema.count;
    FILE *out = db->pg_output;
    bool binary[MAX_COLS];
    char *buf = NULL;
    if (format == F_BINARY) {
        for (unsigned i = 0; i < n; i++)
            binary[i] = true;
        message(out, 'd', sizeof signature);
        fwrite(signature, 1, sizeof signature, out);
    } else {
        // Each heap row fits in one page. Allow for escaped values and separators.
        buf = reserve(db, 4 * PAGE_BYTES);
        db->spool = fmemopen(buf, 4 * PAGE_BYTES, "w+");
        if (!db->spool)
            fail(db, "cannot allocate COPY output buffer");
        if (header) {
            for (unsigned i = 0; i < n; i++)
                fprintf(db->spool, "%s%s", i ? "," : "", t->schema.cols[i].name);
            send_record(db, buf);
        }
    }
    Scan scan = {.table = t};
    Tid tid;
    Value row[MAX_COLS];
    size_t count = 0;
    Mark start = mark_memory(db);
    while (scan_next(db, &scan, row, &tid)) {
        if (format == F_BINARY)
            pg_row(out, 'd', n, row, binary);
        else {
            for (unsigned i = 0; i < n; i++) {
                if (i)
                    fputc(format == F_CSV ? ',' : '\t', db->spool);
                write_delimited(db->spool, row[i], format == F_CSV);
            }
            send_record(db, buf);
        }
        if (ferror(out))
            fail(db, "COPY output failed");
        rewind_memory(db, start);
        count++;
    }
    if (format == F_BINARY) {
        message(out, 'd', 2);
        short_int(out, UINT16_MAX);
    }
    message(out, 'c', 0);
    return count;
}
void copy_command(Parser *p) {
    DB *db = p->db;
    Table t = lookup(db, identifier(p));
    bool load = take(p, "from");
    if (!load)
        need(p, "to");
    need(p, load ? "stdin" : "stdout");
    Format format = F_TEXT;
    bool header = false;
    bool with = take(p, "with");
    if (take(p, "(")) {
        bool seen_format = false, seen_header = false;
        do {
            if (!seen_format && take(p, "format")) {
                seen_format = true;
                if (take(p, "csv"))
                    format = F_CSV;
                else if (take(p, "binary"))
                    format = F_BINARY;
                else
                    need(p, "text");
            } else if (!seen_header && take(p, "header")) {
                seen_header = true;
                header = !take(p, "false");
                if (header)
                    take(p, "true");
            } else
                fail(db, "invalid COPY option");
        } while (take(p, ","));
        need(p, ")");
    } else if (take(p, "csv")) {
        format = F_CSV;
        header = take(p, "header");
    } else if (with)
        fail(db, "expected COPY options");
    finish(p);
    if (header && format != F_CSV)
        fail(db, "invalid COPY HEADER without CSV");
    if (db->describing)
        return;
    if (!db->wire || !db->pg_output)
        fail(db, "COPY requires a PostgreSQL connection");
    if (load) {
        if (db->readonly || db->tx_readonly)
            fail(db, "read-only role");
        schema_lock(db, false, WAIT);
        if (!(db->spool = tmpfile()))
            fail(db, "cannot spool COPY input");
    }
    FILE *out = db->pg_output;
    unsigned n = t.schema.count;
    message(out, load ? 'G' : 'H', 3 + 2 * n);
    fputc(format == F_BINARY, out);
    short_int(out, n);
    for (unsigned i = 0; i < n; i++)
        short_int(out, format == F_BINARY);
    if (fflush(out))
        fail(db, "cannot start COPY");
    size_t count = load ? copy_in(db, &t, format, header) : copy_out(db, &t, format, header);
    snprintf(db->tag, sizeof db->tag, "COPY %zu", count);
}
