#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sql_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct SqlExecJob {
    RtSqlSlot *slot;
    char *sql;
    size_t sql_len;
    SqlVal *params;
    int param_count;
    char *params_json; // only for external drivers
    bool batch;
    int64_t changes;
    bool ok;
    char err[256];
} SqlExecJob;

static void sql_exec_cleanup(void *ud) {
    SqlExecJob *j = (SqlExecJob *)ud;
    if (!j) return;
    if (j->slot) {
        sql_release(j->slot);
        j->slot = NULL;
    }
    free(j->sql);
    free(j->params_json);
    if (j->params) {
        for (int i = 0; i < j->param_count; i++) sql_val_free(&j->params[i]);
        free(j->params);
    }
    free(j);
}

static void sql_exec_worker(void *ud) {
    SqlExecJob *j = (SqlExecJob *)ud;
    RtSqlSlot *s = j->slot;
    pthread_mutex_lock(&s->op_mu);

    if (s->ext_drv) {
        if (!s->ext_drv->exec_fn) {
            snprintf(j->err, sizeof(j->err), "external sql driver does not support exec");
        } else if (s->ext_drv->exec_fn(s->ext_handle, j->sql,
                                       j->params_json ? j->params_json : "[]",
                                       &j->changes, j->err, sizeof(j->err)) == 0) {
            j->ok = true;
        } else if (!j->err[0]) {
            snprintf(j->err, sizeof(j->err), "external sql exec failed");
        }
        pthread_mutex_unlock(&s->op_mu);
        return;
    }

    if (j->batch) {
        char *errmsg = NULL;
        int rc = sqlite3_exec(s->db, j->sql, NULL, NULL, &errmsg);
        if (rc != SQLITE_OK) {
            snprintf(j->err, sizeof(j->err), "sqlite exec_batch failed: %s",
                     errmsg ? errmsg : sqlite3_errmsg(s->db));
            if (errmsg) sqlite3_free(errmsg);
        } else {
            j->changes = (int64_t)sqlite3_changes(s->db);
            j->ok = true;
        }
        pthread_mutex_unlock(&s->op_mu);
        return;
    }

    sqlite3_stmt *stmt = NULL;
    bool ready = sql_prepare(s->db, j->sql, j->sql_len, j->params, j->param_count, &stmt,
                             j->err, sizeof(j->err));
    if (!stmt) {
        j->changes = 0;
        j->ok = ready;
        pthread_mutex_unlock(&s->op_mu);
        return;
    }

    int rc;
    do {
        rc = sqlite3_step(stmt);
    } while (rc == SQLITE_ROW);

    if (rc != SQLITE_DONE) {
        snprintf(j->err, sizeof(j->err), "sqlite step failed: %s", sqlite3_errmsg(s->db));
    } else {
        j->changes = (int64_t)sqlite3_changes(s->db);
        j->ok = true;
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&s->op_mu);
}

typedef struct SqlRowidJob {
    RtSqlSlot *slot;
    int64_t rowid;
    bool ok;
    char err[256];
} SqlRowidJob;

static void sql_rowid_cleanup(void *ud) {
    SqlRowidJob *j = (SqlRowidJob *)ud;
    if (!j) return;
    if (j->slot) {
        sql_release(j->slot);
        j->slot = NULL;
    }
    free(j);
}

static void sql_rowid_worker(void *ud) {
    SqlRowidJob *j = (SqlRowidJob *)ud;
    RtSqlSlot *s = j->slot;
    pthread_mutex_lock(&s->op_mu);
    if (!s->db) {
        snprintf(j->err, sizeof(j->err), "last_insert_rowid unsupported on external sql driver");
    } else {
        j->rowid = (int64_t)sqlite3_last_insert_rowid(s->db);
        j->ok = true;
    }
    pthread_mutex_unlock(&s->op_mu);
}

static V sql_exec_common(int64_t handle, const char *sql_str, size_t sql_len, V params_list,
                           bool has_params, bool batch) {
    if (sql_len > RT_SQL_MAX_SQL_BYTES) {
        return rt_err(vs("sql statement exceeds 1 MiB limit"));
    }
    RtSqlSlot *slot = sql_acquire(handle);
    if (!slot) return rt_err(vs("invalid or closed sql handle"));

    SqlExecJob *job = (SqlExecJob *)calloc(1, sizeof(SqlExecJob));
    if (!job) {
        sql_release(slot);
        return rt_err(vs("out of memory"));
    }
    job->slot = slot;
    rt_hold(sql_exec_cleanup, job);
    job->batch = batch;
    job->sql = (char *)malloc(sql_len + 1);
    if (!job->sql) {
        rt_release();
        return rt_err(vs("out of memory"));
    }
    if (sql_len > 0) memcpy(job->sql, sql_str, sql_len);
    job->sql[sql_len] = '\0';
    job->sql_len = sql_len;

    if (has_params) {
        if (!sql_extract_params(params_list, &job->params, &job->param_count,
                                job->err, sizeof(job->err)) ||
            (slot->ext_drv &&
             !sql_params_json(params_list, &job->params_json, job->err, sizeof(job->err)))) {
            V e = rt_err(vs(job->err));
            rt_release();
            return e;
        }
    }

    if (!rt_dirty_submit_owned(sql_exec_worker, sql_exec_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }

    V res = job->ok
        ? (batch ? rt_ok(VUNIT) : rt_ok(vi(job->changes)))
        : rt_err(job->err[0] ? rt_text(job->err, strlen(job->err)) : vs("sql exec failed"));
    rt_release();
    return res;
}

V instar_sql_exec(int n, V *args) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_STRING || args[2].kind != V_LIST) {
        return rt_err(vs("sql::exec expects (handle, sql, params)"));
    }
    if (!rt_c_string(args[1])) return rt_err(vs(SQL_ERR_NUL));
    return sql_exec_common(args[0].i, str(args[1]), (size_t)size(args[1]), args[2], true, false);
}

V instar_sql_exec_params(int n, V *args) {
    return instar_sql_exec(n, args);
}

V instar_sql_exec_batch(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_STRING) {
        return rt_err(vs("sql::exec_batch expects (handle, sql)"));
    }
    if (!rt_c_string(args[1])) return rt_err(vs(SQL_ERR_NUL));
    return sql_exec_common(args[0].i, str(args[1]), (size_t)size(args[1]), VUNIT, false, true);
}

V instar_sql_begin(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("sql::begin expects handle"));
    static const char q[] = "BEGIN IMMEDIATE";
    return sql_exec_common(args[0].i, q, sizeof(q) - 1, VUNIT, false, true);
}

V instar_sql_commit(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("sql::commit expects handle"));
    static const char q[] = "COMMIT";
    return sql_exec_common(args[0].i, q, sizeof(q) - 1, VUNIT, false, true);
}

V instar_sql_rollback(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("sql::rollback expects handle"));
    static const char q[] = "ROLLBACK";
    return sql_exec_common(args[0].i, q, sizeof(q) - 1, VUNIT, false, true);
}

V instar_sql_last_insert_rowid(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("sql::last_insert_rowid expects handle"));
    RtSqlSlot *slot = sql_acquire(args[0].i);
    if (!slot) return rt_err(vs("invalid or closed sql handle"));

    SqlRowidJob *job = (SqlRowidJob *)calloc(1, sizeof(SqlRowidJob));
    if (!job) { sql_release(slot); return rt_err(vs("out of memory")); }
    job->slot = slot;
    if (!rt_dirty_submit_owned(sql_rowid_worker, sql_rowid_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(vi(job->rowid)) : rt_err(vs(job->err));
    rt_release();
    return res;
}
