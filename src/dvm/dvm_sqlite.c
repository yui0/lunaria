/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * android.database.sqlite on top of the host's own SQLite.
 *
 * Android's SQLiteDatabase is a thin Java layer over the platform SQLite, so
 * the honest model is the same: every database is a real sqlite3 handle, every
 * Cursor is the result set of a real statement, and SQL means what SQLite says
 * it means.  The library is the one the host already ships (libsqlite3 on
 * Linux, the system libsqlite3 on macOS, winsqlite3.dll on Windows) and is
 * opened at run time the way the Vulkan bridge opens libvulkan, so nothing is
 * added to the build and a host without it fails with an SQLiteException that
 * says so instead of answering from a database that is not there.
 *
 * Cursors are materialised when they are created, like Android's CursorWindow:
 * the statement is stepped to the end and each cell keeps its SQLite type, so
 * a Cursor outlives its statement and getInt()/getString() convert exactly as
 * the framework does.
 */

#include "dvm/dvm.h"
#include "dvm/dvm_internal.h"
#include "arm.h"
#include "arm_exec.h"
#include "lunaria_os.h"
#include <pthread.h>

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "luna_vm.h"

#ifdef _WIN32
#include <direct.h>
#define LUNA_MKDIR(p) _mkdir(p)
#else
#define LUNA_MKDIR(p) mkdir((p), 0771)
#endif

#define ARG(i) (((i) < nargs) ? args[i] : (union dvm_value){ 0 })
#define RETI(v) do { out->i = (int32_t)(v); return true; } while (0)
#define RETJ(v) do { out->j = (int64_t)(v); return true; } while (0)
#define RETL(v) do { out->l = (dvm_ref)(v); return true; } while (0)
#define RETV()  do { return true; } while (0)

#define DB_DESC     "Landroid/database/sqlite/SQLiteDatabase;"
#define CURSOR_DESC "Landroid/database/Cursor;"
#define STMT_DESC   "Landroid/database/sqlite/SQLiteStatement;"
#define QUERY_DESC  "Landroid/database/sqlite/SQLiteQuery;"
#define SESSION_DESC "Landroid/database/sqlite/SQLiteSession;"
#define LISTENER_DESC "Landroid/database/sqlite/SQLiteTransactionListener;"
#define CANCEL_DESC "Landroid/os/CancellationSignal;"

/* --- the host library ---------------------------------------------------- */

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;

enum {
  SQ_OK = 0, SQ_BUSY = 5, SQ_LOCKED = 6, SQ_NOMEM = 7, SQ_READONLY = 8,
  SQ_IOERR = 10, SQ_CORRUPT = 11, SQ_FULL = 13, SQ_CANTOPEN = 14,
  SQ_ABORT = 4, SQ_TOOBIG = 18, SQ_CONSTRAINT = 19, SQ_MISMATCH = 20,
  SQ_MISUSE = 21, SQ_RANGE = 25, SQ_NOTADB = 26, SQ_ROW = 100, SQ_DONE = 101,
  SQ_INTEGER = 1, SQ_FLOAT = 2, SQ_TEXT = 3, SQ_BLOB = 4, SQ_NULL = 5,
  SQ_OPEN_READONLY = 0x1, SQ_OPEN_READWRITE = 0x2, SQ_OPEN_CREATE = 0x4,
};
#define SQ_TRANSIENT ((void (*)(void *))(intptr_t)-1)

static struct sq_api {
  int (*open_v2)(const char *, sqlite3 **, int, const char *);
  int (*close_v2)(sqlite3 *);
  int (*busy_timeout)(sqlite3 *, int);
  int (*busy_handler)(sqlite3 *, int (*)(void *, int), void *);
  int (*sleep_ms)(int);
  int (*prepare_v2)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
  int (*step)(sqlite3_stmt *);
  int (*finalize)(sqlite3_stmt *);
  int (*column_count)(sqlite3_stmt *);
  const char *(*column_name)(sqlite3_stmt *, int);
  int (*column_type)(sqlite3_stmt *, int);
  int64_t (*column_int64)(sqlite3_stmt *, int);
  double (*column_double)(sqlite3_stmt *, int);
  const unsigned char *(*column_text)(sqlite3_stmt *, int);
  const void *(*column_blob)(sqlite3_stmt *, int);
  int (*column_bytes)(sqlite3_stmt *, int);
  int (*bind_null)(sqlite3_stmt *, int);
  int (*bind_int64)(sqlite3_stmt *, int, int64_t);
  int (*bind_double)(sqlite3_stmt *, int, double);
  int (*bind_text)(sqlite3_stmt *, int, const char *, int, void (*)(void *));
  int (*bind_blob)(sqlite3_stmt *, int, const void *, int, void (*)(void *));
  int (*bind_parameter_count)(sqlite3_stmt *);
  const char *(*errmsg)(sqlite3 *);
  int (*extended_errcode)(sqlite3 *);
  int (*changes)(sqlite3 *);
  int64_t (*last_insert_rowid)(sqlite3 *);
} sq;

static bool g_sq_ready;
static pthread_once_t sq_once = PTHREAD_ONCE_INIT;

static void sq_load_once(void)
{
  void *lib = NULL;
#if defined(_WIN32)
  lib = luna_os_library_open_local("winsqlite3.dll");
#elif defined(__APPLE__)
  lib = luna_os_library_open_local("/usr/lib/libsqlite3.dylib");
#else
  lib = luna_os_library_open_local("libsqlite3.so.0");
  if (!lib) lib = luna_os_library_open_local("libsqlite3.so");
#endif
  if (!lib) {
    fprintf(stderr, "[sqlite] the host's SQLite cannot be opened (%s)\n",
            luna_os_library_error());
    return;
  }
#define SQ_SYM(field, name) \
   do { *(void **)&sq.field = luna_os_library_symbol(lib, name); \
        if (!sq.field) { fprintf(stderr, "[sqlite] missing %s\n", name); return; } } while (0)
  SQ_SYM(open_v2, "sqlite3_open_v2");
  SQ_SYM(close_v2, "sqlite3_close_v2");
  SQ_SYM(busy_timeout, "sqlite3_busy_timeout");
  SQ_SYM(busy_handler, "sqlite3_busy_handler");
  SQ_SYM(sleep_ms, "sqlite3_sleep");
  SQ_SYM(prepare_v2, "sqlite3_prepare_v2");
  SQ_SYM(step, "sqlite3_step");
  SQ_SYM(finalize, "sqlite3_finalize");
  SQ_SYM(column_count, "sqlite3_column_count");
  SQ_SYM(column_name, "sqlite3_column_name");
  SQ_SYM(column_type, "sqlite3_column_type");
  SQ_SYM(column_int64, "sqlite3_column_int64");
  SQ_SYM(column_double, "sqlite3_column_double");
  SQ_SYM(column_text, "sqlite3_column_text");
  SQ_SYM(column_blob, "sqlite3_column_blob");
  SQ_SYM(column_bytes, "sqlite3_column_bytes");
  SQ_SYM(bind_null, "sqlite3_bind_null");
  SQ_SYM(bind_int64, "sqlite3_bind_int64");
  SQ_SYM(bind_double, "sqlite3_bind_double");
  SQ_SYM(bind_text, "sqlite3_bind_text");
  SQ_SYM(bind_blob, "sqlite3_bind_blob");
  SQ_SYM(bind_parameter_count, "sqlite3_bind_parameter_count");
  SQ_SYM(errmsg, "sqlite3_errmsg");
  SQ_SYM(extended_errcode, "sqlite3_extended_errcode");
  SQ_SYM(changes, "sqlite3_changes");
  SQ_SYM(last_insert_rowid, "sqlite3_last_insert_rowid");
#undef SQ_SYM
  g_sq_ready = true;
}
static bool sq_load(void)
{
  pthread_once(&sq_once, sq_load_once);
  return g_sq_ready;
}

/* --- errors -------------------------------------------------------------- */

static const char *sq_exception_class(int rc)
{
  switch (rc & 0xff) {
  case SQ_ABORT:
    return "android/database/sqlite/SQLiteAbortException";
  case SQ_BUSY:
    return "android/database/sqlite/SQLiteDatabaseLockedException";
  case SQ_LOCKED:
    return "android/database/sqlite/SQLiteTableLockedException";
  case SQ_NOMEM:
    return "android/database/sqlite/SQLiteOutOfMemoryException";
  case SQ_READONLY:
    return "android/database/sqlite/SQLiteReadOnlyDatabaseException";
  case SQ_IOERR:
    return "android/database/sqlite/SQLiteDiskIOException";
  case SQ_CORRUPT:
  case SQ_NOTADB:
    return "android/database/sqlite/SQLiteDatabaseCorruptException";
  case SQ_FULL:
    return "android/database/sqlite/SQLiteFullException";
  case SQ_CANTOPEN:
    return "android/database/sqlite/SQLiteCantOpenDatabaseException";
  case SQ_TOOBIG:
    return "android/database/sqlite/SQLiteBlobTooBigException";
  case SQ_CONSTRAINT:
    return "android/database/sqlite/SQLiteConstraintException";
  case SQ_MISMATCH:
    return "android/database/sqlite/SQLiteDatatypeMismatchException";
  case SQ_MISUSE:
    return "android/database/sqlite/SQLiteMisuseException";
  case SQ_RANGE:
    return "android/database/sqlite/SQLiteBindOrColumnIndexOutOfRangeException";
  default:
    return "android/database/sqlite/SQLiteException";
  }
}

/* The message the framework's SQLiteConnection builds:
 * "<sqlite message> (code <n>[ <ext>]): , while compiling: <sql>". */
static void sq_throw(struct dvm *vm, sqlite3 *db, int rc, const char *doing,
                     const char *sql)
{
  const char *msg = db ? sq.errmsg(db) : "unknown error";
  int ext = db ? sq.extended_errcode(db) : rc;
  char text[1024];
  if (sql && *sql)
    snprintf(text, sizeof text, "%s (code %d%s%.0d): , %s: %.600s", msg, rc & 0xff,
             ext != rc ? "/" : "", ext != rc ? ext : 0, doing, sql);
  else
    snprintf(text, sizeof text, "%s (code %d)", msg, rc & 0xff);
  dvm__throw(vm, sq_exception_class(rc), "%s", text);
}

static void sq_unavailable(struct dvm *vm)
{
  dvm__throw(vm, "android/database/sqlite/SQLiteCantOpenDatabaseException",
             "the host has no SQLite library to open a database with");
}

/* --- the database -------------------------------------------------------- */

struct sq_transaction {
  struct sq_transaction *parent;
  dvm_ref listener;
  bool success;
  bool child_failed;
  bool ending;
};

struct sq_db {
  sqlite3 *db;
  struct dvm *vm;
  uint64_t busy_started;
  struct sq_transaction *transaction;
  dvm_ref object;
  dvm_ref owner;
  bool closed;
  bool readonly;
  bool wal;
  bool busy_wait;
};

/* SQLite still owns its connection mutex while its busy handler runs. Let
 * other guest threads finish transactions on their own connections, while
 * callers of this connection wait outside SQLite. */
static int sq_guest_busy(void *context, int attempts)
{
  struct sq_db *d = context;
  struct dvm *vm = d->vm;
  if (dvm_is_stopping(vm)) return 0;
  const uint64_t now = luna_os_monotonic_ns();
  if (!attempts) d->busy_started = now;
  const uint64_t elapsed_ms = (now - d->busy_started) / 1000000u;
  if (elapsed_ms >= 2500) return 0;
  int ms = attempts < 20 ? attempts + 1 : 20;
  if ((uint64_t)ms > 2500 - elapsed_ms) ms = (int)(2500 - elapsed_ms);
  d->busy_wait = true;
  unsigned gil = dvm_gil_unlock_all(vm);
  unsigned arm = arm_lock_unlock_all();
  (void)sq.sleep_ms(ms);
  dvm_gil_relock(vm, gil);
  arm_lock_relock(arm);
  d->busy_wait = false;
  dvm_gil_notify_for((uintptr_t)d);
  return !dvm_is_stopping(vm);
}

/* The host state of a database, cursor or statement lives in the object's own
 * `data` slot, so the VM frees it with the object (and at shutdown). */
static void *host_data(struct dvm *vm, dvm_ref self)
{
  struct dvm_object *o = dvm__obj(vm, self);
  return o ? o->data : NULL;
}

static void host_data_set(struct dvm *vm, dvm_ref self, void *data,
                          void (*destroy)(void *))
{
  struct dvm_object *o = dvm__obj(vm, self);
  if (!o) return;
  o->data = data;
  o->data_destroy = destroy;
}

static struct sq_db *db_of(struct dvm *vm, dvm_ref self)
{
  struct sq_db *d = host_data(vm, self);
  if (!d || d->closed) {
    dvm__throw(vm, "java/lang/IllegalStateException",
               "attempt to re-open an already-closed object: SQLiteDatabase");
    return NULL;
  }
  return d;
}

static void db_destroy(void *p)
{
  struct sq_db *d = p;
  if (!d) return;
  if (d->db) sq.close_v2(d->db);
  while (d->transaction) {
    struct sq_transaction *top = d->transaction;
    d->transaction = top->parent;
    free(top);
  }
  free(d);
}

static bool call_ref(struct dvm *vm, dvm_ref obj, const char *name, const char *sig,
                     const union dvm_value *args, int nargs, union dvm_value *out);

static bool sq_check_canceled(struct dvm *vm, dvm_ref signal)
{
  union dvm_value ignored = {0};
  return !signal || call_ref(vm, signal, "throwIfCanceled", "()V", NULL, 0, &ignored);
}

static bool sq_wait_primary(struct dvm *vm, struct sq_db *d, dvm_ref signal)
{
  dvm_ref thread = d->owner || d->busy_wait ? dvm__current_thread(vm) : 0;
  while ((d->busy_wait || (d->owner && d->owner != thread)) && !d->closed) {
    if (dvm_is_stopping(vm)) return false;
    if (!sq_check_canceled(vm, signal)) return false;
    dvm__thread_set_state(vm, thread, DVM_THREAD_WAITING);
    dvm__thread_set_wait(vm, (uintptr_t)d);
    dvm_gil_wait_for_ns(vm, (uintptr_t)d, signal ? 20000000 : UINT64_MAX);
    dvm__thread_set_wait(vm, 0);
    dvm__thread_set_state(vm, thread, DVM_THREAD_RUNNABLE);
  }
  if (d->closed && (!d->owner || d->owner != thread)) {
    dvm__throw(vm, "java/lang/IllegalStateException", "The database connection pool has been closed.");
    return false;
  }
  return sq_check_canceled(vm, signal);
}

static bool sq_str(struct dvm *vm, dvm_ref s, const char **out)
{
  *out = s ? dvm_string_utf8(vm, s) : NULL;
  return *out != NULL;
}

/* Runs one statement that may return rows, discarding them. */
static bool sq_exec(struct dvm *vm, struct sq_db *d, const char *sql)
{
  if (!sq_wait_primary(vm, d, 0)) return false;
  sqlite3_stmt *st = NULL;
  int rc = sq.prepare_v2(d->db, sql, -1, &st, NULL);
  if (rc != SQ_OK) {
    sq_throw(vm, d->db, rc, "while compiling", sql);
    return false;
  }
  if (!st) return true;                      /* empty statement */
  while ((rc = sq.step(st)) == SQ_ROW) {}
  int fin = sq.finalize(st);
  if (rc != SQ_DONE) {
    sq_throw(vm, d->db, rc, "while executing", sql);
    return false;
  }
  (void)fin;
  return true;
}

/* A single integer: PRAGMA user_version and friends. */
static bool sq_query_int(struct dvm *vm, struct sq_db *d, const char *sql,
                         int64_t *value)
{
  if (!sq_wait_primary(vm, d, 0)) return false;
  sqlite3_stmt *st = NULL;
  int rc = sq.prepare_v2(d->db, sql, -1, &st, NULL);
  if (rc != SQ_OK) {
    sq_throw(vm, d->db, rc, "while compiling", sql);
    return false;
  }
  *value = 0;
  rc = st ? sq.step(st) : SQ_DONE;
  if (rc == SQ_ROW) *value = sq.column_int64(st, 0);
  if (st) sq.finalize(st);
  if (rc != SQ_ROW && rc != SQ_DONE) {
    sq_throw(vm, d->db, rc, "while executing", sql);
    return false;
  }
  return true;
}

static void sq_make_parent_dirs(const char *path)
{
  char dir[1024];
  snprintf(dir, sizeof dir, "%s", path);
  for (char *p = dir + 1; *p; ++p) {
    if (*p != '/') continue;
    *p = '\0';
    (void)LUNA_MKDIR(dir);
    *p = '/';
  }
}

dvm_ref dvm_sqlite_open(struct dvm *vm, const char *path, int flags)
{
  if (!sq_load()) {
    sq_unavailable(vm);
    return 0;
  }
  const bool memory = !path || !*path || !strcmp(path, ":memory:");
  /* The path names the guest's filesystem (/data/data/<pkg>/no_backup/...);
   * SQLite opens it on the host, so it goes through the same mapping as File. */
  char host[1024];
  const char *guest = path;
  if (!memory) {
    const char *mapped = arm_exec_map_guest_path(path, host, sizeof host);
    if (!mapped) {
      dvm__throw(vm, "android/database/sqlite/SQLiteCantOpenDatabaseException", "unable to open database file: %s", path);
      return 0;
    }
    path = mapped;
  }
  if (!memory && !(flags & 1)) sq_make_parent_dirs(path);
  const int mode = (flags & 1) ? SQ_OPEN_READONLY
                   : (flags & 0x10000000) ? SQ_OPEN_READWRITE | SQ_OPEN_CREATE
                   : SQ_OPEN_READWRITE;
  struct sq_db *d = calloc(1, sizeof *d);
  if (!d) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "SQLiteDatabase");
    return 0;
  }
  int rc = sq.open_v2(memory ? ":memory:" : path, &d->db, mode, NULL);
  if (rc != SQ_OK) {
    char text[1024];
    snprintf(text, sizeof text, "%s (code %d): , while opening the database file: %s",
             d->db ? sq.errmsg(d->db) : "unable to open database file", rc & 0xff,
             memory ? ":memory:" : guest);
    dvm__throw(vm, sq_exception_class(rc), "%s", text);
    if (d->db) sq.close_v2(d->db);
    free(d);
    return 0;
  }
  d->readonly = (flags & 1) != 0;
  d->vm = vm;
  (void)sq.busy_handler(d->db, sq_guest_busy, d);
  /* A commit that waits for the host disk to confirm (two or three fsyncs per
   * transaction by default) is paid by the thread that wrote, and on the main
   * thread that is a dropped frame per insert.  What the app stored only has
   * to survive the app, not the host losing power under it. */
  if (!memory && !d->readonly) (void)sq_exec(vm, d, "PRAGMA synchronous=OFF");
  struct dvm_class *c = dvm__class_by_desc(vm, DB_DESC);
  dvm_ref obj = c ? dvm_new_object(vm, c) : 0;
  if (!obj) {
    sq.close_v2(d->db);
    free(d);
    return 0;
  }
  host_data_set(vm, obj, d, db_destroy);
  d->object = obj;
  (void)(dvm_set_field)(vm, obj, "path", "Ljava/lang/String;",
  (union dvm_value) {
    .l = dvm_new_string(vm, memory ? ":memory:" : guest)
  });
  dvm_pin(vm, obj);
  if (flags & 0x20000000) {
    if (!sq_exec(vm, d, "PRAGMA journal_mode=WAL")) return 0;
    d->wal = true;
  }
  return obj;
}

bool dvm_sqlite_delete_files(const char *path)
{
  if (!path || !*path) return false;
  char name[1100];
  bool any = remove(path) == 0;
  static const char *const suffix[] = { "-journal", "-wal", "-shm", "-shadow" };
  for (size_t i = 0; i < sizeof suffix / sizeof suffix[0]; ++i) {
    snprintf(name, sizeof name, "%s%s", path, suffix[i]);
    any |= remove(name) == 0;
  }
  return any;
}

/* --- binding ------------------------------------------------------------- */

struct sq_cell {
  uint8_t type;           /* SQ_NULL .. SQ_BLOB */
  int64_t i;
  double d;
  char *p;                /* text or blob bytes, owned */
  int n;
};

static void cell_clear(struct sq_cell *c)
{
  free(c->p);
  memset(c, 0, sizeof *c);
  c->type = SQ_NULL;
}

static bool cell_set_text(struct sq_cell *c, const char *s, size_t n)
{
  char *copy = malloc(n + 1);
  if (!copy) return false;
  memcpy(copy, s, n);
  copy[n] = '\0';
  cell_clear(c);
  c->type = SQ_TEXT;
  c->p = copy;
  c->n = (int)n;
  return true;
}

/* A Java value as a cell: boxed numbers, Boolean, String, byte[]; null is NULL. */
static bool cell_from_object(struct dvm *vm, dvm_ref v, struct sq_cell *c)
{
  cell_clear(c);
  if (!v) return true;
  struct dvm_object *o = dvm__obj(vm, v);
  if (!o) return true;
  if (o->kind == DVM_OBJ_STRING) {
    const char *s = dvm_string_utf8(vm, v);
    return cell_set_text(c, s ? s : "", s ? strlen(s) : 0);
  }
  if (o->kind == DVM_OBJ_ARRAY && o->elem_kind == 'B') {
    c->p = malloc(o->length ? o->length : 1);
    if (!c->p) return false;
    memcpy(c->p, o->data, o->length);
    c->n = (int)o->length;
    c->type = SQ_BLOB;
    return true;
  }
  const char *n = o->cls ? o->cls->name : "";
  if (!o->slots) return true;
  if (!strcmp(n, "java/lang/Long")) {
    c->type = SQ_INTEGER;
    c->i = o->slots[0].j;
  }
  else if (!strcmp(n, "java/lang/Integer") || !strcmp(n, "java/lang/Short") ||
           !strcmp(n, "java/lang/Byte") || !strcmp(n, "java/lang/Boolean")) {
    c->type = SQ_INTEGER;
    c->i = o->slots[0].i;
  }
  else if (!strcmp(n, "java/lang/Double")) {
    c->type = SQ_FLOAT;
    c->d = o->slots[0].d;
  }
  else if (!strcmp(n, "java/lang/Float")) {
    c->type = SQ_FLOAT;
    c->d = (double)o->slots[0].f;
  }
  else {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "Cannot bind arg of class %s, not allowed on SQLite", n);
    return false;
  }
  return true;
}

static int cell_bind(sqlite3_stmt *st, int index, const struct sq_cell *c)
{
  switch (c->type) {
  case SQ_INTEGER:
    return sq.bind_int64(st, index, c->i);
  case SQ_FLOAT:
    return sq.bind_double(st, index, c->d);
  case SQ_TEXT:
    return sq.bind_text(st, index, c->p, c->n, SQ_TRANSIENT);
  case SQ_BLOB:
    return sq.bind_blob(st, index, c->p ? c->p : "", c->n, SQ_TRANSIENT);
  default:
    return sq.bind_null(st, index);
  }
}

struct sq_binds {
  int n;
  struct sq_cell *v;
};

static void binds_free(struct sq_binds *b)
{
  if (!b) return;
  for (int i = 0; i < b->n; ++i) cell_clear(&b->v[i]);
  free(b->v);
  free(b);
}

static struct sq_binds *binds_make(int n)
{
  struct sq_binds *b = calloc(1, sizeof *b);
  if (!b) return NULL;
  b->n = n;
  b->v = calloc((size_t)(n ? n : 1), sizeof *b->v);
  if (!b->v) {
    free(b);
    return NULL;
  }
  for (int i = 0; i < n; ++i) b->v[i].type = SQ_NULL;
  return b;
}

static bool binds_bind(struct dvm *vm, struct sq_db *d, sqlite3_stmt *st,
                       const struct sq_binds *b, const char *sql)
{
  const int params = sq.bind_parameter_count(st);
  for (int i = 0; b && i < b->n && i < params; ++i) {
    int rc = cell_bind(st, i + 1, &b->v[i]);
    if (rc != SQ_OK) {
      sq_throw(vm, d->db, rc, "while binding", sql);
      return false;
    }
  }
  return true;
}

/* A String[] / Object[] argument as binds: Strings bind as text, null as an
 * error for selection args and as NULL for execSQL's Object[]. */
static struct sq_binds *binds_from_array(struct dvm *vm, dvm_ref array,
    bool objects)
{
  struct dvm_object *o = array ? dvm__obj(vm, array) : NULL;
  const int n = o && o->kind == DVM_OBJ_ARRAY ? (int)o->length : 0;
  struct sq_binds *b = binds_make(n);
  if (!b) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "bind args");
    return NULL;
  }
  for (int i = 0; i < n; ++i) {
    dvm_ref v = ((dvm_ref *)o->data)[i];
    if (!v && !objects) {
      dvm__throw(vm, "java/lang/IllegalArgumentException",
                 "the bind value at index %d is null", i);
      binds_free(b);
      return NULL;
    }
    if (!cell_from_object(vm, v, &b->v[i])) {
      binds_free(b);
      return NULL;
    }
  }
  return b;
}

/* --- cursors ------------------------------------------------------------- */

struct sq_cursor {
  int ncols, nrows;
  char **names;
  struct sq_cell *cells;      /* nrows * ncols */
};

static void cursor_data_free(struct sq_cursor *c)
{
  if (!c) return;
  for (int i = 0; i < c->ncols; ++i) free(c->names[i]);
  free(c->names);
  for (long i = 0; i < (long)c->nrows * c->ncols; ++i) free(c->cells[i].p);
  free(c->cells);
  free(c);
}

static struct sq_cursor *cursor_of(struct dvm *vm, dvm_ref self)
{
  return host_data(vm, self);
}

static void cursor_destroy(void *p) {
  cursor_data_free(p);
}

static dvm_ref cursor_wrap(struct dvm *vm, struct sq_cursor *data)
{
  struct dvm_class *c = dvm__class_by_desc(vm, CURSOR_DESC);
  dvm_ref obj = c ? dvm_new_object(vm, c) : 0;
  if (!obj) {
    cursor_data_free(data);
    return 0;
  }
  host_data_set(vm, obj, data, cursor_destroy);
  (void)(dvm_set_field)(vm, obj, "position", "I", (union dvm_value) {
    .i = -1
  });
  return obj;
}

/* Runs `sql` with `binds` to completion and keeps every row. */
static struct sq_cursor *sq_query_data(struct dvm *vm, struct sq_db *d, const char *sql,
                                       const struct sq_binds *binds)
{
  if (!sq_wait_primary(vm, d, 0)) return NULL;
  sqlite3_stmt *st = NULL;
  int rc = sq.prepare_v2(d->db, sql, -1, &st, NULL);
  if (rc != SQ_OK) {
    sq_throw(vm, d->db, rc, "while compiling", sql);
    return 0;
  }
  struct sq_cursor *c = calloc(1, sizeof *c);
  if (!c) {
    if (st) sq.finalize(st);
    dvm__throw(vm, "java/lang/OutOfMemoryError", "Cursor");
    return 0;
  }
  if (!st) return c;
  if (!binds_bind(vm, d, st, binds, sql)) {
    sq.finalize(st);
    cursor_data_free(c);
    return 0;
  }
  c->ncols = sq.column_count(st);
  c->names = calloc((size_t)(c->ncols ? c->ncols : 1), sizeof *c->names);
  for (int i = 0; c->names && i < c->ncols; ++i) {
    const char *n = sq.column_name(st, i);
    c->names[i] = strdup(n ? n : "");
  }
  int cap = 0;
  while ((rc = sq.step(st)) == SQ_ROW) {
    if (c->nrows == cap) {
      cap = cap ? cap * 2 : 16;
      struct sq_cell *grown = realloc(c->cells,
                                      (size_t)cap * (size_t)(c->ncols ? c->ncols : 1) * sizeof *c->cells);
      if (!grown) {
        dvm__throw(vm, "java/lang/OutOfMemoryError", "Cursor");
        goto fail;
      }
      c->cells = grown;
    }
    struct sq_cell *row = c->cells + (size_t)c->nrows * (size_t)c->ncols;
    for (int i = 0; i < c->ncols; ++i) {
      struct sq_cell *cell = &row[i];
      memset(cell, 0, sizeof *cell);
      cell->type = (uint8_t)sq.column_type(st, i);
      if (cell->type == SQ_INTEGER) cell->i = sq.column_int64(st, i);
      else if (cell->type == SQ_FLOAT) cell->d = sq.column_double(st, i);
      else if (cell->type == SQ_TEXT || cell->type == SQ_BLOB) {
        const void *bytes = cell->type == SQ_TEXT ? (const void *)sq.column_text(st, i)
                            : sq.column_blob(st, i);
        const int n = sq.column_bytes(st, i);
        cell->p = malloc((size_t)n + 1);
        if (!cell->p) {
          cell->type = SQ_NULL;
          ++c->nrows;
          dvm__throw(vm, "java/lang/OutOfMemoryError", "Cursor");
          goto fail;
        }
        if (n) memcpy(cell->p, bytes, (size_t)n);
        cell->p[n] = '\0';
        cell->n = n;
      }
    }
    ++c->nrows;
  }
  if (rc != SQ_DONE) {
    sq_throw(vm, d->db, rc, "while executing", sql);
    goto fail;
  }
  sq.finalize(st);
  return c;
fail:
  sq.finalize(st);
  cursor_data_free(c);
  return 0;
}

static dvm_ref sq_run_query(struct dvm *vm, struct sq_db *d, const char *sql,
                            const struct sq_binds *binds)
{
  struct sq_cursor *c = sq_query_data(vm, d, sql, binds);
  return c ? cursor_wrap(vm, c) : 0;
}

/* --- Cursor methods ------------------------------------------------------ */

static struct sq_cell *cursor_cell(struct dvm *vm, dvm_ref self, int column)
{
  struct sq_cursor *c = cursor_of(vm, self);
  union dvm_value pos = { 0 };
  (void)(dvm_get_field)(vm, self, "position", "I", &pos);
  const int rows = c ? c->nrows : 0;
  if (pos.i < 0 || pos.i >= rows) {
    dvm__throw(vm, "android/database/CursorIndexOutOfBoundsException",
               "Index %d requested, with a size of %d", pos.i, rows);
    return NULL;
  }
  if (column < 0 || column >= c->ncols) {
    dvm__throw(vm, "android/database/CursorIndexOutOfBoundsException",
               "Index %d requested, with a size of %d", column, c->ncols);
    return NULL;
  }
  return c->cells + (size_t)pos.i * (size_t)c->ncols + (size_t)column;
}

static bool cur_count(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  RETI(c ? c->nrows : 0);
}

static bool cur_column_count(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  RETI(c ? c->ncols : 0);
}

static bool cur_column_name(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  struct sq_cursor *c = cursor_of(vm, self);
  const int i = ARG(0).i;
  if (!c || i < 0 || i >= c->ncols) {
    dvm__throw(vm, "java/lang/ArrayIndexOutOfBoundsException", "length=%d; index=%d",
               c ? c->ncols : 0, i);
    return false;
  }
  RETL(dvm_new_string(vm, c->names[i]));
}

static bool cur_column_names(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  const int n = c ? c->ncols : 0;
  dvm_ref arr = dvm_new_array(vm, 'L', "Ljava/lang/String;", (uint32_t)n);
  dvm_ref *slots = arr ? dvm_array_data(vm, arr) : NULL;
  for (int i = 0; slots && i < n; ++i) slots[i] = dvm_new_string(vm, c->names[i]);
  RETL(arr);
}

static int cur_find(struct sq_cursor *c, const char *name)
{
  /* A column asked for as "table.column" matches the part after the dot, as
   * the framework does. */
  const char *dot = strrchr(name, '.');
  const char *want = dot ? dot + 1 : name;
  for (int i = 0; c && i < c->ncols; ++i)
    if (!strcasecmp(c->names[i], want)) return i;
  return -1;
}

static bool cur_column_index(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  const char *name;
  if (!sq_str(vm, ARG(0).l, &name)) {
    dvm__throw(vm, "java/lang/NullPointerException", "columnName");
    return false;
  }
  RETI(cur_find(cursor_of(vm, self), name));
}

static bool cur_column_index_or_throw(struct dvm *vm, dvm_ref self,
                                      const union dvm_value *args, int nargs,
                                      union dvm_value *out)
{
  const char *name;
  if (!sq_str(vm, ARG(0).l, &name)) {
    dvm__throw(vm, "java/lang/NullPointerException", "columnName");
    return false;
  }
  struct sq_cursor *c = cursor_of(vm, self);
  int i = cur_find(c, name);
  if (i < 0) {
    char list[512] = "";
    for (int k = 0; c && k < c->ncols; ++k)
      snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s",
               k ? ", " : "", c->names[k]);
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "column '%s' does not exist. Available columns: [%s]", name, list);
    return false;
  }
  RETI(i);
}

static bool cur_move_to(struct dvm *vm, dvm_ref self, int position, union dvm_value *out)
{
  struct sq_cursor *c = cursor_of(vm, self);
  const int rows = c ? c->nrows : 0;
  if (position < -1) position = -1;
  if (position > rows) position = rows;
  (void)(dvm_set_field)(vm, self, "position", "I", (union dvm_value) {
    .i = position
  });
  RETI(position >= 0 && position < rows);
}

static int cur_pos(struct dvm *vm, dvm_ref self)
{
  union dvm_value p = { 0 };
  (void)(dvm_get_field)(vm, self, "position", "I", &p);
  return p.i;
}

static bool cur_move_first(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  return cur_move_to(vm, self, 0, out);
}

static bool cur_move_last(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  return cur_move_to(vm, self, (c ? c->nrows : 0) - 1, out);
}

static bool cur_move_next(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  return cur_move_to(vm, self, cur_pos(vm, self) + 1, out);
}

static bool cur_move_prev(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  return cur_move_to(vm, self, cur_pos(vm, self) - 1, out);
}

static bool cur_move_position(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  return cur_move_to(vm, self, ARG(0).i, out);
}

static bool cur_move_by(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  return cur_move_to(vm, self, cur_pos(vm, self) + ARG(0).i, out);
}

static bool cur_get_position(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(cur_pos(vm, self));
}

static bool cur_is_first(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  RETI(c && c->nrows && cur_pos(vm, self) == 0);
}

static bool cur_is_last(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  RETI(c && c->nrows && cur_pos(vm, self) == c->nrows - 1);
}

static bool cur_is_before_first(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  RETI(!c || !c->nrows ? 1 : cur_pos(vm, self) == -1);
}

static bool cur_is_after_last(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  RETI(!c || !c->nrows ? 1 : cur_pos(vm, self) == c->nrows);
}

static const char *cell_text(const struct sq_cell *c, char *buf, size_t cap)
{
  switch (c->type) {
  case SQ_INTEGER:
    snprintf(buf, cap, "%" PRId64, c->i);
    return buf;
  case SQ_FLOAT: {
    /* The shortest decimal that reads back as the same double, in the form
     * Double.toString gives. */
    for (int prec = 15; prec <= 17; ++prec) {
      snprintf(buf, cap, "%.*g", prec, c->d);
      double back = strtod(buf, NULL);
      if (!(back < c->d) && !(back > c->d)) break;
    }
    if (!strpbrk(buf, ".eEn")) strncat(buf, ".0", cap - strlen(buf) - 1);
    return buf;
  }
  default:
    return c->p;
  }
}

static bool cur_get_string(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  if (!c) return false;
  if (c->type == SQ_NULL) RETL(0);
  if (c->type == SQ_BLOB) {
    dvm__throw(vm, "android/database/sqlite/SQLiteException",
               "unable to convert BLOB to string");
    return false;
  }
  char buf[64];
  RETL(dvm_new_string(vm, cell_text(c, buf, sizeof buf)));
}

static bool cell_to_int64(struct dvm *vm, const struct sq_cell *c, int64_t *v)
{
  switch (c->type) {
  case SQ_INTEGER:
    *v = c->i;
    return true;
  case SQ_FLOAT:
    *v = (int64_t)c->d;
    return true;
  case SQ_TEXT:
    *v = strtoll(c->p, NULL, 10);
    return true;
  case SQ_BLOB:
    dvm__throw(vm, "android/database/sqlite/SQLiteException",
               "unable to convert BLOB to long");
    return false;
  default:
    *v = 0;
    return true;
  }
}

static bool cell_to_double(struct dvm *vm, const struct sq_cell *c, double *v)
{
  switch (c->type) {
  case SQ_INTEGER:
    *v = (double)c->i;
    return true;
  case SQ_FLOAT:
    *v = c->d;
    return true;
  case SQ_TEXT:
    *v = strtod(c->p, NULL);
    return true;
  case SQ_BLOB:
    dvm__throw(vm, "android/database/sqlite/SQLiteException",
               "unable to convert BLOB to double");
    return false;
  default:
    *v = 0;
    return true;
  }
}

static bool cur_get_long(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  int64_t v;
  if (!c || !cell_to_int64(vm, c, &v)) return false;
  RETJ(v);
}

static bool cur_get_int(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  int64_t v;
  if (!c || !cell_to_int64(vm, c, &v)) return false;
  RETI((int32_t)v);
}

static bool cur_get_short(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  int64_t v;
  if (!c || !cell_to_int64(vm, c, &v)) return false;
  RETI((int16_t)v);
}

static bool cur_get_double(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  double v;
  if (!c || !cell_to_double(vm, c, &v)) return false;
  out->d = v;
  return true;
}

static bool cur_get_float(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  double v;
  if (!c || !cell_to_double(vm, c, &v)) return false;
  out->f = (float)v;
  return true;
}

static bool cur_get_blob(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  if (!c) return false;
  if (c->type == SQ_NULL) RETL(0);
  if (c->type == SQ_INTEGER || c->type == SQ_FLOAT) {
    dvm__throw(vm, "android/database/sqlite/SQLiteException",
               "Unable to convert %s to a blob", c->type == SQ_INTEGER ? "INTEGER" : "FLOAT");
    return false;
  }
  dvm_ref arr = dvm_new_array(vm, 'B', "B", (uint32_t)c->n);
  if (arr && c->n) memcpy(dvm_array_data(vm, arr), c->p, (size_t)c->n);
  RETL(arr);
}

static bool cur_get_type(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  if (!c) return false;
  /* Cursor.FIELD_TYPE_NULL/INTEGER/FLOAT/STRING/BLOB = 0..4 */
  static const int field_type[] = { 0, 1, 2, 3, 4, 0 };
  RETI(field_type[c->type]);
}

static bool cur_is_null(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  struct sq_cell *c = cursor_cell(vm, self, ARG(0).i);
  if (!c) return false;
  RETI(c->type == SQ_NULL);
}

static bool cur_close(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  cursor_data_free(cursor_of(vm, self));
  host_data_set(vm, self, NULL, NULL);
  (void)(dvm_set_field)(vm, self, "closed", "Z", (union dvm_value) {
    .i = 1
  });
  (void)(dvm_set_field)(vm, self, "position", "I", (union dvm_value) {
    .i = -1
  });
  RETV();
}

static bool cur_is_closed(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value v = { 0 };
  (void)(dvm_get_field)(vm, self, "closed", "Z", &v);
  RETI(v.i);
}

static bool cur_nop(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  (void)out;
  RETV();
}

static bool cur_false(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  RETI(0);
}

static bool cur_null(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  RETL(0);
}

const struct dvm_sqlite_method dvm_sqlite_cursor_methods[] = {
  { "getCount", "()I", cur_count, 0 },
  { "getColumnCount", "()I", cur_column_count, 0 },
  { "getColumnName", "(I)Ljava/lang/String;", cur_column_name, 0 },
  { "getColumnNames", "()[Ljava/lang/String;", cur_column_names, 0 },
  { "getColumnIndex", "(Ljava/lang/String;)I", cur_column_index, 0 },
  { "getColumnIndexOrThrow", "(Ljava/lang/String;)I", cur_column_index_or_throw, 0 },
  { "moveToFirst", "()Z", cur_move_first, 0 },
  { "moveToLast", "()Z", cur_move_last, 0 },
  { "moveToNext", "()Z", cur_move_next, 0 },
  { "moveToPrevious", "()Z", cur_move_prev, 0 },
  { "moveToPosition", "(I)Z", cur_move_position, 0 },
  { "move", "(I)Z", cur_move_by, 0 },
  { "getPosition", "()I", cur_get_position, 0 },
  { "isFirst", "()Z", cur_is_first, 0 },
  { "isLast", "()Z", cur_is_last, 0 },
  { "isBeforeFirst", "()Z", cur_is_before_first, 0 },
  { "isAfterLast", "()Z", cur_is_after_last, 0 },
  { "getString", "(I)Ljava/lang/String;", cur_get_string, 0 },
  { "getInt", "(I)I", cur_get_int, 0 },
  { "getLong", "(I)J", cur_get_long, 0 },
  { "getShort", "(I)S", cur_get_short, 0 },
  { "getFloat", "(I)F", cur_get_float, 0 },
  { "getDouble", "(I)D", cur_get_double, 0 },
  { "getBlob", "(I)[B", cur_get_blob, 0 },
  { "getType", "(I)I", cur_get_type, 0 },
  { "isNull", "(I)Z", cur_is_null, 0 },
  { "close", "()V", cur_close, 0 },
  { "isClosed", "()Z", cur_is_closed, 0 },
  { "deactivate", "()V", cur_nop, 0 },
  { "requery", "()Z", cur_false, 0 },
  { "setNotificationUri", "(Landroid/content/ContentResolver;Landroid/net/Uri;)V", cur_nop, 0 },
  { "getNotificationUri", "()Landroid/net/Uri;", cur_null, 0 },
  { "registerContentObserver", "(Landroid/database/ContentObserver;)V", cur_nop, 0 },
  { "unregisterContentObserver", "(Landroid/database/ContentObserver;)V", cur_nop, 0 },
  { "registerDataSetObserver", "(Landroid/database/DataSetObserver;)V", cur_nop, 0 },
  { "unregisterDataSetObserver", "(Landroid/database/DataSetObserver;)V", cur_nop, 0 },
  { "getWantsAllOnMoveCalls", "()Z", cur_false, 0 },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_field dvm_sqlite_cursor_fields[] = {
  { "position", "I" }, { "closed", "Z" }, { NULL, NULL }
};

/* --- cursor snapshots, MatrixCursor -------------------------------------- */

/* The wire form of a whole cursor, little-endian:
 *   u32 columns | u32 rows | (u32 length, name bytes) per column |
 *   per cell: u8 type, then i64 / f64 bits / (u32 length, bytes) / nothing for NULL.
 * It is how a ContentProvider's result crosses a process boundary. */
struct snap {
  uint8_t *p;
  size_t n, cap;
  bool failed;
};

static void snap_put(struct snap *w, const void *src, size_t n)
{
  if (w->failed) return;
  if (w->n + n > w->cap) {
    size_t cap = w->cap ? w->cap : 512;
    while (cap < w->n + n) cap *= 2;
    uint8_t *grown = realloc(w->p, cap);
    if (!grown) {
      w->failed = true;
      return;
    }
    w->p = grown;
    w->cap = cap;
  }
  memcpy(w->p + w->n, src, n);
  w->n += n;
}
static void snap_u32(struct snap *w, uint32_t v)
{
  uint8_t b[4];
  for (unsigned i = 0; i < 4; ++i) b[i] = (uint8_t)(v >> (i * 8));
  snap_put(w, b, 4);
}
static void snap_u64(struct snap *w, uint64_t v)
{
  uint8_t b[8];
  for (unsigned i = 0; i < 8; ++i) b[i] = (uint8_t)(v >> (i * 8));
  snap_put(w, b, 8);
}
static uint32_t snap_get32(const uint8_t *p)
{
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t snap_get64(const uint8_t *p)
{
  return (uint64_t)snap_get32(p) | (uint64_t)snap_get32(p + 4) << 32;
}

/* Calls an instance method of any Cursor object, whatever class implements it. */
static bool cursor_call(struct dvm *vm, dvm_ref obj, const char *name, const char *sig,
                        const union dvm_value *args, int nargs, union dvm_value *out)
{
  struct dvm_class *c = dvm_object_class(vm, obj);
  struct dvm_method *m = c ? dvm_find_method(vm, c, name, sig) : NULL;
  union dvm_value ignored = {0};
  if (!m) {
    dvm__throw(vm, "java/lang/AbstractMethodError", "Cursor.%s", name);
    return false;
  }
  return dvm_call(vm, m, obj, args, nargs, out ? out : &ignored);
}

int dvm_sqlite_cursor_snapshot(struct dvm *vm, dvm_ref cursor, void **bytes, size_t *size)
{
  struct snap w = {0};
  union dvm_value cols = {0}, rows = {0}, pos = {0}, ok = {0};
  *bytes = NULL;
  *size = 0;
  if (!cursor) return -EINVAL;
  if (!cursor_call(vm, cursor, "getColumnCount", "()I", NULL, 0, &cols) ||
      !cursor_call(vm, cursor, "getCount", "()I", NULL, 0, &rows)) return -EIO;
  snap_u32(&w, (uint32_t)cols.i);
  snap_u32(&w, (uint32_t)rows.i);
  for (int32_t c = 0; c < cols.i; ++c) {
    union dvm_value index = { .i = c }, name = {0};
    if (!cursor_call(vm, cursor, "getColumnName", "(I)Ljava/lang/String;", &index, 1, &name)) {
      free(w.p);
      return -EIO;
    }
    const char *text = name.l ? dvm_string_utf8(vm, name.l) : "";
    snap_u32(&w, (uint32_t)strlen(text));
    snap_put(&w, text, strlen(text));
  }
  for (int32_t r = 0; r < rows.i; ++r) {
    pos.i = r;
    if (!cursor_call(vm, cursor, "moveToPosition", "(I)Z", &pos, 1, &ok) || !ok.i) {
      free(w.p);
      return -EIO;
    }
    for (int32_t c = 0; c < cols.i; ++c) {
      union dvm_value index = { .i = c }, type = {0}, v = {0};
      if (!cursor_call(vm, cursor, "getType", "(I)I", &index, 1, &type)) {
        free(w.p);
        return -EIO;
      }
      /* Cursor.FIELD_TYPE_*: 0 null, 1 integer, 2 float, 3 string, 4 blob. */
      switch (type.i) {
      case 1:
        if (!cursor_call(vm, cursor, "getLong", "(I)J", &index, 1, &v)) {
          free(w.p);
          return -EIO;
        }
        {
          uint8_t t = SQ_INTEGER;
          snap_put(&w, &t, 1);
          snap_u64(&w, (uint64_t)v.j);
        }
        break;
      case 2:
        if (!cursor_call(vm, cursor, "getDouble", "(I)D", &index, 1, &v)) {
          free(w.p);
          return -EIO;
        }
        {
          uint8_t t = SQ_FLOAT;
          uint64_t bits;
          memcpy(&bits, &v.d, 8);
          snap_put(&w, &t, 1);
          snap_u64(&w, bits);
        }
        break;
      case 3: {
        if (!cursor_call(vm, cursor, "getString", "(I)Ljava/lang/String;", &index, 1, &v)) {
          free(w.p);
          return -EIO;
        }
        const char *text = v.l ? dvm_string_utf8(vm, v.l) : "";
        uint8_t t = SQ_TEXT;
        snap_put(&w, &t, 1);
        snap_u32(&w, (uint32_t)strlen(text));
        snap_put(&w, text, strlen(text));
        break;
      }
      case 4: {
        if (!cursor_call(vm, cursor, "getBlob", "(I)[B", &index, 1, &v)) {
          free(w.p);
          return -EIO;
        }
        struct dvm_object *o = v.l ? dvm__obj(vm, v.l) : NULL;
        uint8_t t = SQ_BLOB;
        snap_put(&w, &t, 1);
        snap_u32(&w, o ? o->length : 0);
        if (o && o->length) snap_put(&w, o->data, o->length);
        break;
      }
      default:
      {
        uint8_t t = SQ_NULL;
        snap_put(&w, &t, 1);
      }
      }
    }
  }
  if (w.failed) {
    free(w.p);
    return -ENOMEM;
  }
  *bytes = w.p;
  *size = w.n;
  return 0;
}

/* A Cursor over a snapshot; 0 when the bytes are not one. */
dvm_ref dvm_sqlite_cursor_from_snapshot(struct dvm *vm, const void *bytes, size_t size)
{
  const uint8_t *p = bytes, *end = p + size;
  if (size < 8) return 0;
  struct sq_cursor *c = calloc(1, sizeof *c);
  if (!c) return 0;
  const uint32_t cols = snap_get32(p), rows = snap_get32(p + 4);
  p += 8;
  if (cols > 4096 || rows > (1u << 24)) goto bad;
  c->ncols = (int)cols;
  c->nrows = (int)rows;
  c->names = calloc(cols ? cols : 1, sizeof *c->names);
  c->cells = calloc((size_t)rows * (cols ? cols : 1), sizeof *c->cells);
  if (!c->names || !c->cells) goto bad;
  for (uint32_t i = 0; i < cols; ++i) {
    if (end - p < 4) goto bad;
    const uint32_t n = snap_get32(p);
    p += 4;
    if ((size_t)(end - p) < n) goto bad;
    c->names[i] = malloc(n + 1);
    if (!c->names[i]) goto bad;
    memcpy(c->names[i], p, n);
    c->names[i][n] = 0;
    p += n;
  }
  for (size_t i = 0; i < (size_t)rows * cols; ++i) {
    struct sq_cell *cell = &c->cells[i];
    if (end - p < 1) goto bad;
    cell->type = *p++;
    switch (cell->type) {
    case SQ_INTEGER:
      if (end - p < 8) goto bad;
      cell->i = (int64_t)snap_get64(p);
      p += 8;
      break;
    case SQ_FLOAT:
      if (end - p < 8) goto bad;
      {
        uint64_t bits = snap_get64(p);
        memcpy(&cell->d, &bits, 8);
      }
      p += 8;
      break;
    case SQ_TEXT:
    case SQ_BLOB: {
      if (end - p < 4) goto bad;
      const uint32_t n = snap_get32(p);
      p += 4;
      if ((size_t)(end - p) < n || n > INT32_MAX - 1) goto bad;
      cell->p = malloc((size_t)n + 1);
      if (!cell->p) goto bad;
      memcpy(cell->p, p, n);
      cell->p[n] = 0;
      cell->n = (int)n;
      p += n;
      break;
    }
    case SQ_NULL:
      break;
    default:
      goto bad;
    }
  }
  return cursor_wrap(vm, c);
bad:
  cursor_data_free(c);
  return 0;
}

/* android.database.MatrixCursor: a Cursor a caller fills row by row.  It is a
 * Cursor (every read, move and column method is inherited) over the same
 * storage; only construction and addRow are its own. */
static bool matrix_init(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct dvm_object *names = args[0].l ? dvm__obj(vm, args[0].l) : NULL;
  if (!names || names->kind != DVM_OBJ_ARRAY || names->elem_kind != 'L') {
    dvm__throw(vm, "java/lang/NullPointerException", "columnNames");
    return false;
  }
  struct sq_cursor *c = calloc(1, sizeof *c);
  if (!c) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "MatrixCursor");
    return false;
  }
  c->ncols = (int)names->length;
  c->names = calloc(names->length ? names->length : 1, sizeof *c->names);
  for (uint32_t i = 0; c->names && i < names->length; ++i) {
    const char *n = ((dvm_ref *)names->data)[i] ? dvm_string_utf8(vm, ((dvm_ref *)names->data)[i]) : "";
    c->names[i] = strdup(n ? n : "");
  }
  if (!c->names) {
    cursor_data_free(c);
    dvm__throw(vm, "java/lang/OutOfMemoryError", "MatrixCursor");
    return false;
  }
  host_data_set(vm, self, c, cursor_destroy);
  (void)(dvm_set_field)(vm, self, "position", "I", (union dvm_value) {
    .i = -1
  });
  RETV();
}

static bool matrix_add_row(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct sq_cursor *c = cursor_of(vm, self);
  struct dvm_object *row = args[0].l ? dvm__obj(vm, args[0].l) : NULL;
  if (!c) {
    dvm__throw(vm, "java/lang/IllegalStateException", "MatrixCursor");
    return false;
  }
  if (!row || row->kind != DVM_OBJ_ARRAY || row->elem_kind != 'L') {
    dvm__throw(vm, "java/lang/NullPointerException", "columnValues");
    return false;
  }
  if (row->length != (uint32_t)c->ncols) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "columnNames.length = %d, columnValues.length = %u",
               c->ncols, row->length);
    return false;
  }
  struct sq_cell *grown = realloc(c->cells, (size_t)(c->nrows + 1) * (size_t)(c->ncols ? c->ncols : 1) * sizeof *c->cells);
  if (!grown) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "MatrixCursor");
    return false;
  }
  c->cells = grown;
  struct sq_cell *dest = c->cells + (size_t)c->nrows * (size_t)c->ncols;
  memset(dest, 0, (size_t)c->ncols * sizeof *dest);
  for (int i = 0; i < c->ncols; ++i) {
    dest[i].type = SQ_NULL;
    if (!cell_from_object(vm, ((dvm_ref *)row->data)[i], &dest[i])) {
      for (int j = 0; j <= i; ++j) cell_clear(&dest[j]);
      return false;
    }
  }
  ++c->nrows;
  RETV();
}

/* android.database.MatrixCursor$RowBuilder fills the row newRow() reserved:
 * values land positionally with add(Object) (throwing once the row is full),
 * by column hint with add(String, Object) (unknown columns silently ignored)
 * and at an explicit index with add(int, Object).  Just like the Java builder
 * borrows nothing, our builder borrows the cursor's storage and dies with it;
 * the cursor stays reachable on the caller's stack while the builder is used. */
struct sq_row_builder {
  struct sq_cursor *c;
  int row;              /* the row this builder fills */
  int index;            /* next cell for add(Object) */
  int end;              /* first cell past that row */
};

static void matrix_row_destroy(void *p) { free(p); }

static bool matrix_new_row(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_cursor *c = cursor_of(vm, self);
  if (!c) {
    dvm__throw(vm, "java/lang/IllegalStateException", "MatrixCursor");
    return false;
  }
  struct dvm_class *cls = dvm__class_by_desc(vm, "Landroid/database/MatrixCursor$RowBuilder;");
  if (!cls) {
    dvm__throw(vm, "java/lang/NoClassDefFoundError", "android.database.MatrixCursor$RowBuilder");
    return false;
  }
  /* The row counts as present the moment it is created; values one add() at a
   * time.  Unfilled cells answer as null, like the Java array. */
  const int ncols = c->ncols ? c->ncols : 1;
  struct sq_cell *grown = realloc(c->cells, (size_t)(c->nrows + 1) * (size_t)ncols * sizeof *c->cells);
  if (!grown) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "MatrixCursor");
    return false;
  }
  c->cells = grown;
  struct sq_cell *dest = c->cells + (size_t)c->nrows * (size_t)ncols;
  memset(dest, 0, (size_t)c->ncols * sizeof *dest);
  for (int i = 0; i < c->ncols; ++i) dest[i].type = SQ_NULL;
  struct sq_row_builder *b = calloc(1, sizeof *b);
  if (!b) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "MatrixCursor$RowBuilder");
    return false;
  }
  b->c = c;
  b->row = c->nrows++;
  b->index = b->row * c->ncols;
  b->end = b->index + c->ncols;
  dvm_ref builder = dvm_new_object(vm, cls);
  if (!builder) {
    free(b);
    return false;
  }
  host_data_set(vm, builder, b, matrix_row_destroy);
  RETL(builder);
}

static struct sq_row_builder *row_builder_of(struct dvm *vm, dvm_ref self)
{
  return host_data(vm, self);
}

static bool row_builder_add_object(struct dvm *vm, dvm_ref self,
                                   const union dvm_value *args, int nargs,
                                   union dvm_value *out)
{
  (void)nargs;
  struct sq_row_builder *b = row_builder_of(vm, self);
  if (!b || !b->c) {
    dvm__throw(vm, "java/lang/IllegalStateException", "MatrixCursor$RowBuilder");
    return false;
  }
  /* AbstractCursor's contract: after the last column of the row, every add is
   * a CursorIndexOutOfBoundsException ("No more columns left."). */
  if (b->index == b->end) {
    dvm__throw(vm, "android/database/CursorIndexOutOfBoundsException",
               "No more columns left.");
    return false;
  }
  if (!cell_from_object(vm, ARG(0).l, b->c->cells + (size_t)b->index)) return false;
  ++b->index;
  RETL(self);
}

static bool row_builder_add_hint(struct dvm *vm, dvm_ref self,
                                 const union dvm_value *args, int nargs,
                                 union dvm_value *out)
{
  (void)nargs;
  struct sq_row_builder *b = row_builder_of(vm, self);
  if (!b || !b->c) {
    dvm__throw(vm, "java/lang/IllegalStateException", "MatrixCursor$RowBuilder");
    return false;
  }
  const char *name;
  if (!sq_str(vm, ARG(0).l, &name)) {
    dvm__throw(vm, "java/lang/NullPointerException", "columnName");
    return false;
  }
  for (int i = 0; i < b->c->ncols; ++i)
    if (!strcmp(b->c->names[i], name) &&
        !cell_from_object(vm, ARG(1).l,
                          b->c->cells + (size_t)b->row * (size_t)b->c->ncols + (size_t)i))
      return false;
  RETL(self);
}

static bool row_builder_add_at(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)nargs;
  struct sq_row_builder *b = row_builder_of(vm, self);
  if (!b || !b->c) {
    dvm__throw(vm, "java/lang/IllegalStateException", "MatrixCursor$RowBuilder");
    return false;
  }
  const long at = (long)b->row * b->c->ncols + ARG(0).i;
  /* The Java builder indexes an array here; a bad index is that exception. */
  if (at < 0 || at >= (long)b->c->nrows * b->c->ncols) {
    dvm__throw(vm, "android/database/CursorIndexOutOfBoundsException",
               "Index %ld requested, with a size of %d", at, b->c->nrows * b->c->ncols);
    return false;
  }
  if (!cell_from_object(vm, ARG(1).l, b->c->cells + (size_t)at)) return false;
  RETL(self);
}

const struct dvm_sqlite_method dvm_sqlite_matrix_row_builder_methods[] = {
  { "add", "(Ljava/lang/Object;)Landroid/database/MatrixCursor$RowBuilder;", row_builder_add_object, 0 },
  { "add", "(Ljava/lang/String;Ljava/lang/Object;)Landroid/database/MatrixCursor$RowBuilder;", row_builder_add_hint, 0 },
  { "add", "(ILjava/lang/Object;)Landroid/database/MatrixCursor$RowBuilder;", row_builder_add_at, 0 },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_method dvm_sqlite_matrix_cursor_methods[] = {
  { "<init>", "([Ljava/lang/String;)V", matrix_init, 0 },
  { "<init>", "([Ljava/lang/String;I)V", matrix_init, 0 },
  { "addRow", "([Ljava/lang/Object;)V", matrix_add_row, 0 },
  { "newRow", "()Landroid/database/MatrixCursor$RowBuilder;", matrix_new_row, 0 },
  { NULL, NULL, NULL, 0 }
};


/* --- SQL building -------------------------------------------------------- */

struct sq_text {
  char *p;
  size_t n, cap;
  bool failed;
};

static void text_add(struct sq_text *t, const char *s)
{
  if (t->failed || !s) return;
  const size_t n = strlen(s);
  if (t->n + n + 1 > t->cap) {
    size_t cap = (t->n + n + 1) * 2;
    char *grown = realloc(t->p, cap);
    if (!grown) {
      t->failed = true;
      return;
    }
    t->p = grown;
    t->cap = cap;
  }
  memcpy(t->p + t->n, s, n + 1);
  t->n += n;
}

static void text_clause(struct sq_text *t, const char *keyword, const char *value)
{
  if (!value || !*value) return;
  text_add(t, keyword);
  text_add(t, value);
}

/* --- ContentValues ------------------------------------------------------- */

struct sq_values {
  int n;
  char **keys;
  struct sq_cell *cells;
};

static void values_free(struct sq_values *v)
{
  for (int i = 0; i < v->n; ++i) {
    free(v->keys[i]);
    free(v->cells[i].p);
  }
  free(v->keys);
  free(v->cells);
  memset(v, 0, sizeof *v);
}

static bool call_ref(struct dvm *vm, dvm_ref obj, const char *name, const char *sig,
                     const union dvm_value *args, int nargs, union dvm_value *out)
{
  struct dvm_class *c = dvm_object_class(vm, obj);
  struct dvm_method *m = c ? dvm_find_method(vm, c, name, sig) : NULL;
  if (!m) {
    dvm__throw(vm, "java/lang/NoSuchMethodError", "%s%s", name, sig);
    return false;
  }
  return dvm_call(vm, m, obj, (union dvm_value *)args, nargs, out);
}

/* The entries of a ContentValues, through its own keySet()/get(). */
static bool values_read(struct dvm *vm, dvm_ref cv, struct sq_values *out)
{
  memset(out, 0, sizeof *out);
  if (!cv) return true;
  union dvm_value set = { 0 }, it = { 0 };
  if (!call_ref(vm, cv, "keySet", "()Ljava/util/Set;", NULL, 0, &set) || !set.l) return true;
  if (!call_ref(vm, set.l, "iterator", "()Ljava/util/Iterator;", NULL, 0, &it)) return false;
  int cap = 0;
  for (;;) {
    union dvm_value more = { 0 }, key = { 0 }, val = { 0 };
    if (!call_ref(vm, it.l, "hasNext", "()Z", NULL, 0, &more)) goto fail;
    if (!more.i) break;
    if (!call_ref(vm, it.l, "next", "()Ljava/lang/Object;", NULL, 0, &key)) goto fail;
    union dvm_value k = { .l = key.l };
    if (!call_ref(vm, cv, "get", "(Ljava/lang/String;)Ljava/lang/Object;", &k, 1, &val)) goto fail;
    if (out->n == cap) {
      cap = cap ? cap * 2 : 8;
      char **kk = realloc(out->keys, (size_t)cap * sizeof *kk);
      struct sq_cell *cc = realloc(out->cells, (size_t)cap * sizeof *cc);
      if (kk) out->keys = kk;
      if (cc) out->cells = cc;
      if (!kk || !cc) {
        dvm__throw(vm, "java/lang/OutOfMemoryError", "ContentValues");
        goto fail;
      }
    }
    const char *name = key.l ? dvm_string_utf8(vm, key.l) : "";
    out->keys[out->n] = strdup(name ? name : "");
    memset(&out->cells[out->n], 0, sizeof out->cells[0]);
    out->cells[out->n].type = SQ_NULL;
    ++out->n;
    if (!cell_from_object(vm, val.l, &out->cells[out->n - 1])) goto fail;
  }
  return true;
fail:
  values_free(out);
  return false;
}

/* --- running prepared SQL ------------------------------------------------ */

/* Executes `sql` once with `binds`; `changes`/`rowid` report the result. */
static bool sq_run_update(struct dvm *vm, struct sq_db *d, const char *sql,
                          const struct sq_binds *binds, int *changes,
                          int64_t *rowid)
{
  if (!sq_wait_primary(vm, d, 0)) return false;
  sqlite3_stmt *st = NULL;
  int rc = sq.prepare_v2(d->db, sql, -1, &st, NULL);
  if (rc != SQ_OK) {
    sq_throw(vm, d->db, rc, "while compiling", sql);
    return false;
  }
  if (!st) {
    if (changes) *changes = 0;
    return true;
  }
  if (!binds_bind(vm, d, st, binds, sql)) {
    sq.finalize(st);
    return false;
  }
  while ((rc = sq.step(st)) == SQ_ROW) {}
  sq.finalize(st);
  if (rc != SQ_DONE) {
    sq_throw(vm, d->db, rc, "while executing", sql);
    return false;
  }
  if (changes) *changes = sq.changes(d->db);
  if (rowid) *rowid = sq.last_insert_rowid(d->db);
  return true;
}

static const char *const k_conflict[] = {
  "", " OR ROLLBACK", " OR ABORT", " OR FAIL", " OR IGNORE", " OR REPLACE"
};

/* Platform settings use one host database for the virtual device environment,
 * shared by app processes. No app's guest filesystem mapping owns this file. */
/* Per-VM state of this module (see luna_vm.h). */
struct dvm_sqlite_vm_state {
  pthread_mutex_t settings_mutex;
  struct sq_db settings_db;
  char settings_path[1024];
};
static void dvm_sqlite_vm_init(void *p)
{
  struct dvm_sqlite_vm_state *s = p;
  (void)s;
  { static pthread_mutex_t tmp_settings_mutex = PTHREAD_MUTEX_INITIALIZER; memcpy(&s->settings_mutex, &tmp_settings_mutex, sizeof tmp_settings_mutex); }
}
static inline struct dvm_sqlite_vm_state *dvm_sqlite_vm(void)
{
  return luna_vm_module(LUNA_VM_DVM_SQLITE, sizeof(struct dvm_sqlite_vm_state), dvm_sqlite_vm_init);
}
#define settings_mutex (dvm_sqlite_vm()->settings_mutex)
#define settings_db (dvm_sqlite_vm()->settings_db)
#define settings_path (dvm_sqlite_vm()->settings_path)

static bool settings_failure(struct dvm *vm, sqlite3 *db, int rc)
{
  if (vm) sq_throw(vm, db, rc, "accessing platform settings", NULL);
  else fprintf(stderr, "[settings] SQLite error %d: %s\n", rc, db ? sq.errmsg(db) : "open failed");
  return false;
}
static bool settings_exec(struct dvm *vm, const char *sql)
{
  sqlite3_stmt *st = NULL;
  int rc = sq.prepare_v2(settings_db.db, sql, -1, &st, NULL);
  if (rc == SQ_OK) rc = sq.step(st);
  if (st) sq.finalize(st);
  return rc == SQ_DONE || settings_failure(vm, settings_db.db, rc);
}
/* Increment once per real boot, atomically with its identity. Process restarts
 * do not change this count; persisted elapsed-time users can detect a reboot. */
static bool settings_record_boot(struct dvm *vm)
{
  char id[64];
  if (!luna_os_boot_id(id, sizeof id)) return true;
  sqlite3_stmt *st = NULL;
  int rc = sq.prepare_v2(settings_db.db,
                         "SELECT value FROM settings WHERE namespace='_device' AND name='boot_id'", -1, &st, NULL);
  if (rc == SQ_OK) rc = sq.step(st);
  bool same = rc == SQ_ROW && sq.column_text(st, 0) &&
              !strcmp((const char *)sq.column_text(st, 0), id);
  if (st) sq.finalize(st);
  if (rc != SQ_ROW && rc != SQ_DONE) return settings_failure(vm, settings_db.db, rc);
  if (same) return true;
  if (!settings_exec(vm, "INSERT INTO settings(namespace,name,value) VALUES ('global','boot_count','1')"
                         " ON CONFLICT(namespace,name) DO UPDATE SET value=CAST(COALESCE(value,'0') AS INTEGER)+1")) return false;
  st = NULL;
  rc = sq.prepare_v2(settings_db.db,
                     "INSERT INTO settings(namespace,name,value) VALUES ('_device','boot_id',?)"
                     " ON CONFLICT(namespace,name) DO UPDATE SET value=excluded.value", -1, &st, NULL);
  if (rc == SQ_OK) rc = sq.bind_text(st, 1, id, -1, SQ_TRANSIENT);
  if (rc == SQ_OK) rc = sq.step(st);
  if (st) sq.finalize(st);
  return rc == SQ_DONE || settings_failure(vm, settings_db.db, rc);
}

/* Called under settings_mutex; profile changes in host tests reopen the store. */
static bool settings_open(struct dvm *vm)
{
  char directory[1024], path[1024];
  if (luna_google_accounts_directory(getenv("LUNARIA_DATA_ROOT"), luna_google_profile_current(),
                                     directory, sizeof directory) ||
      snprintf(path, sizeof path, "%s/settings.db", directory) >= (int)sizeof path) {
    if (vm) dvm__throw(vm, "android/database/sqlite/SQLiteCantOpenDatabaseException", "No platform settings directory");
    return false;
  }
  if (!sq_load()) {
    if (vm) sq_unavailable(vm);
    return false;
  }
  if (settings_db.db && !strcmp(path, settings_path)) return true;
  if (settings_db.db) sq.close_v2(settings_db.db);
  memset(&settings_db, 0, sizeof settings_db);
  sq_make_parent_dirs(path);
  int rc = sq.open_v2(path, &settings_db.db, SQ_OPEN_READWRITE | SQ_OPEN_CREATE, NULL);
  if (rc != SQ_OK) {
    settings_failure(vm, settings_db.db, rc);
    if (settings_db.db) sq.close_v2(settings_db.db);
    settings_db.db = NULL;
    return false;
  }
  sq.busy_timeout(settings_db.db, 2500);
  snprintf(settings_path, sizeof settings_path, "%s", path);
  bool ok = settings_exec(vm, "BEGIN IMMEDIATE");
  sqlite3_stmt *st = NULL;
  bool exists = false;
  if (ok) {
    rc = sq.prepare_v2(settings_db.db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='settings'", -1, &st, NULL);
    if (rc == SQ_OK) {
      rc = sq.step(st);
      exists = rc == SQ_ROW;
    }
    if (st) sq.finalize(st);
    ok = rc == SQ_ROW || rc == SQ_DONE || settings_failure(vm, settings_db.db, rc);
  }
  if (ok && !exists) {
    ok = settings_exec(vm, "CREATE TABLE settings (_id INTEGER PRIMARY KEY, namespace TEXT NOT NULL, name TEXT NOT NULL, value TEXT, UNIQUE(namespace,name))") &&
         settings_exec(vm, "INSERT INTO settings(namespace,name,value) VALUES ('secure','user_setup_complete','1'),('global','device_provisioned','1')");
  }
  if (ok) ok = settings_record_boot(vm);
  if (ok) ok = settings_exec(vm, "COMMIT");
  if (!ok) {
    settings_exec(NULL, "ROLLBACK");
    sq.close_v2(settings_db.db);
    settings_db.db = NULL;
  }
  return ok;
}

bool dvm_settings_read(struct dvm *vm, const char *table, const char *name,
                       char **value, bool *present)
{
  *value = NULL;
  *present = false;
  /* Framework defaults also work before a data directory is selected. */
  if (!getenv("LUNARIA_DATA_ROOT")) return true;
  pthread_mutex_lock(&settings_mutex);
  bool ok = settings_open(vm);
  sqlite3_stmt *st = NULL;
  int rc = SQ_OK;
  if (ok) {
    rc = sq.prepare_v2(settings_db.db, "SELECT value FROM settings WHERE namespace=? AND name=?", -1, &st, NULL);
    if (rc == SQ_OK) rc = sq.bind_text(st, 1, table, -1, SQ_TRANSIENT);
    if (rc == SQ_OK) rc = sq.bind_text(st, 2, name, -1, SQ_TRANSIENT);
    if (rc == SQ_OK) rc = sq.step(st);
    if (rc == SQ_ROW) {
      *present = true;
      const char *text = (const char *)sq.column_text(st, 0);
      if (text && !(*value = strdup(text))) rc = SQ_NOMEM;
    }
    ok = rc == SQ_ROW || rc == SQ_DONE || settings_failure(vm, settings_db.db, rc);
  }
  if (st) sq.finalize(st);
  pthread_mutex_unlock(&settings_mutex);
  return ok;
}

bool dvm_settings_write(struct dvm *vm, const char *table, const char *name,
                        const char *value, bool remove, int *changed)
{
  pthread_mutex_lock(&settings_mutex);
  bool ok = settings_open(vm);
  sqlite3_stmt *st = NULL;
  if (ok) {
    const char *sql = remove ? "DELETE FROM settings WHERE namespace=? AND name=?"
                      : "INSERT INTO settings(namespace,name,value) VALUES (?,?,?) ON CONFLICT(namespace,name) DO UPDATE SET value=excluded.value";
    int rc = sq.prepare_v2(settings_db.db, sql, -1, &st, NULL);
    if (rc == SQ_OK) rc = sq.bind_text(st, 1, table, -1, SQ_TRANSIENT);
    if (rc == SQ_OK) rc = sq.bind_text(st, 2, name, -1, SQ_TRANSIENT);
    if (rc == SQ_OK && !remove) rc = value ? sq.bind_text(st, 3, value, -1, SQ_TRANSIENT) : sq.bind_null(st, 3);
    if (rc == SQ_OK) rc = sq.step(st);
    ok = rc == SQ_DONE || settings_failure(vm, settings_db.db, rc);
    if (ok && changed) *changed = sq.changes(settings_db.db);
  }
  if (st) sq.finalize(st);
  pthread_mutex_unlock(&settings_mutex);
  return ok;
}

/* The provider accepts column names, not SQL expressions. The virtual android_id
 * row preserves the framework's caller-specific identity until SSAID is modeled. */
dvm_ref dvm_settings_query(struct dvm *vm, const char *table, const char *name,
                           dvm_ref projection, const char *android_id)
{
  char sql[2048] = "SELECT ";
  const char *defaults[] = {"_id", "name", "value", "is_preserved_in_restore"};
  unsigned count = projection ? dvm_array_length(vm, projection) : 4;
  dvm_ref *columns = projection ? dvm_array_data(vm, projection) : NULL;
  if (!count || count > 64) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Invalid settings projection");
    return 0;
  }
  for (unsigned i = 0; i < count; ++i) {
    const char *col = columns ? dvm_string_utf8(vm, columns[i]) : defaults[i];
    bool valid = false;
    for (unsigned j = 0; col && j < 4; ++j) if (!strcmp(col, defaults[j])) valid = true;
    if (!valid || strlen(sql) + (col ? strlen(col) : 0) + 4 >= sizeof sql) {
      dvm__throw(vm, "java/lang/IllegalArgumentException", "Invalid settings column");
      return 0;
    }
    if (i) strcat(sql, ",");
    strcat(sql, col);
  }
  strcat(sql, " FROM (SELECT CAST(_id AS TEXT) AS _id,name,value,'false' AS is_preserved_in_restore FROM settings WHERE namespace=?1"
              " UNION ALL SELECT '-1','android_id',?2,'false' WHERE ?1='secure' AND ?2 IS NOT NULL"
              " AND NOT EXISTS(SELECT 1 FROM settings WHERE namespace=?1 AND name='android_id'))");
  if (name) strcat(sql, " WHERE name=?3");
  struct sq_cell cells[3] = {{.type=SQ_TEXT,.p=(char *)table,.n=(int)strlen(table)},
    {.type=android_id ? SQ_TEXT : SQ_NULL,.p=(char *)android_id,.n=android_id ? (int)strlen(android_id) : 0},
    {.type=name ? SQ_TEXT : SQ_NULL,.p=(char *)name,.n=name ? (int)strlen(name) : 0}
  };
  struct sq_binds binds = {.n=name ? 3 : 2,.v=cells};
  pthread_mutex_lock(&settings_mutex);
  dvm_ref result = settings_open(vm) ? sq_run_query(vm, &settings_db, sql, &binds) : 0;
  pthread_mutex_unlock(&settings_mutex);
  return result;
}

/* --- SQLiteDatabase methods ---------------------------------------------- */

static bool db_exec_sql(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)out;
  struct sq_db *d = db_of(vm, self);
  const char *sql;
  if (!d) return false;
  if (!sq_str(vm, ARG(0).l, &sql)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "sql must not be null.");
    return false;
  }
  if (nargs > 1) {
    struct sq_binds *b = binds_from_array(vm, ARG(1).l, true);
    if (!b) return false;
    bool ok = sq_run_update(vm, d, sql, b, NULL, NULL);
    binds_free(b);
    return ok;
  }
  return sq_run_update(vm, d, sql, NULL, NULL, NULL);
}

static void binds_destroy(void *p);
static bool db_raw_query(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  const char *sql;
  if (!d) return false;
  /* rawQuery(sql, args) / rawQueryWithFactory(factory, sql, args, editTable) */
  const int a = nargs >= 4 ? 1 : 0;
  if (!sq_str(vm, ARG(a).l, &sql)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "sql must not be null.");
    return false;
  }
  struct sq_binds *b = binds_from_array(vm, ARG(a + 1).l, false);
  if (!b) return false;
  if (a && ARG(0).l) {
    /* A CursorFactory (androidx.sqlite's FrameworkSQLiteDatabase hands every Room
     * query through one): it receives the SQLiteQuery, binds its own arguments
     * into it and builds the SQLiteCursor, which is what runs the statement. */
    struct dvm_class *qc = dvm__class_by_desc(vm, QUERY_DESC);
    dvm_ref q = qc ? dvm_new_object(vm, qc) : 0;
    if (!q) {
      binds_free(b);
      RETL(0);
    }
    dvm_pin(vm, q);
    (void)(dvm_set_field)(vm, q, "database", "Landroid/database/sqlite/SQLiteDatabase;", (union dvm_value) {
      .l = self
    });
    (void)(dvm_set_field)(vm, q, "sql", "Ljava/lang/String;", ARG(1));
    host_data_set(vm, q, b, binds_destroy);   /* the query owns its arguments now */
    struct dvm_class *fc = dvm_object_class(vm, ARG(0).l);
    struct dvm_method *nc = fc ? dvm_find_method(vm, fc, "newCursor",
                            "(Landroid/database/sqlite/SQLiteDatabase;Landroid/database/sqlite/SQLiteCursorDriver;"
                            "Ljava/lang/String;Landroid/database/sqlite/SQLiteQuery;)Landroid/database/Cursor;") : NULL;
    union dvm_value call[4] = { { .l = self }, { .l = 0 }, ARG(3), { .l = q } }, cursor = { 0 };
    const bool ok = nc ? dvm_call(vm, nc, ARG(0).l, call, 4, &cursor)
                    : (dvm__throw(vm, "java/lang/AbstractMethodError", "CursorFactory.newCursor"), false);
    dvm_unpin(vm, q);
    if (!ok) return false;
    RETL(cursor.l);
  }
  dvm_ref c = sq_run_query(vm, d, sql, b);
  binds_free(b);
  if (!c) return false;
  RETL(c);
}

/* query(...): table, columns, selection, args, groupBy, having, orderBy[, limit],
 * optionally preceded by `distinct`. */
static bool db_query(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  const bool distinct = nargs == 9;
  const int a = distinct ? 1 : 0;
  const char *table;
  if (!sq_str(vm, ARG(a).l, &table)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Table name cannot be null");
    return false;
  }
  struct sq_text t = { 0 };
  text_add(&t, distinct && ARG(0).i ? "SELECT DISTINCT " : "SELECT ");
  struct dvm_object *cols = ARG(a + 1).l ? dvm__obj(vm, ARG(a + 1).l) : NULL;
  if (cols && cols->kind == DVM_OBJ_ARRAY && cols->length) {
    for (uint32_t i = 0; i < cols->length; ++i) {
      text_add(&t, i ? ", " : "");
      const char *c = ((dvm_ref *)cols->data)[i] ? dvm_string_utf8(vm, ((dvm_ref *)cols->data)[i]) : "NULL";
      text_add(&t, c);
    }
  } else text_add(&t, "*");
  text_add(&t, " FROM ");
  text_add(&t, table);
  const char *where = ARG(a + 2).l ? dvm_string_utf8(vm, ARG(a + 2).l) : NULL;
  const char *group = ARG(a + 4).l ? dvm_string_utf8(vm, ARG(a + 4).l) : NULL;
  const char *having = ARG(a + 5).l ? dvm_string_utf8(vm, ARG(a + 5).l) : NULL;
  const char *order = ARG(a + 6).l ? dvm_string_utf8(vm, ARG(a + 6).l) : NULL;
  const char *limit = nargs > a + 7 && ARG(a + 7).l ? dvm_string_utf8(vm, ARG(a + 7).l) : NULL;
  text_clause(&t, " WHERE ", where);
  text_clause(&t, " GROUP BY ", group);
  text_clause(&t, " HAVING ", having);
  text_clause(&t, " ORDER BY ", order);
  text_clause(&t, " LIMIT ", limit);
  if (t.failed) {
    free(t.p);
    dvm__throw(vm, "java/lang/OutOfMemoryError", "query");
    return false;
  }
  struct sq_binds *b = binds_from_array(vm, ARG(a + 3).l, false);
  dvm_ref c = b ? sq_run_query(vm, d, t.p, b) : 0;
  binds_free(b);
  free(t.p);
  if (!c) return false;
  RETL(c);
}

static bool db_insert_impl(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, int conflict, bool or_throw, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  const char *table, *hack = ARG(1).l ? dvm_string_utf8(vm, ARG(1).l) : NULL;
  if (!sq_str(vm, ARG(0).l, &table)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Table name cannot be null");
    return false;
  }
  struct sq_values v;
  if (!values_read(vm, ARG(2).l, &v)) return false;
  struct sq_text t = { 0 };
  text_add(&t, "INSERT");
  text_add(&t, k_conflict[conflict < 0 || conflict > 5 ? 0 : conflict]);
  text_add(&t, " INTO ");
  text_add(&t, table);
  text_add(&t, "(");
  struct sq_binds *b = NULL;
  if (v.n > 0) {
    for (int i = 0; i < v.n; ++i) {
      text_add(&t, i ? "," : "");
      text_add(&t, v.keys[i]);
    }
    text_add(&t, ") VALUES (");
    for (int i = 0; i < v.n; ++i) text_add(&t, i ? ",?" : "?");
    b = binds_make(v.n);
    for (int i = 0; b && i < v.n; ++i) {
      b->v[i] = v.cells[i];
      v.cells[i].p = NULL;
    }
  } else if (hack && *hack) {
    text_add(&t, hack);
    text_add(&t, ") VALUES (NULL");
  } else {
    free(t.p);
    values_free(&v);
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "Empty values");
    return false;
  }
  text_add(&t, ")");
  values_free(&v);
  int64_t rowid = -1;
  int changes = 0;
  bool ok = !t.failed && sq_run_update(vm, d, t.p, b, &changes, &rowid);
  binds_free(b);
  free(t.p);
  if (!ok) {
    if (or_throw) return false;
    /* insert() logs the failure and answers -1. */
    char text[256];
    dvm_describe_exception(vm, dvm_exception(vm), text, sizeof text);
    dvm_clear_exception(vm);
    fprintf(stderr, "[sqlite] Error inserting into %s: %s\n", table, text);
    RETJ(-1);
  }
  RETJ(changes > 0 ? rowid : -1);
}

static bool db_insert(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  return db_insert_impl(vm, self, args, nargs, 0, false, out);
}

static bool db_insert_or_throw(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                               int nargs, union dvm_value *out)
{
  return db_insert_impl(vm, self, args, nargs, 0, true, out);
}

static bool db_insert_with_conflict(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                    int nargs, union dvm_value *out)
{
  return db_insert_impl(vm, self, args, nargs, ARG(3).i, true, out);
}

static bool db_replace(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  return db_insert_impl(vm, self, args, nargs, 5, false, out);
}

static bool db_replace_or_throw(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  return db_insert_impl(vm, self, args, nargs, 5, true, out);
}

static bool db_update_impl(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, int conflict, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  const char *table;
  if (!sq_str(vm, ARG(0).l, &table)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Table name cannot be null");
    return false;
  }
  struct sq_values v;
  if (!values_read(vm, ARG(1).l, &v)) return false;
  if (!v.n) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Empty values");
    return false;
  }
  const char *where = ARG(2).l ? dvm_string_utf8(vm, ARG(2).l) : NULL;
  struct dvm_object *wa = ARG(3).l ? dvm__obj(vm, ARG(3).l) : NULL;
  const int nwhere = wa && wa->kind == DVM_OBJ_ARRAY ? (int)wa->length : 0;
  struct sq_text t = { 0 };
  text_add(&t, "UPDATE");
  text_add(&t, k_conflict[conflict < 0 || conflict > 5 ? 0 : conflict]);
  text_add(&t, " ");
  text_add(&t, table);
  text_add(&t, " SET ");
  struct sq_binds *b = binds_make(v.n + nwhere);
  for (int i = 0; b && i < v.n; ++i) {
    text_add(&t, i ? "," : "");
    text_add(&t, v.keys[i]);
    text_add(&t, "=?");
    b->v[i] = v.cells[i];
    v.cells[i].p = NULL;
  }
  text_clause(&t, " WHERE ", where);
  for (int i = 0; b && i < nwhere; ++i) {
    dvm_ref s = ((dvm_ref *)wa->data)[i];
    if (!cell_from_object(vm, s, &b->v[v.n + i])) {
      binds_free(b);
      b = NULL;
    }
  }
  values_free(&v);
  int changes = 0;
  bool ok = b && !t.failed && sq_run_update(vm, d, t.p, b, &changes, NULL);
  binds_free(b);
  free(t.p);
  if (!ok) {
    if (!vm->exception) dvm__throw(vm, "java/lang/OutOfMemoryError", "update");
    return false;
  }
  RETI(changes);
}

static bool db_update(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  return db_update_impl(vm, self, args, nargs, 0, out);
}

static bool db_update_with_conflict(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                    int nargs, union dvm_value *out)
{
  return db_update_impl(vm, self, args, nargs, ARG(4).i, out);
}

static bool db_delete(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  const char *table;
  if (!sq_str(vm, ARG(0).l, &table)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Table name cannot be null");
    return false;
  }
  struct sq_text t = { 0 };
  text_add(&t, "DELETE FROM ");
  text_add(&t, table);
  text_clause(&t, " WHERE ", ARG(1).l ? dvm_string_utf8(vm, ARG(1).l) : NULL);
  struct sq_binds *b = binds_from_array(vm, ARG(2).l, false);
  int changes = 0;
  bool ok = b && !t.failed && sq_run_update(vm, d, t.p, b, &changes, NULL);
  binds_free(b);
  free(t.p);
  if (!ok) return false;
  RETI(changes);
}

enum { SQ_TX_DEFERRED, SQ_TX_IMMEDIATE, SQ_TX_EXCLUSIVE };

static void db_release_primary(struct dvm *vm, struct sq_db *d)
{
  d->owner = 0;
  if (d->closed) {
    sq.close_v2(d->db);
    d->db = NULL;
    dvm_unpin(vm, d->object);
  }
  dvm_gil_notify_for((uintptr_t)d);
}

static void db_rollback_preserving_error(struct dvm *vm, struct sq_db *d)
{
  dvm_ref error = dvm_exception(vm);
  dvm_pin(vm, error);
  dvm_clear_exception(vm);
  (void)sq_exec(vm, d, "ROLLBACK");
  vm->exception = error;
  dvm_unpin(vm, error);
}

/* SQLite owns the outer transaction. Each nested level has its own listener
 * and success state, and failure propagates up the stack. */
static bool db_begin(struct dvm *vm, struct sq_db *d, int mode, dvm_ref listener,
                     dvm_ref signal)
{
  if (!d || !sq_wait_primary(vm, d, signal)) return false;
  if (d->transaction && (d->transaction->success || d->transaction->ending)) {
    dvm__throw(vm, "java/lang/IllegalStateException",
               "%s", d->transaction->ending ? "The transaction is already ending." :
                    "Cannot perform this operation because the transaction has already been marked successful.");
    return false;
  }
  struct sq_transaction *tx = calloc(1, sizeof *tx);
  if (!tx) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "SQLite transaction");
    return false;
  }
  bool outer = !d->transaction;
  bool acquired = !d->owner;
  if (outer) {
    if (acquired) d->owner = dvm__current_thread(vm);
    const char *sql = mode == SQ_TX_IMMEDIATE ? "BEGIN IMMEDIATE"
                      : mode == SQ_TX_EXCLUSIVE ? "BEGIN EXCLUSIVE" : "BEGIN DEFERRED";
    if (!sq_exec(vm, d, sql)) {
      if (acquired) db_release_primary(vm, d);
      free(tx);
      return false;
    }
  }
  union dvm_value ignored = {0};
  if (listener && !call_ref(vm, listener, "onBegin", "()V", NULL, 0, &ignored)) {
    if (outer) {
      db_rollback_preserving_error(vm, d);
      db_release_primary(vm, d);
    }
    free(tx);
    return false;
  }
  tx->parent = d->transaction;
  tx->listener = listener;
  dvm_pin(vm, listener);
  d->transaction = tx;
  return true;
}

static bool db_begin_exclusive(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                               int nargs, union dvm_value *out)
{
  (void)out;
  return db_begin(vm, db_of(vm, self), SQ_TX_EXCLUSIVE, ARG(0).l, 0);
}

static bool db_begin_immediate(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                               int nargs, union dvm_value *out)
{
  (void)out;
  return db_begin(vm, db_of(vm, self), SQ_TX_IMMEDIATE, ARG(0).l, 0);
}

static struct sq_transaction *db_thread_transaction(struct dvm *vm, struct sq_db *d)
{
  return d->owner && d->owner == dvm__current_thread(vm) ? d->transaction : NULL;
}

static bool db_no_transaction(struct dvm *vm)
{
  dvm__throw(vm, "java/lang/IllegalStateException",
             "Cannot perform this operation because there is no current transaction.");
  return false;
}

static bool db_mark_success(struct dvm *vm, struct sq_db *d)
{
  if (!d) return false;
  struct sq_transaction *tx = db_thread_transaction(vm, d);
  if (!tx) return db_no_transaction(vm);
  if (tx->success) {
    dvm__throw(vm, "java/lang/IllegalStateException",
               "setTransactionSuccessful may only be called once per call to beginTransaction");
    return false;
  }
  tx->success = true;
  return true;
}

static bool db_set_success(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  return db_mark_success(vm, db_of(vm, self));
}

static bool db_finish_transaction(struct dvm *vm, struct sq_db *d, dvm_ref signal)
{
  if (!d) return false;
  struct sq_transaction *tx = db_thread_transaction(vm, d);
  if (!tx) return db_no_transaction(vm);
  if (tx->ending) {
    dvm__throw(vm, "java/lang/IllegalStateException", "The transaction is already ending.");
    return false;
  }
  if (!sq_check_canceled(vm, signal)) return false;
  tx->ending = true;
  bool commit = tx->success && !tx->child_failed;
  union dvm_value ignored = {0};
  bool notified = !tx->listener ||
                  call_ref(vm, tx->listener, commit ? "onCommit" : "onRollback", "()V", NULL, 0, &ignored);
  d->transaction = tx->parent;
  dvm_unpin(vm, tx->listener);
  free(tx);
  if (d->transaction) {
    if (!commit || !notified) d->transaction->child_failed = true;
    return notified;
  }

  bool ok = false;
  if (!notified) {
    db_rollback_preserving_error(vm, d);
  } else {
    ok = sq_exec(vm, d, commit ? "COMMIT" : "ROLLBACK");
    /* A failed commit can leave the native transaction open. */
    if (!ok && commit) db_rollback_preserving_error(vm, d);
  }
  db_release_primary(vm, d);
  return ok;
}

static bool db_end(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                   int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  struct sq_db *d = host_data(vm, self);
  if (!d || (d->closed && !db_thread_transaction(vm, d))) d = db_of(vm, self);
  return db_finish_transaction(vm, d, 0);
}

static bool db_in_transaction(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  RETI(db_thread_transaction(vm, d) != NULL);
}

static bool db_thread_session(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value local = {0}, session = {0}, ignored = {0};
  (void)(dvm_get_field)(vm, self, "mThreadSession", "Ljava/lang/ThreadLocal;", &local);
  if (local.l) {
    if (!call_ref(vm, local.l, "get", "()Ljava/lang/Object;", NULL, 0, &session)) return false;
    if (session.l) RETL(session.l);
  }
  if (!db_of(vm, self)) return false;
  if (!local.l) {
    local.l = dvm_new_object(vm, dvm__class_by_desc(vm, "Ljava/lang/ThreadLocal;"));
    if (!local.l) return false;
    if (!(dvm_set_field)(vm, self, "mThreadSession", "Ljava/lang/ThreadLocal;", local)) return false;
  }
  session.l = dvm_new_object(vm, dvm__class_by_desc(vm, SESSION_DESC));
  if (!session.l) return false;
  if (!(dvm_set_field)(vm, session.l, "database", DB_DESC, (union dvm_value){.l = self})) return false;
  if (!call_ref(vm, local.l, "set", "(Ljava/lang/Object;)V", &session, 1, &ignored)) return false;
  RETL(session.l);
}

static struct sq_db *session_database(struct dvm *vm, dvm_ref self)
{
  union dvm_value database = {0};
  (void)(dvm_get_field)(vm, self, "database", DB_DESC, &database);
  return host_data(vm, database.l);
}

static bool session_begin(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)out;
  return db_begin(vm, session_database(vm, self), ARG(0).i, ARG(1).l, ARG(3).l);
}

static bool session_end(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)out;
  return db_finish_transaction(vm, session_database(vm, self), ARG(0).l);
}

static bool session_success(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  return db_mark_success(vm, session_database(vm, self));
}

static bool session_has_transaction(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                    int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = session_database(vm, self);
  RETI(d && db_thread_transaction(vm, d));
}

static bool db_is_open(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = host_data(vm, self);
  RETI(d && !d->closed);
}

static bool db_is_read_only(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  RETI(d->readonly);
}

static bool db_close(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  struct sq_db *d = host_data(vm, self);
  if (!d) return true;
  while (d->busy_wait && !d->closed) {
    if (dvm_is_stopping(vm)) return true;
    dvm_gil_wait_for_ns(vm, (uintptr_t)d, UINT64_MAX);
  }
  if (d->closed) return true;
  d->closed = true;
  if (!d->owner) db_release_primary(vm, d);
  else dvm_gil_notify_for((uintptr_t)d);
  return true;
}

static bool db_get_path(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value p = { 0 };
  (void)(dvm_get_field)(vm, self, "path", "Ljava/lang/String;", &p);
  RETL(p.l);
}

static bool db_get_version(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = db_of(vm, self);
  int64_t v;
  if (!d || !sq_query_int(vm, d, "PRAGMA user_version", &v)) return false;
  RETI((int32_t)v);
}

static bool db_set_version(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)out;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  char sql[64];
  snprintf(sql, sizeof sql, "PRAGMA user_version = %d", ARG(0).i);
  return sq_exec(vm, d, sql);
}

static bool db_need_upgrade(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  int64_t v;
  if (!d || !sq_query_int(vm, d, "PRAGMA user_version", &v)) return false;
  RETI(ARG(0).i > v);
}

static bool db_enable_wal(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  if (!d->wal && !sq_exec(vm, d, "PRAGMA journal_mode=WAL")) return false;
  d->wal = true;
  RETI(1);
}

static bool db_disable_wal(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  if (d->wal && !sq_exec(vm, d, "PRAGMA journal_mode=DELETE")) return false;
  d->wal = false;
  return true;
}

static bool db_is_wal(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  RETI(d->wal);
}

static bool db_set_foreign_keys(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)out;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  return sq_exec(vm, d, ARG(0).i ? "PRAGMA foreign_keys=ON" : "PRAGMA foreign_keys=OFF");
}

static bool db_page_size(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = db_of(vm, self);
  int64_t v;
  if (!d || !sq_query_int(vm, d, "PRAGMA page_size", &v)) return false;
  RETJ(v);
}

/* setPageSize / setMaximumSize / getMaximumSize are PRAGMAs, as the framework
 * writes them.  The size comes back rounded to a whole number of pages. */
static bool db_set_page_size(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  struct sq_db *d = db_of(vm, self);
  char sql[64];
  snprintf(sql, sizeof sql, "PRAGMA page_size = %lld", (long long)args[0].j);
  if (!d || !sq_exec(vm, d, sql)) return false;
  RETV();
}

static bool db_maximum_size(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  int64_t pages, page;
  if (!d || !sq_query_int(vm, d, "PRAGMA page_size", &page)) return false;
  if (nargs) {
    char sql[64];
    const int64_t want = (args[0].j + page - 1) / page;
    snprintf(sql, sizeof sql, "PRAGMA max_page_count = %lld", (long long)want);
    if (!sq_query_int(vm, d, sql, &pages)) return false;
    RETJ(pages * page);
  }
  if (!sq_query_int(vm, d, "PRAGMA max_page_count", &pages)) return false;
  RETJ(pages * page);
}

/* getAttachedDbs(): the databases this connection can name — "main" on the
 * file it was opened on.  Room's corruption handler deletes every file listed,
 * so the answer has to be the real one. */
static bool db_attached(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  struct dvm_class *lc = dvm__class_by_desc(vm, "Ljava/util/ArrayList;");
  struct dvm_class *pc = dvm__class_by_desc(vm, "Landroid/util/Pair;");
  dvm_ref list = lc ? dvm_new_object(vm, lc) : 0;
  dvm_ref pair = pc ? dvm_new_object(vm, pc) : 0;
  if (!list || !pair) RETL(list);
  union dvm_value ignored = { 0 }, path = { 0 };
  (void)(dvm_get_field)(vm, self, "path", "Ljava/lang/String;", &path);
  struct dvm_method *init = dvm_find_method(vm, lc, "<init>", "()V");
  if (init && !dvm_call(vm, init, list, NULL, 0, &ignored)) return false;
  union dvm_value kv[2] = { { .l = dvm_new_string(vm, "main") }, { .l = path.l } };
  if (!call_ref(vm, pair, "<init>", "(Ljava/lang/Object;Ljava/lang/Object;)V", kv, 2, &ignored))
    return false;
  union dvm_value item = { .l = pair };
  if (!call_ref(vm, list, "add", "(Ljava/lang/Object;)Z", &item, 1, &ignored)) return false;
  RETL(list);
}

static bool db_compile(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  struct sq_db *d = db_of(vm, self);
  if (!d) return false;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "sql must not be null.");
    return false;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, STMT_DESC);
  dvm_ref st = c ? dvm_new_object(vm, c) : 0;
  if (!st) RETL(0);
  (void)(dvm_set_field)(vm, st, "database", "Landroid/database/sqlite/SQLiteDatabase;",
  (union dvm_value) {
    .l = self
  });
  (void)(dvm_set_field)(vm, st, "sql", "Ljava/lang/String;", ARG(0));
  /* Compile once now so a bad statement fails here, as it does on a device. */
  sqlite3_stmt *probe = NULL;
  const char *sql = dvm_string_utf8(vm, ARG(0).l);
  if (!sq_wait_primary(vm, d, 0)) return false;
  int rc = sq.prepare_v2(d->db, sql, -1, &probe, NULL);
  if (rc != SQ_OK) {
    sq_throw(vm, d->db, rc, "while compiling", sql);
    return false;
  }
  if (probe) sq.finalize(probe);
  RETL(st);
}

static bool db_noop(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  (void)out;
  RETV();
}

static bool db_true(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  RETI(1);
}

/* static SQLiteDatabase.openDatabase(path, factory, flags[, errorHandler]) */
static bool db_open_database(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)self;
  const char *path;
  if (!sq_str(vm, ARG(0).l, &path)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "path must not be null");
    return false;
  }
  dvm_ref db = dvm_sqlite_open(vm, path, ARG(2).i);
  if (!db) return false;
  RETL(db);
}

/* openOrCreateDatabase(String path | File, factory) */
static bool db_open_or_create(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)self;
  dvm_ref path = ARG(0).l;
  struct dvm_object *o = path ? dvm__obj(vm, path) : NULL;
  if (o && o->kind != DVM_OBJ_STRING) {        /* a File: its path field */
    union dvm_value p = { 0 };
    (void)(dvm_get_field)(vm, path, "path", "Ljava/lang/String;", &p);
    path = p.l;
  }
  const char *text;
  if (!sq_str(vm, path, &text)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "path must not be null");
    return false;
  }
  dvm_ref db = dvm_sqlite_open(vm, text, 0x10000000);
  if (!db) return false;
  RETL(db);
}

static bool db_create(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  dvm_ref db = dvm_sqlite_open(vm, ":memory:", 0x10000000);
  if (!db) return false;
  RETL(db);
}

static bool db_delete_database(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                               int nargs, union dvm_value *out)
{
  (void)self;
  union dvm_value p = { 0 };
  if (ARG(0).l) (void)(dvm_get_field)(vm, ARG(0).l, "path", "Ljava/lang/String;", &p);
  RETI(dvm_sqlite_delete_files(p.l ? dvm_string_utf8(vm, p.l) : NULL));
}

/* --- SQLiteDatabase.OpenParams and its Builder ----------------------------
 * The parameters an API 27 caller hands to openDatabase(File, OpenParams).  The
 * open flags decide whether the file is created; the remaining settings (journal
 * and synchronous mode, lookaside, idle timeout, handlers) tune how a connection
 * pool behaves and have no counterpart in the single connection used here, so
 * the builder accepts and returns itself for them. */
#define OPEN_CREATE_IF_NECESSARY 0x10000000

static dvm_ref open_params_make(struct dvm *vm, const char *desc, int flags)
{
  struct dvm_class *c = dvm__class_by_desc(vm, desc);
  dvm_ref o = c ? dvm_new_object(vm, c) : 0;
  if (o) (void)(dvm_set_field)(vm, o, "flags", "I", (union dvm_value) {
    .i = flags
  });
  return o;
}

static int open_params_flags(struct dvm *vm, dvm_ref o)
{
  union dvm_value v = { .i = OPEN_CREATE_IF_NECESSARY };
  if (o) (void)(dvm_get_field)(vm, o, "flags", "I", &v);
  return v.i;
}

static bool opb_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)out;
  const int flags = nargs > 0 && ARG(0).l ? open_params_flags(vm, ARG(0).l)
                    : OPEN_CREATE_IF_NECESSARY;
  (void)(dvm_set_field)(vm, self, "flags", "I", (union dvm_value) {
    .i = flags
  });
  RETV();
}

static bool opb_self(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)vm;
  (void)args;
  (void)nargs;
  RETL(self);
}

static bool opb_set_flags(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)(dvm_set_field)(vm, self, "flags", "I", (union dvm_value) {
    .i = ARG(0).i
  });
  RETL(self);
}

static bool opb_add_flags(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)(dvm_set_field)(vm, self, "flags", "I",
  (union dvm_value) {
    .i = open_params_flags(vm, self) | ARG(0).i
  });
  RETL(self);
}

static bool opb_remove_flags(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)(dvm_set_field)(vm, self, "flags", "I",
  (union dvm_value) {
    .i = open_params_flags(vm, self) & ~ARG(0).i
  });
  RETL(self);
}

static bool opb_build(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(open_params_make(vm, "Landroid/database/sqlite/SQLiteDatabase$OpenParams;",
                        open_params_flags(vm, self)));
}

static bool op_get_flags(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(open_params_flags(vm, self));
}

/* static SQLiteDatabase.openDatabase(File, OpenParams) */
static bool db_open_with_params(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  union dvm_value p = { 0 };
  if (ARG(0).l) (void)(dvm_get_field)(vm, ARG(0).l, "path", "Ljava/lang/String;", &p);
  const char *path;
  if (!sq_str(vm, p.l, &path)) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "path must not be null");
    return false;
  }
  dvm_ref db = dvm_sqlite_open(vm, path, open_params_flags(vm, ARG(1).l));
  if (!db) return false;
  RETL(db);
}

#define OPB "Landroid/database/sqlite/SQLiteDatabase$OpenParams$Builder;"
const struct dvm_sqlite_method dvm_sqlite_open_params_builder_methods[] = {
  { "<init>", "()V", opb_init, 0 },
  { "<init>", "(Landroid/database/sqlite/SQLiteDatabase$OpenParams;)V", opb_init, 0 },
  { "setOpenFlags", "(I)" OPB, opb_set_flags, 0 },
  { "addOpenFlags", "(I)" OPB, opb_add_flags, 0 },
  { "removeOpenFlags", "(I)" OPB, opb_remove_flags, 0 },
  { "setCursorFactory", "(Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)" OPB, opb_self, 0 },
  { "setErrorHandler", "(Landroid/database/DatabaseErrorHandler;)" OPB, opb_self, 0 },
  { "setLookasideConfig", "(II)" OPB, opb_self, 0 },
  { "setIdleConnectionTimeout", "(J)" OPB, opb_self, 0 },
  { "setJournalMode", "(Ljava/lang/String;)" OPB, opb_self, 0 },
  { "setSynchronousMode", "(Ljava/lang/String;)" OPB, opb_self, 0 },
  { "build", "()Landroid/database/sqlite/SQLiteDatabase$OpenParams;", opb_build, 0 },
  { NULL, NULL, NULL, 0 }
};
#undef OPB

const struct dvm_sqlite_method dvm_sqlite_open_params_methods[] = {
  { "getOpenFlags", "()I", op_get_flags, 0 },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_field dvm_sqlite_open_params_fields[] = {
  { "flags", "I" }, { NULL, NULL }
};

#define SM DEX_ACC_STATIC
const struct dvm_sqlite_method dvm_sqlite_database_methods[] = {
  { "getThreadSession", "()" SESSION_DESC, db_thread_session, 0 },
  { "beginTransaction", "()V", db_begin_exclusive, 0 },
  { "beginTransactionNonExclusive", "()V", db_begin_immediate, 0 },
  { "beginTransactionWithListener", "(Landroid/database/sqlite/SQLiteTransactionListener;)V",
    db_begin_exclusive, 0
  },
  { "beginTransactionWithListenerNonExclusive",
    "(Landroid/database/sqlite/SQLiteTransactionListener;)V", db_begin_immediate, 0
  },
  { "setTransactionSuccessful", "()V", db_set_success, 0 },
  { "endTransaction", "()V", db_end, 0 },
  { "inTransaction", "()Z", db_in_transaction, 0 },
  { "isOpen", "()Z", db_is_open, 0 },
  { "isReadOnly", "()Z", db_is_read_only, 0 },
  { "isWriteAheadLoggingEnabled", "()Z", db_is_wal, 0 },
  { "enableWriteAheadLogging", "()Z", db_enable_wal, 0 },
  { "disableWriteAheadLogging", "()V", db_disable_wal, 0 },
  { "setForeignKeyConstraintsEnabled", "(Z)V", db_set_foreign_keys, 0 },
  { "getPath", "()Ljava/lang/String;", db_get_path, 0 },
  { "getAttachedDbs", "()Ljava/util/List;", db_attached, 0 },
  { "getVersion", "()I", db_get_version, 0 },
  { "setVersion", "(I)V", db_set_version, 0 },
  { "needUpgrade", "(I)Z", db_need_upgrade, 0 },
  { "getPageSize", "()J", db_page_size, 0 },
  { "setPageSize", "(J)V", db_set_page_size, 0 },
  { "getMaximumSize", "()J", db_maximum_size, 0 },
  { "setMaximumSize", "(J)J", db_maximum_size, 0 },
  { "setMaxSqlCacheSize", "(I)V", db_noop, 0 },
  { "setLocale", "(Ljava/util/Locale;)V", db_noop, 0 },
  { "setLockingEnabled", "(Z)V", db_noop, 0 },
  { "yieldIfContendedSafely", "()Z", db_true, 0 },
  { "execSQL", "(Ljava/lang/String;)V", db_exec_sql, 0 },
  { "execSQL", "(Ljava/lang/String;[Ljava/lang/Object;)V", db_exec_sql, 0 },
  { "rawQuery", "(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/Cursor;", db_raw_query, 0 },
  { "rawQueryWithFactory",
    "(Landroid/database/sqlite/SQLiteDatabase$CursorFactory;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",
    db_raw_query, 0
  },
  { "rawQueryWithFactory",
    "(Landroid/database/sqlite/SQLiteDatabase$CursorFactory;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Landroid/os/CancellationSignal;)Landroid/database/Cursor;",
    db_raw_query, 0
  },
  { "rawQuery",
    "(Ljava/lang/String;[Ljava/lang/String;Landroid/os/CancellationSignal;)Landroid/database/Cursor;",
    db_raw_query, 0
  },
  { "query",
    "(Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",
    db_query, 0
  },
  { "query",
    "(Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",
    db_query, 0
  },
  { "query",
    "(ZLjava/lang/String;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",
    db_query, 0
  },
  { "compileStatement", "(Ljava/lang/String;)Landroid/database/sqlite/SQLiteStatement;", db_compile, 0 },
  { "delete", "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;)I", db_delete, 0 },
  { "insert", "(Ljava/lang/String;Ljava/lang/String;Landroid/content/ContentValues;)J", db_insert, 0 },
  { "insertOrThrow", "(Ljava/lang/String;Ljava/lang/String;Landroid/content/ContentValues;)J",
    db_insert_or_throw, 0
  },
  { "insertWithOnConflict",
    "(Ljava/lang/String;Ljava/lang/String;Landroid/content/ContentValues;I)J",
    db_insert_with_conflict, 0
  },
  { "replace", "(Ljava/lang/String;Ljava/lang/String;Landroid/content/ContentValues;)J", db_replace, 0 },
  { "replaceOrThrow", "(Ljava/lang/String;Ljava/lang/String;Landroid/content/ContentValues;)J",
    db_replace_or_throw, 0
  },
  { "update",
    "(Ljava/lang/String;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I",
    db_update, 0
  },
  { "updateWithOnConflict",
    "(Ljava/lang/String;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;I)I",
    db_update_with_conflict, 0
  },
  { "close", "()V", db_close, 0 },
  { "openDatabase",
    "(Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;I)Landroid/database/sqlite/SQLiteDatabase;",
    db_open_database, SM
  },
  { "openDatabase",
    "(Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;ILandroid/database/DatabaseErrorHandler;)Landroid/database/sqlite/SQLiteDatabase;",
    db_open_database, SM
  },
  { "openDatabase",
    "(Ljava/io/File;Landroid/database/sqlite/SQLiteDatabase$OpenParams;)Landroid/database/sqlite/SQLiteDatabase;",
    db_open_with_params, SM
  },
  { "openOrCreateDatabase",
    "(Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/SQLiteDatabase;",
    db_open_or_create, SM
  },
  { "openOrCreateDatabase",
    "(Ljava/io/File;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/SQLiteDatabase;",
    db_open_or_create, SM
  },
  { "create",
    "(Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/SQLiteDatabase;",
    db_create, SM
  },
  { "deleteDatabase", "(Ljava/io/File;)Z", db_delete_database, SM },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_field dvm_sqlite_database_fields[] = {
  { "path", "Ljava/lang/String;" },
  { "mThreadSession", "Ljava/lang/ThreadLocal;" },
  { NULL, NULL }
};

const struct dvm_sqlite_method dvm_sqlite_session_methods[] = {
  { "beginTransaction", "(I" LISTENER_DESC "I" CANCEL_DESC ")V", session_begin, 0 },
  { "endTransaction", "(" CANCEL_DESC ")V", session_end, 0 },
  { "setTransactionSuccessful", "()V", session_success, 0 },
  { "hasTransaction", "()Z", session_has_transaction, 0 },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_field dvm_sqlite_session_fields[] = {
  { "database", DB_DESC },
  { NULL, NULL }
};

/* --- SQLiteProgram / SQLiteStatement ------------------------------------- */

static void binds_destroy(void *p) {
  binds_free(p);
}

static struct sq_binds *stmt_binds(struct dvm *vm, dvm_ref self, int index)
{
  struct sq_binds *b = host_data(vm, self);
  if (index < 1) {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "Cannot bind argument at index %d because the index is out of range.  "
               "The statement has no parameter at that index.", index);
    return NULL;
  }
  if (!b || b->n < index) {
    struct sq_binds *grown = binds_make(index);
    if (!grown) {
      dvm__throw(vm, "java/lang/OutOfMemoryError", "bind");
      return NULL;
    }
    for (int i = 0; b && i < b->n; ++i) grown->v[i] = b->v[i];
    if (b) {
      free(b->v);
      free(b);
    }
    b = grown;
    host_data_set(vm, self, b, binds_destroy);
  }
  return b;
}

static bool prog_bind_null(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)out;
  struct sq_binds *b = stmt_binds(vm, self, ARG(0).i);
  if (!b) return false;
  cell_clear(&b->v[ARG(0).i - 1]);
  return true;
}

static bool prog_bind_long(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)out;
  struct sq_binds *b = stmt_binds(vm, self, ARG(0).i);
  if (!b) return false;
  struct sq_cell *c = &b->v[ARG(0).i - 1];
  cell_clear(c);
  c->type = SQ_INTEGER;
  c->i = ARG(1).j;
  return true;
}

static bool prog_bind_double(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)out;
  struct sq_binds *b = stmt_binds(vm, self, ARG(0).i);
  if (!b) return false;
  struct sq_cell *c = &b->v[ARG(0).i - 1];
  cell_clear(c);
  c->type = SQ_FLOAT;
  c->d = ARG(1).d;
  return true;
}

static bool prog_bind_string(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)out;
  if (!ARG(1).l) {
    dvm__throw(vm, "java/lang/IllegalArgumentException",
               "the bind value at index %d is null", ARG(0).i);
    return false;
  }
  struct sq_binds *b = stmt_binds(vm, self, ARG(0).i);
  if (!b) return false;
  return cell_from_object(vm, ARG(1).l, &b->v[ARG(0).i - 1]);
}

static bool prog_bind_blob(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  return prog_bind_string(vm, self, args, nargs, out);
}

static bool prog_bind_all(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)out;
  struct dvm_object *o = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;
  if (!o || o->kind != DVM_OBJ_ARRAY) return true;
  for (uint32_t i = 0; i < o->length; ++i) {
    union dvm_value a[2] = { { .i = (int32_t)i + 1 }, { .l = ((dvm_ref *)o->data)[i] } };
    if (!prog_bind_string(vm, self, a, 2, out)) return false;
  }
  return true;
}

static bool prog_clear(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  binds_free(host_data(vm, self));
  host_data_set(vm, self, NULL, NULL);
  return true;
}

/* A statement is compiled when it runs, with the arguments bound so far. */
static bool stmt_prepare(struct dvm *vm, dvm_ref self, struct sq_db **dbp,
                         sqlite3_stmt **stp, const char **sqlp)
{
  union dvm_value db = { 0 }, sql = { 0 };
  (void)(dvm_get_field)(vm, self, "database", "Landroid/database/sqlite/SQLiteDatabase;", &db);
  (void)(dvm_get_field)(vm, self, "sql", "Ljava/lang/String;", &sql);
  struct sq_db *d = db.l ? db_of(vm, db.l) : NULL;
  if (!d) return false;
  const char *text = sql.l ? dvm_string_utf8(vm, sql.l) : "";
  if (!sq_wait_primary(vm, d, 0)) return false;
  int rc = sq.prepare_v2(d->db, text, -1, stp, NULL);
  if (rc != SQ_OK) {
    sq_throw(vm, d->db, rc, "while compiling", text);
    return false;
  }
  if (*stp && !binds_bind(vm, d, *stp, (struct sq_binds *)host_data(vm, self), text)) {
    sq.finalize(*stp);
    return false;
  }
  *dbp = d;
  *sqlp = text;
  return true;
}

static bool stmt_execute(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  struct sq_db *d;
  sqlite3_stmt *st;
  const char *sql;
  if (!stmt_prepare(vm, self, &d, &st, &sql)) return false;
  if (!st) return true;
  int rc;
  while ((rc = sq.step(st)) == SQ_ROW) {}
  sq.finalize(st);
  if (rc != SQ_DONE) {
    sq_throw(vm, d->db, rc, "while executing", sql);
    return false;
  }
  return true;
}

static bool stmt_execute_update(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d;
  sqlite3_stmt *st;
  const char *sql;
  if (!stmt_prepare(vm, self, &d, &st, &sql)) return false;
  if (!st) RETI(0);
  int rc;
  while ((rc = sq.step(st)) == SQ_ROW) {}
  sq.finalize(st);
  if (rc != SQ_DONE) {
    sq_throw(vm, d->db, rc, "while executing", sql);
    return false;
  }
  RETI(sq.changes(d->db));
}

static bool stmt_execute_insert(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d;
  sqlite3_stmt *st;
  const char *sql;
  if (!stmt_prepare(vm, self, &d, &st, &sql)) return false;
  if (!st) RETJ(-1);
  int rc;
  while ((rc = sq.step(st)) == SQ_ROW) {}
  sq.finalize(st);
  if (rc != SQ_DONE) {
    sq_throw(vm, d->db, rc, "while executing", sql);
    return false;
  }
  RETJ(sq.changes(d->db) > 0 ? sq.last_insert_rowid(d->db) : -1);
}

static bool stmt_first_row(struct dvm *vm, dvm_ref self, struct sq_db **dbp,
                           sqlite3_stmt **stp)
{
  const char *sql;
  if (!stmt_prepare(vm, self, dbp, stp, &sql)) return false;
  int rc = *stp ? sq.step(*stp) : SQ_DONE;
  if (rc == SQ_ROW) return true;
  if (*stp) sq.finalize(*stp);
  *stp = NULL;
  if (rc != SQ_DONE) {
    sq_throw(vm, (*dbp)->db, rc, "while executing", sql);
    return false;
  }
  dvm__throw(vm, "android/database/sqlite/SQLiteDoneException",
             "Query returned no rows");
  return false;
}

static bool stmt_query_long(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d;
  sqlite3_stmt *st;
  if (!stmt_first_row(vm, self, &d, &st)) return false;
  int64_t v = sq.column_int64(st, 0);
  sq.finalize(st);
  RETJ(v);
}

static bool stmt_query_string(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct sq_db *d;
  sqlite3_stmt *st;
  if (!stmt_first_row(vm, self, &d, &st)) return false;
  const unsigned char *t = sq.column_type(st, 0) == SQ_NULL ? NULL : sq.column_text(st, 0);
  dvm_ref s = t ? dvm_new_string(vm, (const char *)t) : 0;
  sq.finalize(st);
  RETL(s);
}

static bool stmt_close(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  return prog_clear(vm, self, args, nargs, out);
}

const struct dvm_sqlite_method dvm_sqlite_program_methods[] = {
  { "bindNull", "(I)V", prog_bind_null, 0 },
  { "bindLong", "(IJ)V", prog_bind_long, 0 },
  { "bindDouble", "(ID)V", prog_bind_double, 0 },
  { "bindString", "(ILjava/lang/String;)V", prog_bind_string, 0 },
  { "bindBlob", "(I[B)V", prog_bind_blob, 0 },
  { "bindAllArgsAsStrings", "([Ljava/lang/String;)V", prog_bind_all, 0 },
  { "clearBindings", "()V", prog_clear, 0 },
  { "close", "()V", stmt_close, 0 },
  { NULL, NULL, NULL, 0 }
};

/* new SQLiteCursor(driver, editTable, query): runs the query's SQL with the
 * arguments the CursorFactory bound into it, and becomes its result. */
static bool sqcur_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)out;
  dvm_ref q = ARG(2).l;
  union dvm_value db = { 0 }, sql = { 0 };
  if (!q) {
    dvm__throw(vm, "java/lang/NullPointerException", "query");
    return false;
  }
  (void)(dvm_get_field)(vm, q, "database", "Landroid/database/sqlite/SQLiteDatabase;", &db);
  (void)(dvm_get_field)(vm, q, "sql", "Ljava/lang/String;", &sql);
  struct sq_db *d = db.l ? db_of(vm, db.l) : NULL;
  const char *text;
  if (!d || !sq_str(vm, sql.l, &text)) return false;
  struct sq_cursor *c = sq_query_data(vm, d, text, host_data(vm, q));
  if (!c) return false;
  host_data_set(vm, self, c, cursor_destroy);
  (void)(dvm_set_field)(vm, self, "position", "I", (union dvm_value) {
    .i = -1
  });
  return true;
}

const struct dvm_sqlite_method dvm_sqlite_query_cursor_methods[] = {
  { "<init>", "(Landroid/database/sqlite/SQLiteCursorDriver;Ljava/lang/String;Landroid/database/sqlite/SQLiteQuery;)V",
    sqcur_init, 0 },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_method dvm_sqlite_statement_methods[] = {
  { "execute", "()V", stmt_execute, 0 },
  { "executeInsert", "()J", stmt_execute_insert, 0 },
  { "executeUpdateDelete", "()I", stmt_execute_update, 0 },
  { "simpleQueryForLong", "()J", stmt_query_long, 0 },
  { "simpleQueryForString", "()Ljava/lang/String;", stmt_query_string, 0 },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_field dvm_sqlite_program_fields[] = {
  { "database", "Landroid/database/sqlite/SQLiteDatabase;" },
  { "sql", "Ljava/lang/String;" }, { NULL, NULL }
};

/* Context.getDatabasePath(name): a bare name lives in the databases directory,
 * an absolute path is used as it is (WorkManager names its database by the
 * absolute path in no_backup), and no name is an in-memory database. */
void dvm_sqlite_database_path(const char *name, char *path, size_t cap)
{
  if (!name || !*name) {
    snprintf(path, cap, ":memory:");
  } else if (name[0] == '/') {
    snprintf(path, cap, "%s", name);
  } else {
    const char *base = getenv("ANDROID_DATABASES_DIR");
    snprintf(path, cap, "%s/%s", base && *base ? base : "/tmp/lunaria-databases", name);
  }
}

/* --- SQLiteOpenHelper ---------------------------------------------------- */

static bool helper_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)out;
  /* (Context, name, factory, version[, errorHandler]) */
  (void)(dvm_set_field)(vm, self, "name", "Ljava/lang/String;", ARG(1));
  const int version = ARG(3).i;
  if (version < 1) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Version must be >= 1, was %d", version);
    return false;
  }
  (void)(dvm_set_field)(vm, self, "version", "I", (union dvm_value) {
    .i = version
  });
  return true;
}

static bool helper_name(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value n = { 0 };
  (void)(dvm_get_field)(vm, self, "name", "Ljava/lang/String;", &n);
  RETL(n.l);
}

static bool helper_call(struct dvm *vm, dvm_ref self, const char *name,
                        const char *sig, union dvm_value *args, int nargs)
{
  struct dvm_class *c = dvm_object_class(vm, self);
  struct dvm_method *m = c ? dvm_find_method(vm, c, name, sig) : NULL;
  union dvm_value ignored = { 0 };
  return !m || dvm_call(vm, m, self, args, nargs, &ignored);
}

/* SQLiteOpenHelper.getDatabaseLocked(): open, configure, create or migrate
 * inside one transaction, then onOpen. */
static bool helper_database(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value cached = { 0 };
  (void)(dvm_get_field)(vm, self, "database", "Landroid/database/sqlite/SQLiteDatabase;", &cached);
  if (cached.l) {
    union dvm_value open = { 0 };
    if (db_is_open(vm, cached.l, NULL, 0, &open) && open.i) RETL(cached.l);
  }
  union dvm_value name = { 0 }, version = { 0 }, wal = { 0 };
  (void)(dvm_get_field)(vm, self, "name", "Ljava/lang/String;", &name);
  (void)(dvm_get_field)(vm, self, "version", "I", &version);
  (void)(dvm_get_field)(vm, self, "wal", "Z", &wal);
  const char *dbname = name.l ? dvm_string_utf8(vm, name.l) : NULL;
  char path[1024];
  dvm_sqlite_database_path(dbname, path, sizeof path);
  dvm_ref db = dvm_sqlite_open(vm, path, 0x10000000 | (wal.i ? 0x20000000 : 0));
  if (!db) return false;
  (void)(dvm_set_field)(vm, self, "database", "Landroid/database/sqlite/SQLiteDatabase;",
  (union dvm_value) {
    .l = db
  });
  union dvm_value dba = { .l = db };

  if (!helper_call(vm, self, "onConfigure", "(Landroid/database/sqlite/SQLiteDatabase;)V", &dba, 1))
    goto fail;
  union dvm_value current = { 0 };
  if (!db_get_version(vm, db, NULL, 0, &current)) goto fail;
  if (current.i != version.i) {
    if (!db_begin_exclusive(vm, db, NULL, 0, out)) goto fail;
    union dvm_value v[3] = { { .l = db }, { .i = current.i }, { .i = version.i } };
    bool ok;
    if (current.i == 0) {
      ok = helper_call(vm, self, "onCreate", "(Landroid/database/sqlite/SQLiteDatabase;)V", &dba, 1);
    } else if (current.i > version.i) {
      ok = helper_call(vm, self, "onDowngrade", "(Landroid/database/sqlite/SQLiteDatabase;II)V", v, 3);
    } else {
      ok = helper_call(vm, self, "onUpgrade", "(Landroid/database/sqlite/SQLiteDatabase;II)V", v, 3);
    }
    if (ok) {
      union dvm_value nv = { .i = version.i };
      ok = db_set_version(vm, db, &nv, 1, out) && db_set_success(vm, db, NULL, 0, out);
    }
    /* The transaction ends either way; a failure keeps its exception. */
    dvm_ref pending = vm->exception;
    vm->exception = 0;
    bool ended = db_end(vm, db, NULL, 0, out);
    if (pending) {
      vm->exception = pending;
      ok = false;
    }
    if (!ok || !ended) goto fail;
  }
  if (!helper_call(vm, self, "onOpen", "(Landroid/database/sqlite/SQLiteDatabase;)V", &dba, 1))
    goto fail;
  RETL(db);
fail:
  {
    dvm_ref pending = vm->exception;
    vm->exception = 0;
    db_close(vm, db, NULL, 0, out);
    (void)(dvm_set_field)(vm, self, "database", "Landroid/database/sqlite/SQLiteDatabase;",
    (union dvm_value) {
      .l = 0
    });
    vm->exception = pending;
  }
  return false;
}

static bool helper_set_wal(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)out;
  (void)(dvm_set_field)(vm, self, "wal", "Z", (union dvm_value) {
    .i = ARG(0).i
  });
  union dvm_value db = { 0 };
  (void)(dvm_get_field)(vm, self, "database", "Landroid/database/sqlite/SQLiteDatabase;", &db);
  union dvm_value open = { 0 };
  if (db.l && db_is_open(vm, db.l, NULL, 0, &open) && open.i)
    return ARG(0).i ? db_enable_wal(vm, db.l, NULL, 0, &open)
           : db_disable_wal(vm, db.l, NULL, 0, &open);
  return true;
}

static bool helper_close(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value db = { 0 };
  (void)(dvm_get_field)(vm, self, "database", "Landroid/database/sqlite/SQLiteDatabase;", &db);
  (void)(dvm_set_field)(vm, self, "database", "Landroid/database/sqlite/SQLiteDatabase;",
  (union dvm_value) {
    .l = 0
  });
  return db.l ? db_close(vm, db.l, NULL, 0, out) : true;
}

static bool helper_downgrade(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)self;
  (void)out;
  dvm__throw(vm, "android/database/sqlite/SQLiteException",
             "Can't downgrade database from version %d to %d", ARG(1).i, ARG(2).i);
  return false;
}

const struct dvm_sqlite_method dvm_sqlite_helper_methods[] = {
  { "<init>",
    "(Landroid/content/Context;Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;I)V",
    helper_init, 0
  },
  { "<init>",
    "(Landroid/content/Context;Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;ILandroid/database/DatabaseErrorHandler;)V",
    helper_init, 0
  },
  { "getDatabaseName", "()Ljava/lang/String;", helper_name, 0 },
  { "getWritableDatabase", "()Landroid/database/sqlite/SQLiteDatabase;", helper_database, 0 },
  { "getReadableDatabase", "()Landroid/database/sqlite/SQLiteDatabase;", helper_database, 0 },
  { "setWriteAheadLoggingEnabled", "(Z)V", helper_set_wal, 0 },
  { "close", "()V", helper_close, 0 },
  { "onConfigure", "(Landroid/database/sqlite/SQLiteDatabase;)V", db_noop, 0 },
  { "onOpen", "(Landroid/database/sqlite/SQLiteDatabase;)V", db_noop, 0 },
  { "onUpgrade", "(Landroid/database/sqlite/SQLiteDatabase;II)V", db_noop, 0 },
  { "onDowngrade", "(Landroid/database/sqlite/SQLiteDatabase;II)V", helper_downgrade, 0 },
  { NULL, NULL, NULL, 0 }
};

const struct dvm_sqlite_field dvm_sqlite_helper_fields[] = {
  { "idleConnectionTimeout", "J" },
  { "name", "Ljava/lang/String;" }, { "database", "Landroid/database/sqlite/SQLiteDatabase;" },
  { "version", "I" }, { "wal", "Z" }, { NULL, NULL }
};

/* A Cursor with no columns and no rows: what a provider that has nothing to
 * say answers a query with (never null, so callers can move and close it). */
dvm_ref dvm_sqlite_empty_cursor(struct dvm *vm)
{
  struct sq_cursor *c = calloc(1, sizeof *c);
  return c ? cursor_wrap(vm, c) : 0;
}
