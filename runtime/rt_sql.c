#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sql_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Bounded In-Process SQL Runtime (libsqlite3 + C-ABI Driver Hook)
//
// RAM accounting (Golden Rule 2):
//   - Static DB handle table: RT_SQL_MAX_DBS (64) * ~128 B = ~8 KiB fixed.
//   - Per-statement limits:
//       RT_SQL_MAX_SQL_BYTES    = 1 MiB
//       RT_SQL_MAX_PARAMS       = 256
//       RT_SQL_MAX_COLS         = 64
//       RT_SQL_MAX_ROWS         = 10,000
//       RT_SQL_MAX_CELL_BYTES   = 1 MiB
//       RT_SQL_MAX_RESULT_BYTES = 16 MiB
//   - Zero retained query buffers at idle (all job buffers freed immediately).
//   - All SQLite calls execute on the dirty worker pool with deep-copied inputs
//     so actors never stall the scheduler and dirty workers never touch GC heap.
// ---------------------------------------------------------------------------

static InstarSqlDriver g_sql_drivers[RT_SQL_MAX_DRIVERS];
static int g_sql_driver_count = 0;

bool instar_sql_register_driver(const InstarSqlDriver *drv);

static pthread_mutex_t g_sql_mu = PTHREAD_MUTEX_INITIALIZER;
static RtSqlSlot g_sql_slots[RT_SQL_MAX_DBS];

bool instar_sql_register_driver(const InstarSqlDriver *drv) {
    if (!drv || !drv->scheme || !drv->scheme[0]) return false;
    pthread_mutex_lock(&g_sql_mu);
    for (int i = 0; i < g_sql_driver_count; i++) {
        if (strcmp(g_sql_drivers[i].scheme, drv->scheme) == 0) {
            g_sql_drivers[i] = *drv;
            pthread_mutex_unlock(&g_sql_mu);
            return true;
        }
    }
    if (g_sql_driver_count >= RT_SQL_MAX_DRIVERS) {
        pthread_mutex_unlock(&g_sql_mu);
        return false;
    }
    g_sql_drivers[g_sql_driver_count++] = *drv;
    pthread_mutex_unlock(&g_sql_mu);
    return true;
}

static const InstarSqlDriver *sql_find_driver(const char *path) {
    pthread_mutex_lock(&g_sql_mu);
    for (int i = 0; i < g_sql_driver_count; i++) {
        size_t slen = strlen(g_sql_drivers[i].scheme);
        if (strncmp(path, g_sql_drivers[i].scheme, slen) == 0) {
            const InstarSqlDriver *d = &g_sql_drivers[i];
            pthread_mutex_unlock(&g_sql_mu);
            return d;
        }
    }
    pthread_mutex_unlock(&g_sql_mu);
    return NULL;
}

static int64_t sql_pack_handle(uint32_t idx, uint32_t gen) {
    return (int64_t)(((uint64_t)gen << 16) | (uint64_t)(idx & 0xFFFFU));
}

RtSqlSlot *sql_acquire(int64_t handle) {
    if (handle <= 0) return NULL;
    uint32_t idx = (uint32_t)((uint64_t)handle & 0xFFFFU);
    uint32_t gen = (uint32_t)((uint64_t)handle >> 16);
    if (idx >= RT_SQL_MAX_DBS || gen == 0) return NULL;

    pthread_mutex_lock(&g_sql_mu);
    RtSqlSlot *s = &g_sql_slots[idx];
    if (!s->in_use || s->closing || s->gen != gen) {
        pthread_mutex_unlock(&g_sql_mu);
        return NULL;
    }
    s->active_ops++;
    pthread_mutex_unlock(&g_sql_mu);
    return s;
}

static void sql_close_backing(RtSqlSlot *s) {
    if (s->db) {
        sqlite3_close_v2(s->db);
        s->db = NULL;
    }
    if (s->ext_drv && s->ext_handle) {
        if (s->ext_drv->close_fn) s->ext_drv->close_fn(s->ext_handle);
        s->ext_handle = NULL;
        s->ext_drv = NULL;
    }
}

void sql_release(RtSqlSlot *s) {
    if (!s) return;
    bool should_close = false;
    sqlite3 *db_to_close = NULL;
    const InstarSqlDriver *drv_to_close = NULL;
    void *ext_to_close = NULL;

    pthread_mutex_lock(&g_sql_mu);
    if (s->active_ops > 0) s->active_ops--;
    if (s->closing && s->active_ops == 0) {
        db_to_close = s->db;
        drv_to_close = s->ext_drv;
        ext_to_close = s->ext_handle;
        s->db = NULL;
        s->ext_drv = NULL;
        s->ext_handle = NULL;
        s->in_use = false;
        s->closing = false;
        should_close = true;
    }
    pthread_mutex_unlock(&g_sql_mu);

    if (should_close) {
        if (db_to_close) sqlite3_close_v2(db_to_close);
        if (drv_to_close && ext_to_close && drv_to_close->close_fn) {
            drv_to_close->close_fn(ext_to_close);
        }
    }
}

void rt_sql_cleanup_all(void) {
    pthread_mutex_lock(&g_sql_mu);
    for (int i = 0; i < RT_SQL_MAX_DBS; i++) {
        RtSqlSlot *s = &g_sql_slots[i];
        if (s->in_use) {
            sql_close_backing(s);
            s->in_use = false;
            s->closing = false;
            s->active_ops = 0;
            s->gen++;
            if (s->gen == 0) s->gen = 1;
        }
    }
    pthread_mutex_unlock(&g_sql_mu);
}

typedef struct SqlOpenJob {
    char *path;
    bool readonly;
    int64_t handle;
    bool ok;
    char err[256];
} SqlOpenJob;

static bool sql_close_handle(int64_t handle) {
    if (handle <= 0) return false;
    uint32_t idx = (uint32_t)((uint64_t)handle & 0xFFFFU);
    uint32_t gen = (uint32_t)((uint64_t)handle >> 16);
    if (idx >= RT_SQL_MAX_DBS || gen == 0) return false;

    sqlite3 *db_to_close = NULL;
    const InstarSqlDriver *drv_to_close = NULL;
    void *ext_to_close = NULL;

    pthread_mutex_lock(&g_sql_mu);
    RtSqlSlot *s = &g_sql_slots[idx];
    if (!s->in_use || s->closing || s->gen != gen) {
        pthread_mutex_unlock(&g_sql_mu);
        return false;
    }
    // Bump generation immediately so no concurrent caller can acquire this handle again.
    s->gen++;
    if (s->gen == 0) s->gen = 1;
    s->closing = true;
    if (s->active_ops == 0) {
        db_to_close = s->db;
        drv_to_close = s->ext_drv;
        ext_to_close = s->ext_handle;
        s->db = NULL;
        s->ext_drv = NULL;
        s->ext_handle = NULL;
        s->in_use = false;
        s->closing = false;
    }
    pthread_mutex_unlock(&g_sql_mu);

    if (db_to_close) sqlite3_close_v2(db_to_close);
    if (drv_to_close && ext_to_close && drv_to_close->close_fn) {
        drv_to_close->close_fn(ext_to_close);
    }
    return true;
}

static void sql_open_cleanup(void *ud) {
    SqlOpenJob *j = (SqlOpenJob *)ud;
    if (!j) return;
    free(j->path);
    sql_close_handle(j->handle);
    free(j);
}

static void sql_open_worker(void *ud) {
    SqlOpenJob *j = (SqlOpenJob *)ud;
    const InstarSqlDriver *drv = sql_find_driver(j->path);

    sqlite3 *db = NULL;
    void *ext_handle = NULL;

    if (drv) {
        if (!drv->open_fn || drv->open_fn(j->path, j->readonly, &ext_handle, j->err, sizeof(j->err)) != 0) {
            if (!j->err[0]) snprintf(j->err, sizeof(j->err), "external sql driver open failed");
            return;
        }
    } else {
        int flags = j->readonly
            ? (SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX)
            : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX);
        int rc = sqlite3_open_v2(j->path, &db, flags, NULL);
        if (rc != SQLITE_OK) {
            snprintf(j->err, sizeof(j->err), "sqlite open failed: %s",
                     db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
            if (db) sqlite3_close_v2(db);
            return;
        }
        sqlite3_busy_timeout(db, 5000);
        if (!j->readonly) {
            bool is_mem = (strcmp(j->path, ":memory:") == 0 ||
                           strncmp(j->path, "file::memory:", 13) == 0);
            if (!is_mem) {
                (void)sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;",
                                   NULL, NULL, NULL);
            }
            (void)sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL);
        }
    }

    pthread_mutex_lock(&g_sql_mu);
    int found = -1;
    for (int i = 0; i < RT_SQL_MAX_DBS; i++) {
        if (!g_sql_slots[i].in_use) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        pthread_mutex_unlock(&g_sql_mu);
        if (db) sqlite3_close_v2(db);
        if (drv && ext_handle && drv->close_fn) drv->close_fn(ext_handle);
        snprintf(j->err, sizeof(j->err), "sql handle limit exceeded (%d)", RT_SQL_MAX_DBS);
        return;
    }

    RtSqlSlot *s = &g_sql_slots[found];
    if (!s->mu_inited) {
        pthread_mutex_init(&s->op_mu, NULL);
        s->mu_inited = true;
    }
    s->gen++;
    if (s->gen == 0) s->gen = 1;
    s->in_use = true;
    s->closing = false;
    s->active_ops = 0;
    s->db = db;
    s->ext_drv = drv;
    s->ext_handle = ext_handle;
    j->handle = sql_pack_handle((uint32_t)found, s->gen);
    j->ok = true;
    pthread_mutex_unlock(&g_sql_mu);
}

static V sql_open_impl(int n, V *args, bool readonly) {
    rt_sql_cleanup_hook = rt_sql_cleanup_all;
    if (n < 1 || args[0].kind != V_STRING) {
        return rt_err(vs("sql::open expects a String path"));
    }
    size_t plen = (size_t)size(args[0]);
    if (plen == 0 || plen > 4096) {
        return rt_err(vs("sql::open invalid path length"));
    }
    const char *ps = str(args[0]);
    if (memchr(ps, '\0', plen) != NULL) {
        return rt_err(vs("sql::open path contains NUL byte"));
    }

    SqlOpenJob *job = (SqlOpenJob *)calloc(1, sizeof(SqlOpenJob));
    if (!job) return rt_err(vs("out of memory"));
    job->path = (char *)malloc(plen + 1);
    if (!job->path) { free(job); return rt_err(vs("out of memory")); }
    memcpy(job->path, ps, plen);
    job->path[plen] = '\0';
    job->readonly = readonly;

    if (!rt_dirty_submit_owned(sql_open_worker, sql_open_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(vi(job->handle)) : rt_err(vs(job->err[0] ? job->err : "sql open failed"));
    job->handle = 0; // the program has it now
    rt_release();
    return res;
}

V instar_sql_open(int n, V *args) {
    return sql_open_impl(n, args, false);
}

V instar_sql_open_readonly(int n, V *args) {
    return sql_open_impl(n, args, true);
}

V instar_sql_close(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) {
        return rt_err(vs("sql::close expects handle"));
    }
    return sql_close_handle(args[0].i) ? rt_ok(VUNIT) : rt_err(vs("invalid or closed sql handle"));
}
