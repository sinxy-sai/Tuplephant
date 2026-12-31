#include "src/tuplephant.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *const sql_prompt = "tuplephant> ";

static void usage(FILE *out, const char *program) {
    fprintf(out,
            "Tuplephant — a single-node relational database\n\n"
            "Usage:\n"
            "  %s --sql DATABASE            Run SQL interactively or from stdin\n"
            "  %s --listen DATABASE PORT    Listen on authenticated loopback TCP\n"
            "  %s --serve DATABASE DIR      Listen on a private Unix socket\n"
            "  %s --check DATABASE          Verify the committed file without writing\n"
            "  %s --checkpoint DATABASE     Compact the committed log in place\n"
            "  %s --import-csv FILE TABLE   Import CSV with header from stdin\n"
            "  %s --export-csv FILE TABLE   Export CSV with header to stdout\n"
            "  %s --backup SOURCE NEW_FILE  Copy a committed snapshot\n"
            "  %s --export-legacy DATABASE  Write legacy rows to stdout as SQL\n"
            "  %s DATABASE                  Detect SQL or legacy format\n",
            program, program, program, program, program, program, program, program, program,
            program);
}

static void headings(void *ctx, int n, const char **names, Type *types) {
    (void)ctx;
    (void)types;
    for (int i = 0; i < n; i++)
        printf("%s%s", i ? " | " : "", names[i]);
    puts("");
}
static void print_values(void *ctx, int n, const Value *v) {
    (void)ctx;
    for (int i = 0; i < n; i++) {
        if (i)
            printf(" | ");
        switch (v[i].type) {
        case NIL:
            printf("NULL");
            break;
        case REAL:
            printf("%.17g", v[i].real);
            break;
        case INTEGER:
            printf("%" PRId64, v[i].number);
            break;
        case BOOLEAN:
            printf("%s", v[i].number ? "true" : "false");
            break;
        case TEXT:
            printf("%s", v[i].text);
            break;
        }
    }
    puts("");
}

static bool run(DB *db, const char *cmd) {
    if (!sql(db, cmd)) {
        fprintf(stderr, "ERROR: %s\n", db->error);
        return false;
    }
    if (db->tag[0])
        puts(db->tag);
    return true;
}

static bool start(DB *db, const char *path) {
    if (setjmp(db->recover)) {
        fprintf(stderr, "ERROR: %s\n", db->error);
        return false;
    }
    open_store(db, path);
    return true;
}

static int shell(DB *db, char *line) {
    db->output = (Output){NULL, headings, print_values};
    char *pending = NULL;
    size_t size = 0;
    bool ok = true;
    for (;;) {
        if (!line) {
            if (isatty(STDIN_FILENO))
                fputs(pending ? "... " : sql_prompt, stdout);
            fflush(stdout);
            size_t cap = 0;
            if (getline(&line, &cap, stdin) < 0) {
                if (pending && !run(db, pending))
                    ok = false;
                free(line);
                break;
            }
        }
        size_t n = strlen(line);
        if (!pending &&
            (!strcmp(line, ".exit\n") || !strcmp(line, ".exit") || !strcmp(line, "\\q\n"))) {
            free(line);
            break;
        }
        char *tmp = realloc(pending, size + n + 1);
        if (!tmp) {
            free(line);
            ok = false;
            break;
        }
        pending = tmp;
        memcpy(pending + size, line, n + 1);
        free(line);
        line = NULL;
        char *start = pending, *end;
        while ((end = statement_end(start))) {
            *end = 0;
            if (!run(db, start))
                ok = false;
            start = end + 1;
        }
        while (isspace((unsigned char)*start))
            start++;
        if (!strncmp(start, "--", 2)) {
            char *newline = strchr(start, '\n');
            if (!newline || !newline[1])
                *start = 0;
        }
        size = strlen(start);
        if (size)
            memmove(pending, start, size + 1);
        else {
            free(pending);
            pending = NULL;
        }
    }
    free(pending);
    return ok && !ferror(stdin) ? 0 : 1;
}

static bool legacy_command(const char *line) {
    return !strncmp(line, ".btree", 6) || !strncmp(line, ".constants", 10) ||
           (!strncmp(line, "insert ", 7) && strncasecmp(line + 7, "into", 4)) ||
           (!strncmp(line, "select", 6) && strspn(line + 6, " \r\n\t") == strlen(line + 6));
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("Tuplephant " TUPLEPHANT_VERSION);
        return 0;
    }
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout, argv[0]);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--check"))
        return verify(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--checkpoint"))
        return checkpoint(argv[2]);
    if (argc == 4 && (!strcmp(argv[1], "--import-csv") || !strcmp(argv[1], "--export-csv")))
        return csv(argv[2], argv[3], !strcmp(argv[1], "--import-csv"));
    if (argc == 4 && !strcmp(argv[1], "--backup"))
        return backup(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--listen"))
        return listen_tcp(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "--serve"))
        return serve(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "--export-legacy"))
        return export_legacy(argv[2]);
    bool force = argc == 3 && !strcmp(argv[1], "--sql");
    if (argc != 2 && !force) {
        usage(stderr, argv[0]);
        return 1;
    }
    const char *path = argv[argc - 1];
    char *line = NULL;
    if (!force) {
        FILE *f = fopen(path, "rb");
        if (!f && errno != ENOENT) {
            perror(path);
            return 1;
        }
        int first = f ? fgetc(f) : EOF;
        if (f)
            fclose(f);
        if (first == 0 || first == 1)
            return legacy_main(path, NULL);
        if (first == EOF) {
            size_t cap = 0;
            fputs(isatty(STDIN_FILENO) ? sql_prompt : "db > ", stdout);
            fflush(stdout);
            if (getline(&line, &cap, stdin) < 0) {
                free(line);
                return ferror(stdin) ? 1 : 0;
            }
            if (legacy_command(line))
                return legacy_main(path, line);
        }
    }
    DB *db = calloc(1, sizeof *db);
    if (!db) {
        free(line);
        return 1;
    }
    db->store.fd = -1;
    int status = 1;
    if (start(db, path))
        status = shell(db, line);
    else
        free(line);
    close_store(db);
    free(db);
    return status;
}
