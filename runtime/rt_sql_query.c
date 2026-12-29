#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sql_internal.h"
#include "../utf8.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct SqlRow {
    SqlVal *cells;
} SqlRow;

typedef struct SqlQueryJob {
    RtSqlSlot *slot;
    char *sql;
    size_t sql_len;
    SqlVal *params;
    int param_count;
    char *params_json; // only for external drivers
    bool raw_blob;

    // SQLite tabular output
    int col_count;
    char **col_names;
    SqlRow *rows;
    int row_count;
    int row_cap;
    size_t total_bytes;

    // External driver JSON output
    char *ext_rows_json;

    bool ok;
    char err[256];
} SqlQueryJob;

static void sql_query_cleanup(void *ud) {
    SqlQueryJob *j = (SqlQueryJob *)ud;
    if (!j) return;
    if (j->slot) {
        sql_release(j->slot);
        j->slot = NULL;
    }
    free(j->sql);
    free(j->params_json);
    free(j->ext_rows_json);
    if (j->params) {
        for (int i = 0; i < j->param_count; i++) sql_val_free(&j->params[i]);
        free(j->params);
    }
    if (j->col_names) {
        for (int c = 0; c < j->col_count; c++) free(j->col_names[c]);
        free(j->col_names);
    }
    if (j->rows) {
        for (int r = 0; r < j->row_count; r++) {
            if (j->rows[r].cells) {
                for (int c = 0; c < j->col_count; c++) sql_val_free(&j->rows[r].cells[c]);
                free(j->rows[r].cells);
            }
        }
        free(j->rows);
    }
    free(j);
}

static void sql_query_worker(void *ud) {
    SqlQueryJob *j = (SqlQueryJob *)ud;
    RtSqlSlot *s = j->slot;
    pthread_mutex_lock(&s->op_mu);

    if (s->ext_drv) {
        if (!s->ext_drv->query_fn) {
            snprintf(j->err, sizeof(j->err), "external sql driver does not support query");
        } else if (s->ext_drv->query_fn(s->ext_handle, j->sql,
                                        j->params_json ? j->params_json : "[]",
                                        &j->ext_rows_json, j->err, sizeof(j->err)) == 0) {
            j->ok = true;
        } else if (!j->err[0]) {
            snprintf(j->err, sizeof(j->err), "external sql query failed");
        }
        pthread_mutex_unlock(&s->op_mu);
        return;
    }

    sqlite3_stmt *stmt = NULL;
    bool ready = sql_prepare(s->db, j->sql, j->sql_len, j->params, j->param_count, &stmt,
                             j->err, sizeof(j->err));
    if (!stmt) {
        j->ok = ready && !j->raw_blob;
        if (ready && j->raw_blob)
            snprintf(j->err, sizeof(j->err), "sql::query_blob requires one BLOB column");
        pthread_mutex_unlock(&s->op_mu);
        return;
    }

    int rc = SQLITE_OK;
    int ncols = sqlite3_column_count(stmt);
    if (j->raw_blob && ncols != 1) {
        snprintf(j->err, sizeof(j->err), "sql::query_blob requires one BLOB column");
        sqlite3_finalize(stmt);
        pthread_mutex_unlock(&s->op_mu);
        return;
    }
    if (ncols > RT_SQL_MAX_COLS) {
        snprintf(j->err, sizeof(j->err), "sql column count exceeds limit (%d)", RT_SQL_MAX_COLS);
        sqlite3_finalize(stmt);
        pthread_mutex_unlock(&s->op_mu);
        return;
    }
    j->col_count = ncols;
    if (ncols > 0) {
        j->col_names = (char **)calloc((size_t)ncols, sizeof(char *));
        if (!j->col_names) {
            snprintf(j->err, sizeof(j->err), "out of memory");
            sqlite3_finalize(stmt);
            pthread_mutex_unlock(&s->op_mu);
            return;
        }
        for (int c = 0; c < ncols; c++) {
            const char *cname = sqlite3_column_name(stmt, c);
            if (!cname) cname = "";
            j->col_names[c] = strdup(cname);
            if (!j->col_names[c]) {
                snprintf(j->err, sizeof(j->err), "out of memory");
                sqlite3_finalize(stmt);
                pthread_mutex_unlock(&s->op_mu);
                return;
            }
        }
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (j->row_count >= RT_SQL_MAX_ROWS) {
            snprintf(j->err, sizeof(j->err), "sql query row limit exceeded (%d)", RT_SQL_MAX_ROWS);
            sqlite3_finalize(stmt);
            pthread_mutex_unlock(&s->op_mu);
            return;
        }
        if (j->row_count == j->row_cap) {
            int ncap = j->row_cap ? j->row_cap * 2 : 16;
            if (ncap > RT_SQL_MAX_ROWS) ncap = RT_SQL_MAX_ROWS;
            SqlRow *nr = (SqlRow *)realloc(j->rows, (size_t)ncap * sizeof(SqlRow));
            if (!nr) {
                snprintf(j->err, sizeof(j->err), "out of memory");
                sqlite3_finalize(stmt);
                pthread_mutex_unlock(&s->op_mu);
                return;
            }
            j->rows = nr;
            j->row_cap = ncap;
        }

        SqlVal *cells = ncols > 0 ? (SqlVal *)calloc((size_t)ncols, sizeof(SqlVal)) : NULL;
        if (ncols > 0 && !cells) {
            snprintf(j->err, sizeof(j->err), "out of memory");
            sqlite3_finalize(stmt);
            pthread_mutex_unlock(&s->op_mu);
            return;
        }
        j->rows[j->row_count].cells = cells;
        j->row_count++;

        for (int c = 0; c < ncols; c++) {
            int ctype = sqlite3_column_type(stmt, c);
            if (j->raw_blob && ctype != SQLITE_NULL && ctype != SQLITE_BLOB) {
                snprintf(j->err, sizeof(j->err), "sql::query_blob column is not a BLOB");
                sqlite3_finalize(stmt);
                pthread_mutex_unlock(&s->op_mu);
                return;
            }
            switch (ctype) {
            case SQLITE_NULL:
                cells[c].kind = SQL_VAL_NULL;
                break;
            case SQLITE_INTEGER:
                cells[c].kind = SQL_VAL_INT;
                cells[c].i = (int64_t)sqlite3_column_int64(stmt, c);
                j->total_bytes += 16;
                break;
            case SQLITE_FLOAT:
                cells[c].kind = SQL_VAL_FLOAT;
                cells[c].f = sqlite3_column_double(stmt, c);
                if (!isfinite(cells[c].f)) {
                    snprintf(j->err, sizeof(j->err), "sql column %d is not a finite number", c + 1);
                    sqlite3_finalize(stmt);
                    pthread_mutex_unlock(&s->op_mu);
                    return;
                }
                j->total_bytes += 16;
                break;
            case SQLITE_TEXT: {
                int blen = sqlite3_column_bytes(stmt, c);
                if (blen < 0 || blen > RT_SQL_MAX_CELL_BYTES) {
                    snprintf(j->err, sizeof(j->err), "sql cell exceeds 1 MiB limit");
                    sqlite3_finalize(stmt);
                    pthread_mutex_unlock(&s->op_mu);
                    return;
                }
                const unsigned char *txt = sqlite3_column_text(stmt, c);
                if (blen > 0 && txt && !instar_valid_utf8(txt, (size_t)blen)) {
                    snprintf(j->err, sizeof(j->err),
                             "sql column %d is not valid UTF-8, select it as a BLOB", c + 1);
                    sqlite3_finalize(stmt);
                    pthread_mutex_unlock(&s->op_mu);
                    return;
                }
                cells[c].kind = SQL_VAL_TEXT;
                cells[c].s = (char *)malloc((size_t)blen + 1);
                if (!cells[c].s) {
                    snprintf(j->err, sizeof(j->err), "out of memory");
                    sqlite3_finalize(stmt);
                    pthread_mutex_unlock(&s->op_mu);
                    return;
                }
                if (blen > 0 && txt) memcpy(cells[c].s, txt, (size_t)blen);
                cells[c].s[blen] = '\0';
                cells[c].len = (size_t)blen;
                j->total_bytes += (size_t)blen + 32;
                break;
            }
            case SQLITE_BLOB: {
                int blen = sqlite3_column_bytes(stmt, c);
                if (blen < 0 || blen > RT_SQL_MAX_CELL_BYTES) {
                    snprintf(j->err, sizeof(j->err), "sql blob cell exceeds 1 MiB limit");
                    sqlite3_finalize(stmt);
                    pthread_mutex_unlock(&s->op_mu);
                    return;
                }
                const void *blob = sqlite3_column_blob(stmt, c);
                if (j->raw_blob) {
                    cells[c].kind = SQL_VAL_BLOB;
                    cells[c].len = (size_t)blen;
                    cells[c].s = malloc(blen > 0 ? (size_t)blen : 1);
                    if (!cells[c].s || (blen > 0 && !blob)) {
                        snprintf(j->err, sizeof(j->err), "out of memory");
                        sqlite3_finalize(stmt);
                        pthread_mutex_unlock(&s->op_mu);
                        return;
                    }
                    if (blen > 0) memcpy(cells[c].s, blob, (size_t)blen);
                    j->total_bytes += (size_t)blen + 32;
                    break;
                }
                size_t b64len = 0;
                char *b64 = sql_b64_encode((const uint8_t *)(blob ? blob : ""),
                                           (size_t)blen, &b64len);
                if (!b64) {
                    snprintf(j->err, sizeof(j->err), "out of memory");
                    sqlite3_finalize(stmt);
                    pthread_mutex_unlock(&s->op_mu);
                    return;
                }
                cells[c].kind = SQL_VAL_TEXT;
                cells[c].s = b64;
                cells[c].len = b64len;
                j->total_bytes += b64len + 32;
                break;
            }
            }
            if (j->total_bytes > RT_SQL_MAX_RESULT_BYTES) {
                snprintf(j->err, sizeof(j->err), "sql query result exceeds 16 MiB limit");
                sqlite3_finalize(stmt);
                pthread_mutex_unlock(&s->op_mu);
                return;
            }
        }
    }

    if (rc != SQLITE_DONE) {
        snprintf(j->err, sizeof(j->err), "sqlite step failed: %s", sqlite3_errmsg(s->db));
    } else {
        j->ok = true;
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&s->op_mu);
}

static V sql_query(int n, V *args, bool raw_blob) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_STRING || args[2].kind != V_LIST) {
        return rt_err(vs("sql::query expects (handle, sql, params)"));
    }
    if (!rt_c_string(args[1])) return rt_err(vs(SQL_ERR_NUL));
    size_t sql_len = (size_t)size(args[1]);
    if (sql_len > RT_SQL_MAX_SQL_BYTES) {
        return rt_err(vs("sql statement exceeds 1 MiB limit"));
    }
    RtSqlSlot *slot = sql_acquire(args[0].i);
    if (!slot) return rt_err(vs("invalid or closed sql handle"));
    if (raw_blob && slot->ext_drv) {
        sql_release(slot);
        return rt_err(vs("external sql drivers do not support raw BLOB results"));
    }

    SqlQueryJob *job = (SqlQueryJob *)calloc(1, sizeof(SqlQueryJob));
    if (!job) { sql_release(slot); return rt_err(vs("out of memory")); }
    job->slot = slot;
    job->raw_blob = raw_blob;
    rt_hold(sql_query_cleanup, job);
    job->sql = (char *)malloc(sql_len + 1);
    if (!job->sql) { rt_release(); return rt_err(vs("out of memory")); }
    if (sql_len > 0) memcpy(job->sql, str(args[1]), sql_len);
    job->sql[sql_len] = '\0';
    job->sql_len = sql_len;

    if (!sql_extract_params(args[2], &job->params, &job->param_count,
                            job->err, sizeof(job->err)) ||
        (slot->ext_drv && !sql_params_json(args[2], &job->params_json, job->err, sizeof(job->err)))) {
        V e = rt_err(vs(job->err));
        rt_release();
        return e;
    }

    if (!rt_dirty_submit_owned(sql_query_worker, sql_query_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }

    if (!job->ok) {
        V e = rt_err(job->err[0] ? rt_text(job->err, strlen(job->err)) : vs("sql query failed"));
        rt_release();
        return e;
    }

    // External driver returns JSON array string.
    if (job->ext_rows_json) {
        V raw = vs(job->ext_rows_json);
        rt_release();
        V dec = lm_json_decode(raw);
        if (is_tag(dec, "Ok") && size(dec) == 1) {
            V jv = at(dec, 0);
            if (is_tag(jv, "Array") && size(jv) == 1) {
                return rt_ok(at(jv, 0));
            }
        }
        return rt_err(vs("external sql driver returned invalid rows json"));
    }

    // Materialize List<Json> (each row is Json::Object(Map<String, Json>)).
    int nrows = job->row_count;
    int ncols = job->col_count;
    V slots[3] = {VUNIT, VUNIT, VUNIT}; // rows, column names, one row
    LmFrame frame = {lm_top, slots, 3};
    lm_top = &frame;
    slots[0] = lm_list_sized(nrows);
    if (raw_blob) {
        for (int r = 0; r < nrows; r++) {
            const SqlVal *cell = &job->rows[r].cells[0];
            V value = cell->kind == SQL_VAL_NULL
                ? rt_none() : rt_some(v_bytes((const uint8_t *)cell->s, cell->len));
            lm_list_put(slots[0], r, value);
        }
        rt_release();
        return lm_return(&frame, rt_ok(slots[0]));
    }
    slots[1] = lm_list_sized(ncols);
    // Column names are made once and shared by every row.
    for (int c = 0; c < ncols; c++)
        lm_list_put(slots[1], c, rt_text(job->col_names[c], strlen(job->col_names[c])));
    for (int r = 0; r < nrows; r++) {
        slots[2] = B_Map_new();
        for (int c = 0; c < ncols; c++) {
            V cell = sql_val_to_json(&job->rows[r].cells[c]);
            slots[2] = B_insert(slots[2], at(slots[1], c), cell);
        }
        lm_list_put(slots[0], r, tag("Object", 1, &slots[2]));
    }
    rt_release();
    return lm_return(&frame, rt_ok(slots[0]));
}

V instar_sql_query(int n, V *args) {
    return sql_query(n, args, false);
}

V instar_sql_query_params(int n, V *args) {
    return sql_query(n, args, false);
}

V instar_sql_query_blob(int n, V *args) {
    return sql_query(n, args, true);
}
