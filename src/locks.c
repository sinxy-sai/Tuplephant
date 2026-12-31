#include "tuplephant.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/time.h>

// Each connection has one process and one database descriptor. POSIX
// record locks use a disjoint range beyond EOF and need no lock files.
// The kernel supplies wait queues, cycle detection and exit cleanup.
#define LOCK_BASE (INT64_C(1) << 62)
#define BUCKETS 4096
struct LockEvent {
    off_t key;
    unsigned link;
    short type, prior;
    bool unused;
};
static volatile sig_atomic_t expired;
static void timeout(int sig) {
    (void)sig;
    expired = 1;
}

static int wait_on(DB *db, struct flock *lock) {
    struct sigaction previous, sa = {.sa_handler = timeout};
    struct itimerval timer = {0};
    expired = 0;
    if (db->lock_timeout) {
        sigemptyset(&sa.sa_mask);
        // Cover an alarm arriving just before the thread enters F_SETLKW.
        timer.it_interval.tv_usec = 50000;
        timer.it_value.tv_sec = db->lock_timeout / 1000;
        timer.it_value.tv_usec = (db->lock_timeout % 1000) * 1000;
        if (sigaction(SIGALRM, &sa, &previous) || setitimer(ITIMER_REAL, &timer, NULL))
            fail(db, "cannot arm lock timeout");
    }
    int result = -1;
    while (!cancelled && !expired) {
        result = fcntl(db->store.fd, F_SETLKW, lock);
        if (result == 0 || errno != EINTR)
            break;
    }
    int error = result < 0 ? errno : 0;
    if (db->lock_timeout) {
        setitimer(ITIMER_REAL, &(struct itimerval){0}, NULL);
        sigaction(SIGALRM, &previous, NULL);
    }
    if (result < 0)
        check_cancel(db);
    if (error == EDEADLK)
        fail(db, "deadlock detected, retry transaction");
    if (error && expired)
        fail(db, "lock timeout");
    return result;
}

static bool acquire(DB *db, uint64_t id, short type, WaitPolicy policy) {
    check_cancel(db);
    off_t key = LOCK_BASE + id;
    unsigned *head = &db->buckets[id % BUCKETS];
    short prior = F_UNLCK;
    for (unsigned j = *head; j; j = db->events[j - 1].link) {
        LockEvent e = db->events[j - 1];
        if (e.key != key)
            continue;
        db->events[j - 1].unused = false;
        if (e.type == F_WRLCK || type == e.type)
            return true;
        prior = e.type;
        break;
    }
    if (db->held == db->lock_capacity) {
        unsigned n = db->held ? db->held * 2 : 32;
        if (n > 4194304)
            fail(db, "too many locks");
        LockEvent *p = realloc(db->events, n * sizeof *p);
        if (!p)
            fail(db, "out of memory");
        db->events = p;
        db->lock_capacity = n;
    }
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_start = key, .l_len = 1};
    if (fcntl(db->store.fd, F_SETLK, &lock) < 0) {
        if (errno != EACCES && errno != EAGAIN)
            fail(db, "cannot acquire record lock");
        if (policy == SKIP_LOCKED)
            return false;
        if (policy == NO_WAIT)
            fail(db, "lock not available");
        if (wait_on(db, &lock) < 0)
            fail(db, "record lock wait failed");
    }
    db->events[db->held] = (LockEvent){key, *head, type, prior, false};
    *head = ++db->held;
    return true;
}
static void restore_lock(DB *db, LockEvent e) {
    struct flock lock = {.l_type = e.prior, .l_whence = SEEK_SET, .l_start = e.key, .l_len = 1};
    while (fcntl(db->store.fd, F_SETLK, &lock) < 0 && errno == EINTR) {
    }
}
void unlock_to(DB *db, unsigned depth) {
    while (db->held > depth) {
        LockEvent e = db->events[--db->held];
        restore_lock(db, e);
        db->buckets[(e.key - LOCK_BASE) % BUCKETS] = e.link;
    }
}

// Keep our place after waiting on a hot row. Dropping the lock between the
// snapshot refresh and the rescan would let another writer overtake us again.
// Mark just this statement's acquisitions, preserving prior savepoint depths.
void retry_locks(DB *db, unsigned depth) {
    for (unsigned i = depth; i < db->held; i++)
        db->events[i].unused = true;
}
void finish_retry(DB *db, unsigned depth) {
    unsigned total = db->held;
    // The new predicate or LIMIT may have chosen different rows. Undo only
    // unclaimed locks and rebuild the bucket links for this statement.
    while (db->held > depth) {
        LockEvent e = db->events[--db->held];
        if (e.unused)
            restore_lock(db, e);
        db->buckets[(e.key - LOCK_BASE) % BUCKETS] = e.link;
    }
    for (unsigned i = depth; i < total; i++) {
        LockEvent e = db->events[i];
        if (e.unused)
            continue;
        unsigned *head = &db->buckets[(e.key - LOCK_BASE) % BUCKETS];
        e.link = *head;
        db->events[db->held] = e;
        *head = ++db->held;
    }
}
void schema_lock(DB *db, bool exclusive, WaitPolicy policy) {
    acquire(db, 0, exclusive ? F_WRLCK : F_RDLCK, policy == SKIP_LOCKED ? NO_WAIT : policy);
}

bool row_lock(DB *db, Tid tid, LockMode mode, WaitPolicy policy) {
    Version v = row_version(db, tid);
    if (v.id & LOCAL_ROW)
        return true;
    if (!v.id || v.id >= LOCAL_ROW)
        fail(db, "invalid row identity");
    // Two independent bytes implement the four PostgreSQL conflict sets.
    // Every mode protects the key. Only UPDATE needs it exclusively.
    // SHARE and NO KEY UPDATE additionally protect the rest of the row.
    unsigned before = db->held;
    if (!acquire(db, v.id, mode == ROW_UPDATE ? F_WRLCK : F_RDLCK, policy))
        return false;
    if (mode == KEY_SHARE || mode == ROW_UPDATE)
        return true;
    if (acquire(db, LOCAL_ROW + v.id, mode == ROW_SHARE ? F_RDLCK : F_WRLCK, policy))
        return true;
    // SKIP LOCKED on the second byte must not keep a partial key lock.
    unlock_to(db, before);
    return false;
}

void checkpoint_guard(DB *db) {
    struct flock f = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = LOCK_BASE, .l_len = 1};
    if (fcntl(db->store.fd, F_GETLK, &f) < 0 || f.l_type != F_UNLCK)
        fail(db, "checkpoint blocked by active locks");
}
