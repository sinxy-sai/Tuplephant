#include "pgwire.h"
#include <arpa/inet.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *p, *end;
    bool bad;
} Cursor;
static unsigned read_int(Cursor *c, unsigned bytes) {
    if ((size_t)(c->end - c->p) < bytes) {
        c->bad = true;
        return 0;
    }
    unsigned v = 0;
    while (bytes--)
        v = v * 256 + (unsigned char)*c->p++;
    return v;
}
static char *read_string(Cursor *c) {
    char *s = c->p;
    size_t n = strlen(s); // packet supplies a sentinel byte
    if (s + n == c->end) {
        c->bad = true;
        return "";
    }
    c->p += n + 1;
    return s;
}
static bool complete(Cursor *c) {
    return !c->bad && c->p == c->end;
}

// A portal owns its binding and plan metadata even after Close(statement).
// Slot zero is reserved for the unnamed statement and portal.
#define SLOTS 33
typedef struct {
    char name[64], *sql;
    unsigned fields, count;
    uint32_t oid[MAX_PARAMS];
    Type types[MAX_FIELDS];
    char names[MAX_FIELDS][64];
    bool transaction;
} Prepared;
typedef struct {
    Prepared plan;
    char name[64], command[64], *storage;
    Value params[MAX_PARAMS];
    bool format[MAX_FIELDS], started, done;
    FILE *spool;
    size_t left;
} Portal;
struct Protocol {
    Prepared statements[SLOTS];
    Portal portals[SLOTS];
    bool implicit;
};

Protocol *new_protocol(void) {
    return calloc(1, sizeof(Protocol));
}
static void drop_statement(Prepared *p) {
    free(p->sql);
    *p = (Prepared){0};
}
static void drop_portal(Portal *p) {
    drop_statement(&p->plan);
    if (p->spool)
        fclose(p->spool);
    free(p->storage);
    *p = (Portal){0};
}
void forget_unnamed(Protocol *state) {
    drop_portal(&state->portals[0]);
    drop_statement(&state->statements[0]);
}
static void close_portals(Protocol *state) {
    for (int i = 0; i < SLOTS; i++)
        if (state->portals[i].plan.sql)
            drop_portal(&state->portals[i]);
}
void end_protocol(Protocol *state) {
    for (int i = 0; i < SLOTS; i++)
        drop_statement(&state->statements[i]);
    close_portals(state);
    free(state);
}
void sync_protocol(DB *db, FILE *out, Protocol *state, bool failed) {
    if (state->implicit && db->transaction) {
        if (!sql(db, failed ? "ROLLBACK" : "COMMIT")) {
            error_response(out, sqlstate(db), db->error);
            sql(db, "ROLLBACK");
        }
    }
    state->implicit = false;
    if (!db->transaction)
        close_portals(state);
}
static Prepared *statement(Protocol *state, const char *name, bool create) {
    if (!*name)
        return create || state->statements[0].sql ? &state->statements[0] : NULL;
    Prepared *empty = NULL;
    for (unsigned i = 1; i < SLOTS; i++) {
        Prepared *s = &state->statements[i];
        if (!s->sql)
            empty = s;
        else if (!strcmp(s->name, name))
            return s;
    }
    return create ? empty : NULL;
}
static Portal *portal(Protocol *state, const char *name, bool create) {
    if (!*name)
        return create || state->portals[0].plan.sql ? &state->portals[0] : NULL;
    Portal *empty = NULL;
    for (unsigned i = 1; i < SLOTS; i++) {
        Portal *p = &state->portals[i];
        if (!p->plan.sql)
            empty = p;
        else if (!strcmp(p->name, name))
            return p;
    }
    return create ? empty : NULL;
}
static Type type_of(unsigned oid) {
    switch (oid) {
    case 16:
        return BOOLEAN;
    case 20:
    case 21:
    case 23:
        return INTEGER;
    case 700:
    case 701:
        return REAL;
    case 25:
    case 1043:
    case 1042:
        return TEXT;
    default:
        return NIL;
    }
}
static unsigned pg_type(Type type) {
    return type == BOOLEAN ? 16 : type == INTEGER ? 20 : type == REAL ? 701 : 25;
}

static void remember_fields(void *ctx, int n, const char **names, Type *types) {
    Prepared *s = ctx;
    s->fields = n;
    for (int i = 0; i < n; i++) {
        snprintf(s->names[i], sizeof s->names[i], "%.63s", names[i]);
        s->types[i] = types[i] ? types[i] : TEXT;
    }
}
static void ignore_row(void *ctx, int n, const Value *values) {
    (void)ctx;
    (void)n;
    (void)values;
}
static void describe(FILE *out, Prepared *s, const bool *formats) {
    if (!s->fields) {
        message(out, 'n', 0);
        return;
    }
    const char *names[MAX_FIELDS];
    for (unsigned i = 0; i < s->fields; i++)
        names[i] = s->names[i];
    pg_fields(out, s->fields, names, s->types, formats);
}
static bool bad(FILE *out, const char *code, const char *reason) {
    error_response(out, code, reason);
    return false;
}
static bool parse(DB *db, FILE *out, Protocol *state, Cursor *c) {
    const char *name = read_string(c), *source = read_string(c);
    unsigned n = read_int(c, 2);
    if (c->bad || n > MAX_PARAMS || strlen(name) >= 64)
        return bad(out, "08P01", "invalid Parse");
    Prepared *s = statement(state, name, true);
    if (!s)
        return bad(out, "54000", "statement limit reached");
    if (*name && s->sql)
        return bad(out, "42P05", "duplicate prepared statement");
    drop_statement(s);
    memset(db->param_types, 0, sizeof db->param_types);
    for (unsigned i = 0; i < n; i++) {
        s->oid[i] = read_int(c, 4);
        db->param_types[i] = type_of(s->oid[i]);
        if (s->oid[i] && !db->param_types[i])
            return bad(out, "0A000", "unsupported parameter OID");
    }
    if (!complete(c))
        return bad(out, "08P01", "invalid Parse");
    db->nparams = n;
    Output original = db->output;
    db->output = (Output){s, remember_fields, ignore_row};
    bool ok = describe_sql(db, source);
    db->output = original;
    s->count = db->nparams;
    s->transaction = db->tx_control;
    db->nparams = 0;
    if (!ok)
        return bad(out, sqlstate(db), db->error);
    for (unsigned i = 0; i < s->count; i++)
        if (!s->oid[i])
            s->oid[i] = pg_type(db->param_types[i]);
    if (!(s->sql = strdup(source)))
        return bad(out, "53200", "out of memory");
    strcpy(s->name, name);
    message(out, '1', 0);
    return true;
}

static bool formats(Cursor *c, bool *binary, unsigned n) {
    unsigned count = read_int(c, 2);
    if (count > 1 && count != n)
        return false;
    for (unsigned i = 0; i < count; i++) {
        unsigned code = read_int(c, 2);
        if (code > 1)
            return false;
        binary[i] = code;
    }
    if (count == 1)
        for (unsigned i = 1; i < n; i++)
            binary[i] = binary[0];
    return !c->bad;
}
static bool binary_value(Value *v, unsigned oid, const char *bytes, unsigned len) {
    Type type = type_of(oid);
    unsigned width = oid == 16 ? 1 : oid == 21 ? 2 : oid == 23 || oid == 700 ? 4 : 8;
    if (len != width)
        return false;
    uint64_t bits = 0;
    for (unsigned i = 0; i < len; i++)
        bits = bits * 256 + (unsigned char)bytes[i];
    v->type = type;
    if (type == REAL) {
        if (oid == 700) {
            uint32_t word = bits;
            float num;
            memcpy(&num, &word, 4);
            v->real = num;
        } else
            memcpy(&v->real, &bits, 8);
        return isfinite(v->real);
    }
    if (type == BOOLEAN && bits > 1)
        return false;
    if (len == 2)
        v->number = (int16_t)bits;
    else if (len == 4)
        v->number = (int32_t)bits;
    else
        memcpy(&v->number, &bits, 8);
    return true;
}
static bool bind_values(Portal *p, Cursor *c) {
    Prepared *s = &p->plan;
    bool binary[MAX_PARAMS] = {0};
    if (!formats(c, binary, s->count) || read_int(c, 2) != s->count)
        return false;
    char *dest = p->storage = malloc((size_t)(c->end - c->p) + 1);
    if (!dest)
        return false;
    for (unsigned i = 0; i < s->count; i++) {
        uint32_t len = read_int(c, 4);
        if (len == UINT32_MAX)
            continue;
        if (c->bad || len > (size_t)(c->end - c->p))
            return false;
        if (binary[i] && type_of(s->oid[i]) != TEXT) {
            if (!binary_value(&p->params[i], s->oid[i], c->p, len))
                return false;
        } else {
            if (memchr(c->p, 0, len))
                return false;
            memcpy(dest, c->p, len);
            dest[len] = 0;
            p->params[i] = (Value){.type = TEXT, .text = dest};
            dest += len + 1;
        }
        c->p += len;
    }
    return formats(c, p->format, s->fields) && complete(c);
}
static bool bind_message(FILE *out, Protocol *state, Cursor *c) {
    const char *name = read_string(c), *stmt = read_string(c);
    if (c->bad || strlen(name) >= 64)
        return bad(out, "08P01", "invalid Bind");
    Prepared *s = statement(state, stmt, false);
    if (!s)
        return bad(out, "26000", "unknown prepared statement");
    Portal *p = portal(state, name, true);
    if (!p)
        return bad(out, "54000", "portal limit reached");
    if (*name && p->plan.sql)
        return bad(out, "42P03", "duplicate portal");
    drop_portal(p);
    strcpy(p->name, name);
    p->plan = *s;
    p->plan.sql = strdup(s->sql);
    if (!p->plan.sql || !bind_values(p, c)) {
        drop_portal(p);
        return bad(out, "08P01", "invalid Bind parameters or formats");
    }
    message(out, '2', 0);
    return true;
}
typedef struct {
    DB *db;
    Portal *portal;
    FILE *dest;
} Response;
static void check_fields(void *ctx, int n, const char **names, Type *types) {
    (void)names;
    Response *r = ctx;
    Prepared *s = &r->portal->plan;
    if (s->fields != (unsigned)n)
        fail(r->db, "cached plan changed result shape");
    for (int i = 0; i < n; i++)
        if (types[i] && types[i] != s->types[i])
            fail(r->db, "cached plan changed result type");
}
static void emit_row(void *ctx, int n, const Value *values) {
    Response *r = ctx;
    pg_row(r->dest, n, values, r->portal->format);
    if (ferror(r->dest))
        fail(r->db, "portal output failed");
    if (r->portal->spool)
        r->portal->left++;
}
// A bounded Execute materializes the result once. Repeated Execute calls
// resume the saved frames without re-running a statement or its writes.
static bool deliver(FILE *out, Portal *p, unsigned limit) {
    char buf[8192];
    for (unsigned i = 0; p->left && (!limit || i < limit); i++) {
        unsigned char header[5];
        if (fread(header, 1, 5, p->spool) != 5)
            return false;
        uint32_t size;
        memcpy(&size, header + 1, 4);
        size = ntohl(size);
        if (header[0] != 'D' || size < 4)
            return false;
        fwrite(header, 1, 5, out);
        size -= 4;
        while (size) {
            unsigned n = size > sizeof buf ? sizeof buf : size;
            if (fread(buf, 1, n, p->spool) != n)
                return false;
            fwrite(buf, 1, n, out);
            size -= n;
        }
        p->left--;
    }
    return !ferror(out);
}
static bool execute_portal(DB *db, FILE *out, Protocol *state, Cursor *c) {
    const char *name = read_string(c);
    uint32_t limit = read_int(c, 4);
    if (!complete(c) || limit > INT32_MAX)
        return bad(out, "08P01", "invalid Execute");
    Portal *p = portal(state, name, false);
    if (!p || p->done)
        return bad(out, "34000", "unknown or exhausted portal");
    Prepared *s = &p->plan;
    if (!p->started) {
        if (!db->transaction && !s->transaction) {
            if (!sql(db, "BEGIN"))
                return bad(out, sqlstate(db), db->error);
            state->implicit = true;
        }
        if (limit && s->fields && !(p->spool = tmpfile()))
            return bad(out, "58030", "cannot spool portal");
        Response r = {db, p, p->spool ? p->spool : out};
        Output original = db->output;
        db->output = (Output){&r, check_fields, emit_row};
        db->nparams = s->count;
        for (unsigned i = 0; i < s->count; i++) {
            db->params[i] = p->params[i];
            db->param_types[i] = type_of(s->oid[i]);
        }
        bool ok = sql(db, s->sql);
        db->output = original;
        db->nparams = 0;
        if (!ok)
            return bad(out, sqlstate(db), db->error);
        strcpy(p->command, db->tag);
        p->started = true;
        if (p->spool && fseek(p->spool, 0, SEEK_SET))
            return bad(out, "58030", "cannot rewind portal");
    }
    if (p->spool && !deliver(out, p, limit))
        return bad(out, "58030", "cannot read portal");
    if (p->left)
        message(out, 's', 0);
    else {
        p->done = true;
        if (p->command[0]) {
            message(out, 'C', strlen(p->command) + 1);
            string(out, p->command);
        } else
            message(out, 'I', 0);
    }
    if (!db->transaction && s->transaction) {
        state->implicit = false;
        close_portals(state);
    }
    return true;
}
static bool dispatch(DB *db, FILE *out, Protocol *state, char tag, Cursor c) {
    if (tag == 'H' && complete(&c))
        return true;
    if (tag == 'P')
        return parse(db, out, state, &c);
    if (tag == 'B')
        return bind_message(out, state, &c);
    if (tag == 'E')
        return execute_portal(db, out, state, &c);
    if (tag == 'D' || tag == 'C') {
        unsigned kind = read_int(&c, 1);
        const char *name = read_string(&c);
        if (!complete(&c))
            return bad(out, "08P01", "malformed Describe or Close");
        if (kind == 'S') {
            Prepared *s = statement(state, name, false);
            if (tag == 'D') {
                if (!s)
                    return bad(out, "26000", "unknown prepared statement");
                message(out, 't', 2 + 4 * s->count);
                short_int(out, s->count);
                for (unsigned i = 0; i < s->count; i++)
                    number(out, s->oid[i]);
                describe(out, s, NULL);
                return true;
            }
            if (s)
                drop_statement(s);
        } else if (kind == 'P') {
            Portal *p = portal(state, name, false);
            if (tag == 'D') {
                if (!p)
                    return bad(out, "34000", "unknown portal");
                describe(out, &p->plan, p->format);
                return true;
            }
            if (p)
                drop_portal(p);
        } else
            return bad(out, "08P01", "invalid target type");
        message(out, '3', 0);
        return true;
    }
    return bad(out, "0A000", "unsupported protocol message");
}
bool extended(DB *db, FILE *out, Protocol *state, char tag, char *data, size_t len) {
    if (dispatch(db, out, state, tag, (Cursor){data, data + len, false}))
        return true;
    discard(db);
    unlock_to(db, saved_locks(db));
    db->failed = db->transaction;
    return false;
}
