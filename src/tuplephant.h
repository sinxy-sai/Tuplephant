#ifndef TUPLEPHANT_H
#define TUPLEPHANT_H
#include "version.h"
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define PAGE_BYTES 4096
#define CACHE_SIZE 64
#define NAME_LEN 32
#define MAX_COLS 24
#define MAX_TABLES 96
#define MAX_FIELDS 96
#define MAX_PARAMS 64

typedef enum { NIL, INTEGER, TEXT, BOOLEAN, REAL } Type;
typedef struct {
    Type type;
    union {
        int64_t number;
        double real;
    };
    const char *text;
} Value;

typedef struct {
    char name[NAME_LEN];
    uint16_t width;
    uint8_t type, required, unique, ref_col;
    uint32_t ref_table;
    char index[NAME_LEN];
} Column;

typedef struct {
    uint8_t n, unique, fields[8];
} IndexKey;

typedef struct {
    char name[NAME_LEN];
    uint32_t first, last, count, primary;
    Column cols[MAX_COLS];
    uint32_t indexes[MAX_COLS];
    IndexKey keys[MAX_COLS];
    struct {
        uint8_t type;
        char data[63];
    } defaults[MAX_COLS];
    uint32_t analyzed, cardinality[MAX_COLS];
} Schema;

typedef struct {
    uint32_t count, free_head;
    uint32_t tables[MAX_TABLES];
    uint32_t next_lo, next_hi, ddl_epoch;
} Catalog;

typedef struct {
    uint16_t offset, size;
} Slot;
typedef struct {
    uint32_t next;
    uint16_t count, end;
} HeapHeader;

typedef struct {
    uint32_t page;
    uint16_t slot;
} Tid;
#define LEAVES (PAGE_BYTES / sizeof(uint32_t) - 1)
#define ENTRIES (PAGE_BYTES / sizeof(Tid))
typedef struct {
    uint32_t count, leaves[LEAVES];
} Directory;

typedef struct {
    Tid high;
    uint32_t child, rows;
} Branch;
#define TREE_MAGIC 0x42545033u
#define FANOUT 240
typedef struct {
    uint32_t count, magic, level, used;
    Branch items[FANOUT + 1];
} IndexNode;
typedef union {
    IndexNode node;
    Directory directory;
    Tid entries[ENTRIES];
    Catalog catalog;
    Schema schema;
    HeapHeader heap;
    unsigned char bytes[PAGE_BYTES];
} Page;
_Static_assert(sizeof(Page) == PAGE_BYTES && sizeof(Column) == 76, "unexpected page layout");

typedef struct {
    off_t offset;
    Page *dirty;
    uint32_t heap_table;
    bool fresh;
} Mapping;
typedef struct {
    int fd;
    off_t revision;
    uint32_t count, committed, capacity;
    Mapping *map;
    unsigned hand;
    int64_t hits, misses;
    struct {
        off_t offset;
        bool recent;
        Page data;
    } cache[CACHE_SIZE];
} Store;

typedef struct Arena Arena;
typedef struct DB DB;
typedef struct {
    void *context;
    void (*columns)(void *, int, const char **, Type *);
    void (*row)(void *, int, const Value *);
} Output;

typedef struct Savepoint Savepoint;
void clear_marks(DB *db);
void savepoint(DB *db, const char *name);
void unwind(DB *db, const char *name, bool restore);
typedef enum { SERIALIZABLE, REPEATABLE_READ, READ_COMMITTED } Isolation;
#define LOCAL_ROW (UINT64_C(1) << 61)
#define LEGACY_ROW (UINT64_C(1) << 60)
#define PENDING (UINT64_C(1) << 63)
typedef struct {
    uint64_t id, generation, previous;
} Version;
typedef struct Delta Delta;
Delta *capture_writes(DB *db);
void restore_writes(DB *db, Delta *writes);
void publish_versions(DB *db);
void prune_versions(DB *db, Page *page);
void base_image(DB *db, uint32_t id, Page *page);
void refresh_statement(DB *db);
Version row_version(DB *db, Tid tid);
void check_chain(DB *db, Tid tid);
Version next_version(DB *db, Tid tid);

typedef struct LockEvent LockEvent;
typedef enum { WAIT, NO_WAIT, SKIP_LOCKED } WaitPolicy;
typedef enum { KEY_SHARE, ROW_SHARE, NO_KEY_UPDATE, ROW_UPDATE } LockMode;
void schema_lock(DB *db, bool exclusive, WaitPolicy policy);
bool row_lock(DB *db, Tid tid, LockMode mode, WaitPolicy policy);
void unlock_to(DB *db, unsigned depth);
void retry_locks(DB *db, unsigned depth);
void finish_retry(DB *db, unsigned depth);
unsigned saved_locks(DB *db);
void checkpoint_guard(DB *db);
const off_t *recheck_locks(DB *db, bool locking_read);
void validate_target(DB *db, const off_t *latest, Tid tid);
const Page *read_image(DB *db, off_t offset);
const char *sqlstate(const DB *db);

struct DB {
    LockEvent *events;
    unsigned buckets[4096], held, lock_capacity, lock_timeout;
    bool retry;
    Savepoint *marks;
    size_t saved_bytes;
    bool ddl, readonly, describing, tx_control, tx_readonly;
    char username[64], database[64], application[64];
    Isolation isolation;
    uint64_t local_id;
    unsigned nparams;
    Value params[MAX_PARAMS];
    Type param_types[MAX_PARAMS];
    Store store;
    bool transaction, failed, locked;
    FILE *spool, *pg_output;
    struct Wire *wire;
    Arena *arena;
    size_t temporary;
    jmp_buf recover;
    char error[256], tag[64];
    Output output;
};

_Noreturn void fail(DB *db, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
extern volatile sig_atomic_t cancelled;
void check_cancel(DB *db);
void *reserve(DB *db, size_t bytes);
typedef struct {
    Arena *block;
    size_t left, bytes;
} Mark;
Mark mark_memory(DB *db);
void rewind_memory(DB *db, Mark mark);
void release_all(DB *db);
int csv(const char *path, const char *table, bool load);
void open_existing(DB *db, const char *path, bool writable);
void open_store(DB *db, const char *path);
void refresh(DB *db);
void discard(DB *db);
void commit(DB *db);
void close_store(DB *db);
// A read pointer is borrowed until the next page access. Dirty pages are
// private to the transaction and stay pinned until commit or rollback.
const Page *read_page(DB *db, uint32_t id);
Page *edit_page(DB *db, uint32_t id);
uint32_t new_page(DB *db);
void recycle_page(DB *db, uint32_t id);

typedef struct {
    uint32_t id;
    Schema schema;
} Table;
typedef struct {
    Table *table;
    Tid next;
    uint32_t visited, root, from, to;
} Scan;

Table lookup(DB *db, const char *name);
Table table_at(DB *db, uint32_t id);
int field(DB *db, const Schema *schema, const char *name);
void create_table(DB *db, Schema *s);
void drop_table(DB *db, Table table);
void fetch_row(DB *db, Table *t, Tid tid, Value *out);
void peek_row(DB *db, Table *t, Tid tid, Value *out);
void prepare_indexes(DB *db, Table *t);
void index_change(DB *db, Table *t, Value *row, Tid tid, bool add);
bool overwrite_row(DB *db, Table *t, Tid tid, Value *row, Version v);
void insert_version(DB *db, Table *table, Value *values, Version v);
Tid index_tid(DB *db, uint32_t root, unsigned position);
void release_index(DB *db, uint32_t root);
void define_index(DB *db, const char *name, Table *table, IndexKey key);
void index_fetch(DB *db, Table *t, uint32_t root, unsigned n, Value *row);
void check_constraints(DB *db, Table table);
bool scan_next(DB *db, Scan *scan, Value *values, Tid *tid);
void insert_row(DB *db, Table *table, Value *values);
void remove_row(DB *db, Table *t, Tid tid);
unsigned hash_value(unsigned hash, Value v);
int compare(Value a, Value b);
bool describe_sql(DB *db, const char *source);
bool sql(DB *db, const char *source);
int export_legacy(const char *path);
int verify(const char *path);
int checkpoint(const char *path);
int backup(const char *source, const char *target);
int listen_tcp(const char *path, const char *port);
int serve(const char *path, const char *dir);
int legacy_main(const char *filename, char *first_line);
char *statement_end(char *line);
#endif
