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

// PostgreSQL v3, Simple Query messages, text results only. Access is
// controlled by the private socket directory, not the supplied user name.
#define MAX_MESSAGE (1024 * 1024)
static bool receive(int fd, void *buf, size_t n) {
    while (n) {
        ssize_t got = read(fd, buf, n);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return false;
        buf = (char *)buf + got;
        n -= got;
    }
    return true;
}
static char *packet(int fd, size_t *size) {
    uint32_t length;
    if (!receive(fd, &length, 4))
        return NULL;
    length = ntohl(length);
    if (length < 4 || length > MAX_MESSAGE)
        return NULL;
    *size = length - 4;
    char *data = malloc(*size + 1);
    if (!data)
        return NULL;
    if (!receive(fd, data, *size)) {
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

static bool startup(int fd, FILE *out) {
    for (;;) {
        size_t len;
        char *data = packet(fd, &len);
        if (!data)
            return false;
        uint32_t version = 0;
        if (len >= 4)
            memcpy(&version, data, 4);
        version = ntohl(version);
        bool valid = len > 4 && !data[len - 1];
        free(data);
        if (len == 4 && (version == 80877103 || version == 80877104)) {
            fputc('N', out);
            if (fflush(out) < 0)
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
    error_response(out, strstr(db->error, "serialization conflict") ? "40001" : "XX000", db->error);
    if (implicit && db->transaction)
        sql(db, "ROLLBACK");
}

static void session(DB *db, const char *path, int fd, FILE *out) {
    if (!startup(fd, out))
        return;
    if (setjmp(db->recover)) {
        error_response(out, "58030", db->error);
        return;
    }
    open_store(db, path);
    db->output = (Output){out, columns, row};
    bool syncing = false;
    for (;;) {
        if (!syncing) {
            message(out, 'Z', 1);
            fputc(db->failed ? 'E' : db->transaction ? 'T' : 'I', out);
        }
        if (fflush(out) < 0)
            return;
        char tag;
        if (!receive(fd, &tag, 1) || tag == 'X')
            return;
        size_t len;
        char *data = packet(fd, &len);
        if (!data)
            return;
        if (tag == 'S')
            syncing = false;
        else if (!syncing) {
            if (tag == 'Q' && len && strlen(data) == len - 1)
                simple_query(db, out, data);
            else {
                error_response(out, "0A000", "only the simple query protocol is supported");
                syncing = true;
                if (db->transaction) {
                    discard(db);
                    db->failed = true;
                }
            }
        }
        free(data);
    }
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
    struct sigaction sa = {.sa_handler = stop};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    if (listen(listener, 16) < 0) {
        perror("listen");
        unlink(address.sun_path);
        close(listener);
        return 1;
    }
    fprintf(stderr, "Tuplephant listening on %s\n", address.sun_path);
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
            FILE *out = fdopen(fd, "w");
            if (!db || !out)
                _exit(1);
            db->store.fd = -1;
            session(db, path, fd, out);
            close_store(db);
            free(db);
            fclose(out);
            _exit(0);
        }
        if (pid < 0)
            perror("fork");
        close(fd);
    }
    close(listener);
    unlink(address.sun_path);
    return stopping ? 0 : 1;
}
