#include "pgwire.h"
#include "transport.h"
#include "tuplephant.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <openssl/rand.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

// PostgreSQL v3 with text and binary results. Unix access uses directory permissions.
// Loopback TCP requires an enabled role and a dedicated local password.
#define MAX_MESSAGE (1024 * 1024)
char *packet(Wire *wire, size_t *size) {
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

void short_int(FILE *out, uint16_t n) {
    n = htons(n);
    fwrite(&n, 2, 1, out);
}
void number(FILE *out, uint32_t n) {
    n = htonl(n);
    fwrite(&n, 4, 1, out);
}
void string(FILE *out, const char *s) {
    fwrite(s, 1, strlen(s) + 1, out);
}
void message(FILE *out, char type, uint32_t size) {
    fputc(type, out);
    number(out, size + 4);
}
void error_response(FILE *out, const char *code, const char *text) {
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

static bool startup_options(DB *db, char *data, size_t len) {
    char *end = data + len;
    for (char *p = data + 4; p < end && *p;) {
        char *key = p;
        p += strlen(p) + 1;
        if (p >= end)
            return false;
        if (!strcmp(key, "user")) {
            if (strlen(p) >= sizeof db->username)
                return false;
            strcpy(db->username, p);
        } else if (!strcmp(key, "database"))
            snprintf(db->database, sizeof db->database, "%.63s", p);
        else if (!strcmp(key, "application_name"))
            snprintf(db->application, sizeof db->application, "%.63s", p);
        else if (!strcmp(key, "client_encoding") && strcasecmp(p, "UTF8") && strcasecmp(p, "UTF-8"))
            return false;
        p += strlen(p) + 1;
    }
    return true;
}
static bool authenticate(DB *db, Wire *wire, FILE *out) {
    const char *user = db->username;
    db->readonly = !strcmp(user, "reader");
    const char *auth = getenv("TUPLEPHANT_AUTH");
    if (!auth || strcmp(auth, "password"))
        return scram_login(wire, out, user);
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
        if (len == 12 && version == 80877102) {
            // CancelRequest carries a backend PID and a random 32-bit key.
            // Only the listener, which owns the child list, can dispatch it.
            send(wire->control, data + 4, 8, MSG_NOSIGNAL);
            free(data);
            return false;
        }
        bool valid = len > 4 && !data[len - 1];
        if (tcp && !wire->tls && valid && (version >> 16) == 3) {
            free(data);
            error_response(out, "28000", "TLS required");
            return false;
        }
        if (valid && (version >> 16) == 3 && !startup_options(db, data, len)) {
            free(data);
            error_response(out, "22023", "invalid startup options, UTF8 required");
            return false;
        }
        if (tcp && valid && (version >> 16) == 3 && !authenticate(db, wire, out)) {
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
    parameter(out, "session_authorization", db->username);
    parameter(out, "application_name", db->application);
    parameter(out, "DateStyle", "ISO, MDY");
    parameter(out, "TimeZone", "UTC");
    parameter(out, "IntervalStyle", "postgres");
    parameter(out, "is_superuser", "off");
    parameter(out, "in_hot_standby", "off");
    message(out, 'K', 8);
    number(out, getpid());
    number(out, wire->secret);
    return true;
}

void pg_fields(FILE *out, int n, const char **names, Type *types, const bool *formats) {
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
        short_int(out, formats && formats[i]);
    }
}
static void columns(void *ctx, int n, const char **names, Type *types) {
    pg_fields(ctx, n, names, types, NULL);
}
void pg_row(FILE *out, char tag, int n, const Value *values, const bool *formats) {
    uint32_t lengths[MAX_FIELDS] = {0};
    char numbers[MAX_FIELDS][32];
    const char *fields[MAX_FIELDS] = {0};
    uint32_t size = 2 + 4 * n;
    for (int i = 0; i < n; i++) {
        Value v = values[i];
        if (v.type == NIL)
            continue;
        if (formats && formats[i] && v.type != TEXT) {
            uint64_t bits;
            memcpy(&bits, &v.number, 8);
            unsigned len = v.type == BOOLEAN ? 1 : 8;
            for (unsigned j = 0; j < len; j++)
                numbers[i][len - j - 1] = (char)(bits >> (8 * j));
            fields[i] = numbers[i];
            lengths[i] = len;
            size += len;
            continue;
        }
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
        lengths[i] = strlen(fields[i]);
        size += lengths[i];
    }
    message(out, tag, size);
    short_int(out, n);
    for (int i = 0; i < n; i++) {
        if (!fields[i])
            number(out, UINT32_MAX);
        else {
            size_t len = lengths[i];
            number(out, len);
            fwrite(fields[i], 1, len, out);
        }
    }
}

static void row(void *ctx, int n, const Value *values) {
    pg_row(ctx, 'D', n, values, NULL);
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
        if (tag == 'S' && !len) {
            sync_protocol(db, out, state, ignore);
            ready = true;
            ignore = false;
        } else if (!ignore) {
            if (tag == 'Q' && len && strlen(data) == len - 1) {
                forget_unnamed(state);
                simple_query(db, out, data);
                sync_protocol(db, out, state, false);
                ready = true;
            } else if (!extended(db, out, state, tag, data, len))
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
    db->wire = wire;
    db->pg_output = out;
    db->output = (Output){out, columns, row};
    Protocol *state = new_protocol();
    if (!state)
        return;
    protocol(db, wire, out, state);
    end_protocol(state);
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

static void request_cancel(int sig) {
    (void)sig;
    cancelled = 1;
}
typedef struct {
    pid_t pid;
    uint32_t key;
} Backend;
#define CONNECTIONS 128
// Reap only here. A PID cannot be recycled between matching the key
// and signalling our child because no other process can reap it.
static int poll_clients(int listener, int channel, Backend *sessions) {
    for (unsigned i = 0; i < CONNECTIONS; i++) {
        pid_t pid = sessions[i].pid;
        if (pid > 0 && waitpid(pid, NULL, WNOHANG) == pid)
            sessions[i] = (Backend){0};
    }
    struct pollfd fds[] = {{.fd = listener, .events = POLLIN}, {.fd = channel, .events = POLLIN}};
    int result = poll(fds, 2, 250);
    if (result <= 0)
        return result;
    if (fds[1].revents & POLLIN) {
        uint32_t request[2];
        if (recv(channel, request, sizeof request, 0) == sizeof request) {
            for (unsigned i = 0; i < CONNECTIONS; i++) {
                Backend b = sessions[i];
                if (b.pid > 0 && (uint32_t)b.pid == ntohl(request[0]) &&
                    b.key == ntohl(request[1])) {
                    kill(b.pid, SIGUSR1);
                    break;
                }
            }
        }
    }
    return !!(fds[0].revents & POLLIN);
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
    const char *auth = getenv("TUPLEPHANT_AUTH");
    if (!auth || !strcmp(auth, "scram-sha-256")) {
        if (!prepare_scram(writer, reader)) {
            fprintf(stderr, "Cannot initialize SCRAM authentication\n");
            return 1;
        }
        unsetenv("TUPLEPHANT_WRITER_PASSWORD");
        unsetenv("TUPLEPHANT_READER_PASSWORD");
    } else if (strcmp(auth, "password")) {
        fprintf(stderr, "Use scram-sha-256 or password for TUPLEPHANT_AUTH\n");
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
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_IGN);
    if (listen(listener, 16) < 0) {
        perror("listen");
        if (!tcp)
            unlink(label);
        close(listener);
        return 1;
    }
    int control[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, control)) {
        close(listener);
        if (!tcp)
            unlink(label);
        return 1;
    }
    Backend sessions[CONNECTIONS] = {0};
    fprintf(stderr, "Tuplephant listening on %s\n", label);
    while (!stopping) {
        int ready = poll_clients(listener, control[0], sessions);
        if (!ready || (ready < 0 && errno == EINTR))
            continue;
        if (ready < 0)
            break;
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            break;
        }
        int slot = 0;
        while (slot < CONNECTIONS && sessions[slot].pid)
            slot++;
        uint32_t key;
        if (slot == CONNECTIONS || RAND_bytes((unsigned char *)&key, sizeof key) != 1) {
            close(fd);
            continue;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(listener);
            close(control[0]);
            struct sigaction cancel_action = {.sa_handler = request_cancel};
            sigemptyset(&cancel_action.sa_mask);
            sigaction(SIGUSR1, &cancel_action, NULL);
            signal(SIGINT, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            DB *db = calloc(1, sizeof *db);
            Wire wire = {.socket = fd, .context = context, .control = control[1], .secret = key};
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
        else
            sessions[slot] = (Backend){pid, key};
        close(fd);
    }
    close(control[0]);
    close(control[1]);
    close(listener);
    if (!tcp)
        unlink(label);
    return stopping ? 0 : 1;
}
