#include "transport.h"
#include "tuplephant.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

// PostgreSQL v3 with text results. Unix access uses directory permissions.
// Loopback TCP requires an enabled role and a dedicated local password.
#define MAX_MESSAGE (1024 * 1024)
static char *packet(Wire *wire, size_t *size) {
    uint32_t length;
    if (!receive(wire, &length, 4))
        return NULL;
    length = ntohl(length);
    if (length < 4 || length > MAX_MESSAGE)
        return NULL;
    *size = length - 4;
    char *data = malloc(*size + 1);
    if (!data)
        return NULL;
    if (!receive(wire, data, *size)) {
        free(data);
        return NULL;
    }
    data[*size] = 0;
    return data;
}

static void short_int(FILE *out, uint16_t n) {
    n = htons(n);
    fwrite(&n, 2, 1, out);
}
static void number(FILE *out, uint32_t n) {
    n = htonl(n);
    fwrite(&n, 4, 1, out);
}
static void string(FILE *out, const char *s) {
    fwrite(s, 1, strlen(s) + 1, out);
}
static void message(FILE *out, char type, uint32_t size) {
    fputc(type, out);
    number(out, size + 4);
}
static void error_response(FILE *out, const char *code, const char *text) {
    message(out, 'E', strlen(text) + 17);
    fputc('S', out);
    string(out, "ERROR");
    fputc('C', out);
    string(out, code);
    fputc('M', out);
    string(out, text);
    fputc(0, out);
}
static void parameter(FILE *out, const char *name, const char *value) {
    message(out, 'S', strlen(name) + strlen(value) + 2);
    string(out, name);
    string(out, value);
}

static bool authenticate(DB *db, Wire *wire, FILE *out, char *data, size_t len) {
    char *user = NULL, *end = data + len;
    for (char *p = data + 4; p < end && *p;) {
        char *key = p;
        p += strlen(p) + 1;
        if (p >= end)
            return false;
        if (!strcmp(key, "user"))
            user = p;
        p += strlen(p) + 1;
    }
    db->readonly = user && !strcmp(user, "reader");
    const char *password = db->readonly                      ? getenv("TUPLEPHANT_READER_PASSWORD")
                           : user && !strcmp(user, "writer") ? getenv("TUPLEPHANT_WRITER_PASSWORD")
                                                             : NULL;
    message(out, 'R', 4);
    number(out, 3);
    char tag;
    if (fflush(out) < 0 || !receive(wire, &tag, 1) || tag != 'p')
        return false;
    size_t size;
    char *input = packet(wire, &size);
    if (!input)
        return false;
    bool valid = password && size == strlen(password) + 1 && !input[size - 1];
    if (valid) {
        valid = CRYPTO_memcmp(input, password, size - 1) == 0;
    }
    explicit_bzero(input, size);
    free(input);
    return valid;
}

static bool startup(DB *db, Wire *wire, FILE *out, bool tcp) {
    if (tcp) {
        unsigned char first;
        if (recv(wire->socket, &first, 1, MSG_PEEK) != 1)
            return false;
        if (first == 0x16 && !secure_channel(wire, true))
            return false;
    }
    bool requested = false;
    for (;;) {
        size_t len;
        char *data = packet(wire, &len);
        if (!data)
            return false;
        uint32_t version = 0;
        if (len >= 4)
            memcpy(&version, data, 4);
        version = ntohl(version);
        bool valid = len > 4 && !data[len - 1];
        if (tcp && !wire->tls && valid && (version >> 16) == 3) {
            free(data);
            error_response(out, "28000", "TLS required");
            return false;
        }
        if (tcp && valid && (version >> 16) == 3 && !authenticate(db, wire, out, data, len)) {
            free(data);
            error_response(out, "28P01", "authentication failed");
            return false;
        }
        free(data);
        if (len == 4 && (version == 80877103 || version == 80877104)) {
            if (wire->tls || requested)
                return false;
            bool upgrade = tcp && version == 80877103;
            if (version == 80877103)
                requested = true;
            fputc(upgrade ? 'S' : 'N', out);
            if (fflush(out) < 0 || (upgrade && !secure_channel(wire, false)))
                return false;
            continue;
        }
        if (!valid || (version >> 16) != 3)
            return false;
        if ((version & 0xffff) != 0) {
            message(out, 'v', 8);
            number(out, 0);
            number(out, 0);
        }
        break;
    }
    message(out, 'R', 4);
    number(out, 0);
    parameter(out, "server_version", TUPLEPHANT_VERSION " (Tuplephant)");
    parameter(out, "client_encoding", "UTF8");
    parameter(out, "server_encoding", "UTF8");
    parameter(out, "standard_conforming_strings", "on");
    parameter(out, "integer_datetimes", "on");
    return true;
}

static void columns(void *ctx, int n, const char **names, Type *types) {
    FILE *out = ctx;
    uint32_t size = 2;
    for (int i = 0; i < n; i++)
        size += strlen(names[i]) + 19;
    message(out, 'T', size);
    short_int(out, n);
    for (int i = 0; i < n; i++) {
        string(out, names[i]);
        number(out, 0);
        short_int(out, 0);
        number(out, types[i] == REAL      ? 701
                    : types[i] == INTEGER ? 20
                    : types[i] == BOOLEAN ? 16
                                          : 25);
        short_int(out, types[i] == REAL      ? 8
                       : types[i] == INTEGER ? 8
                       : types[i] == BOOLEAN ? 1
                                             : UINT16_MAX);
        number(out, UINT32_MAX);
        short_int(out, 0);
    }
}
static void row(void *ctx, int n, const Value *values) {
    FILE *out = ctx;
    char numbers[MAX_FIELDS][32];
    const char *fields[MAX_FIELDS] = {0};
    uint32_t size = 2 + 4 * n;
    for (int i = 0; i < n; i++) {
        Value v = values[i];
        if (v.type == NIL)
            continue;
        if (v.type == REAL) {
            snprintf(numbers[i], sizeof numbers[i], "%.17g", v.real);
            fields[i] = numbers[i];
        } else if (v.type == INTEGER) {
            snprintf(numbers[i], sizeof numbers[i], "%" PRId64, v.number);
            fields[i] = numbers[i];
        } else if (v.type == BOOLEAN)
            fields[i] = v.number ? "t" : "f";
        else
            fields[i] = v.text;
        size += strlen(fields[i]);
    }
    message(out, 'D', size);
    short_int(out, n);
    for (int i = 0; i < n; i++) {
        if (!fields[i])
            number(out, UINT32_MAX);
        else {
            size_t len = strlen(fields[i]);
            number(out, len);
            fwrite(fields[i], 1, len, out);
        }
    }
}

static char *skip_trivia(char *s) {
    for (;;) {
        while (*s == ';' || isspace((unsigned char)*s))
            s++;
        if (strncmp(s, "--", 2))
            return s;
        while (*s && *s != '\n')
            s++;
    }
}
static bool keyword(char *s, const char *name) {
    size_t n = strlen(name);
    return !strncasecmp(s, name, n) && !isalnum((unsigned char)s[n]) && s[n] != '_';
}
static void simple_query(DB *db, FILE *out, char *s) {
    bool implicit = false, any = false;
    while (*(s = skip_trivia(s))) {
        char *end = statement_end(s);
        if (end)
            *end++ = 0;
        bool more = end && *skip_trivia(end);
        bool begin = keyword(s, "begin");
        if (!db->transaction && more && !begin && !keyword(s, "commit") &&
            !keyword(s, "rollback")) {
            if (!sql(db, "BEGIN"))
                goto failed;
            implicit = true;
        }
        // BEGIN inside a multi-statement message promotes its implicit block.
        if (implicit && begin && !*skip_trivia(s + 5)) {
            implicit = false;
            strcpy(db->tag, "BEGIN");
        } else if (!sql(db, s))
            goto failed;
        if (!db->transaction)
            implicit = false;
        any = true;
        message(out, 'C', strlen(db->tag) + 1);
        string(out, db->tag);
        if (!more)
            break;
        s = end;
    }
    if (!any)
        message(out, 'I', 0);
    if (implicit && !sql(db, "COMMIT"))
        goto failed;
    return;
failed:
    error_response(out, sqlstate(db), db->error);
    if (implicit && db->transaction)
        sql(db, "ROLLBACK");
}

// Extended query subset. Keep SQL separate from values throughout binding.
// One portal at a time, 16 statement slots, text parameters and output.
typedef struct {
    char name[64];
    char *sql;
    uint32_t oid[MAX_PARAMS];
    unsigned count;
} Prepared;
typedef struct {
    Prepared stmts[16], *bound;
    char portal[64];
    char *values;
    bool describe, done;
} Protocol;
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

static Prepared *find_statement(Protocol *state, const char *name, bool create) {
    Prepared *empty = NULL;
    for (unsigned i = 0; i < 16; i++) {
        Prepared *p = &state->stmts[i];
        if (!p->sql)
            empty = p;
        else if (!strcmp(p->name, name))
            return p;
    }
    return create ? empty : NULL;
}
static bool parse_statement(Protocol *state, Cursor *c) {
    char *name = read_string(c), *source = read_string(c);
    unsigned n = read_int(c, 2);
    Prepared *p = find_statement(state, name, true);
    if (!p || strlen(name) >= sizeof p->name || n > MAX_PARAMS || (p->sql && *name))
        return false;
    Prepared next = {.count = n};
    for (unsigned i = 0; i < n; i++)
        next.oid[i] = read_int(c, 4);
    if (!complete(c) || !(next.sql = strdup(source)))
        return false;
    strcpy(next.name, name);
    if (state->bound == p)
        state->bound = NULL;
    free(p->sql);
    *p = next;
    return true;
}
static bool text_formats(Cursor *c, unsigned *count) {
    *count = read_int(c, 2);
    if (*count > MAX_FIELDS)
        return false;
    for (unsigned i = 0; i < *count; i++)
        if (read_int(c, 2))
            return false;
    return !c->bad;
}
static bool bind_portal(DB *db, Protocol *state, Cursor *c) {
    char *portal = read_string(c);
    Prepared *p = find_statement(state, read_string(c), false);
    unsigned formats;
    if (!p || strlen(portal) >= sizeof state->portal || !text_formats(c, &formats))
        return false;
    unsigned n = read_int(c, 2);
    if (n > MAX_PARAMS || (p->count && p->count != n) || (formats > 1 && formats != n))
        return false;
    free(state->values);
    state->bound = NULL;
    char *dest = state->values = malloc((size_t)(c->end - c->p) + 1);
    if (!dest)
        return false;
    for (unsigned i = 0; i < n; i++) {
        uint32_t len = read_int(c, 4);
        db->params[i] = (Value){0};
        if (len == UINT32_MAX)
            continue;
        if (len > (size_t)(c->end - c->p) || memchr(c->p, 0, len))
            return false;
        memcpy(dest, c->p, len);
        c->p += len;
        dest[len] = 0;
        db->params[i] = (Value){.type = TEXT, .text = dest};
        dest += len + 1;
    }
    if (!text_formats(c, &formats) || !complete(c))
        return false;
    strcpy(state->portal, portal);
    state->bound = p;
    state->describe = state->done = false;
    if (!p->count)
        p->count = n;
    return true;
}
typedef struct {
    FILE *out;
    bool describe, rows;
} Response;
static void result_columns(void *ctx, int n, const char **names, Type *types) {
    Response *r = ctx;
    r->rows = true;
    if (r->describe)
        columns(r->out, n, names, types);
}
static void result_row(void *ctx, int n, const Value *values) {
    row(((Response *)ctx)->out, n, values);
}
static bool extended(DB *db, FILE *out, Protocol *state, char tag, Cursor c) {
    if (tag == 'H' && complete(&c))
        return true;
    if (tag == 'P' && parse_statement(state, &c)) {
        message(out, '1', 0);
        return true;
    }
    if (tag == 'B' && bind_portal(db, state, &c)) {
        message(out, '2', 0);
        return true;
    }
    if (tag == 'D' || tag == 'C') {
        unsigned kind = read_int(&c, 1);
        const char *name = read_string(&c);
        if (!complete(&c))
            goto invalid;
        if (kind == 'S') {
            Prepared *p = find_statement(state, name, false);
            if (!p)
                goto invalid;
            if (tag == 'D') {
                message(out, 't', 2 + 4 * p->count);
                short_int(out, p->count);
                for (unsigned i = 0; i < p->count; i++)
                    number(out, p->oid[i]);
                message(out, 'n', 0);
                return true;
            }
            if (state->bound == p)
                state->bound = NULL;
            free(p->sql);
            p->sql = NULL;
        } else if (kind == 'P' && state->bound && !strcmp(name, state->portal)) {
            if (tag == 'D') {
                state->describe = true;
                return true;
            }
            state->bound = NULL;
        } else
            goto invalid;
        message(out, '3', 0);
        return true;
    }
    if (tag == 'E') {
        const char *name = read_string(&c);
        if (read_int(&c, 4) || !complete(&c) || !state->bound || state->done ||
            strcmp(name, state->portal))
            goto invalid;
        state->done = true;
        Response reply = {.out = out, .describe = state->describe};
        db->output = (Output){&reply, result_columns, result_row};
        Prepared *p = state->bound;
        db->nparams = p->count;
        for (unsigned i = 0; i < p->count; i++) {
            uint32_t oid = p->oid[i];
            db->param_types[i] = oid == 16                             ? BOOLEAN
                                 : oid == 20 || oid == 21 || oid == 23 ? INTEGER
                                 : oid == 700 || oid == 701            ? REAL
                                                                       : TEXT;
        }
        bool ok = sql(db, p->sql);
        db->nparams = 0;
        db->output = (Output){out, columns, row};
        if (!ok) {
            error_response(out, sqlstate(db), db->error);
            return false;
        }
        if (reply.describe && !reply.rows)
            message(out, 'n', 0);
        if (!db->tag[0])
            message(out, 'I', 0);
        else {
            message(out, 'C', strlen(db->tag) + 1);
            string(out, db->tag);
        }
        return true;
    }
invalid:
    error_response(out, "0A000", "invalid or unsupported extended query message");
    if (db->transaction) {
        discard(db);
        unlock_to(db, saved_locks(db));
        db->failed = true;
    }
    return false;
}

static void protocol(DB *db, Wire *wire, FILE *out, Protocol *state) {
    bool ready = true, ignore = false;
    for (;;) {
        if (ready) {
            message(out, 'Z', 1);
            fputc(db->failed ? 'E' : db->transaction ? 'T' : 'I', out);
            ready = false;
        }
        if (fflush(out) < 0)
            return;
        char tag;
        if (!receive(wire, &tag, 1) || tag == 'X')
            return;
        size_t len;
        char *data = packet(wire, &len);
        if (!data)
            return;
        if (tag == 'S') {
            ready = true;
            ignore = false;
        } else if (!ignore) {
            if (tag == 'Q' && len && strlen(data) == len - 1) {
                simple_query(db, out, data);
                ready = true;
            } else if (!extended(db, out, state, tag, (Cursor){data, data + len, false}))
                ignore = true;
        }
        free(data);
    }
}

static void session(DB *db, const char *path, Wire *wire, FILE *out, bool tcp) {
    // Limit unauthenticated sessions, including stalled TLS handshakes.
    alarm(15);
    if (!startup(db, wire, out, tcp))
        return;
    alarm(0);
    if (setjmp(db->recover)) {
        error_response(out, "58030", db->error);
        return;
    }
    open_store(db, path);
    db->output = (Output){out, columns, row};
    Protocol state = {0};
    protocol(db, wire, out, &state);
    for (unsigned i = 0; i < 16; i++)
        free(state.stmts[i].sql);
    free(state.values);
}

static bool verify_store(const char *path) {
    DB *db = calloc(1, sizeof *db);
    if (!db)
        return false;
    db->store.fd = -1;
    if (setjmp(db->recover)) {
        fprintf(stderr, "ERROR: %s\n", db->error);
        close_store(db);
        free(db);
        return false;
    }
    open_store(db, path);
    close_store(db);
    free(db);
    return true;
}

static volatile sig_atomic_t stopping;
static void stop(int sig) {
    (void)sig;
    stopping = 1;
}

static int accept_clients(const char *path, int listener, const char *label, SSL_CTX *context);
int serve(const char *path, const char *dir) {
    struct stat st;
    if (lstat(dir, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 077)) {
        fprintf(stderr, "Use a private socket directory owned by this user (mode 0700)\n");
        return 1;
    }
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int n = snprintf(address.sun_path, sizeof address.sun_path, "%s/.s.PGSQL.5432", dir);
    if (n < 0 || (size_t)n >= sizeof address.sun_path) {
        fprintf(stderr, "Socket path too long\n");
        return 1;
    }
    if (!verify_store(path))
        return 1;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    umask(0077);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof address) < 0) {
        perror("bind");
        if (listener >= 0)
            close(listener);
        return 1;
    }
    return accept_clients(path, listener, address.sun_path, NULL);
}
int listen_tcp(const char *path, const char *port) {
    char *end;
    long n = strtol(port, &end, 10);
    const char *writer = getenv("TUPLEPHANT_WRITER_PASSWORD"),
               *reader = getenv("TUPLEPHANT_READER_PASSWORD");
    if (*end || n < 0 || n > 65535 || (!writer && !reader) || (writer && strlen(writer) < 16) ||
        (reader && strlen(reader) < 16) || (reader && writer && !strcmp(reader, writer))) {
        fprintf(stderr, "Use a valid port and distinct role passwords of at least 16 bytes\n");
        return 1;
    }
    SSL_CTX *ctx = tls_context();
    if (!ctx)
        return 1;
    if (!verify_store(path)) {
        SSL_CTX_free(ctx);
        return 1;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(n)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t size = sizeof addr;
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, size) ||
        getsockname(fd, (struct sockaddr *)&addr, &size)) {
        perror("listen");
        if (fd >= 0)
            close(fd);
        SSL_CTX_free(ctx);
        return 1;
    }
    char label[48];
    snprintf(label, sizeof label, "127.0.0.1:%u", ntohs(addr.sin_port));
    int status = accept_clients(path, fd, label, ctx);
    SSL_CTX_free(ctx);
    return status;
}
static int accept_clients(const char *path, int listener, const char *label, SSL_CTX *context) {
    bool tcp = context != NULL;
    struct sigaction sa = {.sa_handler = stop};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    if (listen(listener, 16) < 0) {
        perror("listen");
        if (!tcp)
            unlink(label);
        close(listener);
        return 1;
    }
    fprintf(stderr, "Tuplephant listening on %s\n", label);
    while (!stopping) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(listener);
            signal(SIGINT, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            DB *db = calloc(1, sizeof *db);
            Wire wire = {.socket = fd, .context = context};
            FILE *out = wire_output(&wire);
            if (!db || !out)
                _exit(1);
            db->store.fd = -1;
            session(db, path, &wire, out, tcp);
            close_store(db);
            free(db);
            fclose(out);
            close_channel(&wire);
            _exit(0);
        }
        if (pid < 0)
            perror("fork");
        close(fd);
    }
    close(listener);
    if (!tcp)
        unlink(label);
    return stopping ? 0 : 1;
}
