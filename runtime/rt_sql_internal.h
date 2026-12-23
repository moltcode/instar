#ifndef INSTAR_RT_SQL_INTERNAL_H
#define INSTAR_RT_SQL_INTERNAL_H

#include "rt_internal.h"
#include <sqlite3.h>

enum {
    RT_SQL_MAX_DBS          = 64,
    RT_SQL_MAX_SQL_BYTES    = 1 << 20,
    RT_SQL_MAX_PARAMS       = 256,
    RT_SQL_MAX_COLS         = 64,
    RT_SQL_MAX_ROWS         = 10000,
    RT_SQL_MAX_CELL_BYTES   = 1 << 20,
    RT_SQL_MAX_RESULT_BYTES = 16 << 20,
};

// Optional external C-ABI driver hook (for pluggable non-SQLite stores).
typedef struct InstarSqlDriver {
    const char *scheme; // e.g. "custom://"
    int (*open_fn)(const char *uri, bool readonly, void **handle_out, char *err, size_t err_cap);
    void (*close_fn)(void *handle);
    int (*exec_fn)(void *handle, const char *sql, const char *params_json, int64_t *changes_out,
                   char *err, size_t err_cap);
    int (*query_fn)(void *handle, const char *sql, const char *params_json, char **rows_json_out,
                    char *err, size_t err_cap);
} InstarSqlDriver;

enum { RT_SQL_MAX_DRIVERS = 8 };

typedef struct RtSqlSlot {
    bool in_use;
    bool closing;
    uint32_t gen;
    int active_ops;
    sqlite3 *db;
    const InstarSqlDriver *ext_drv;
    void *ext_handle;
    pthread_mutex_t op_mu;
    bool mu_inited;
} RtSqlSlot;

typedef enum {
    SQL_VAL_NULL = 0,
    SQL_VAL_BOOL = 1,
    SQL_VAL_INT  = 2,
    SQL_VAL_FLOAT = 3,
    SQL_VAL_TEXT = 4,
    SQL_VAL_BLOB = 5,
} SqlValKind;

typedef struct SqlVal {
    SqlValKind kind;
    int64_t i;
    double f;
    char *s;
    size_t len;
} SqlVal;

RtSqlSlot *sql_acquire(int64_t handle);
void sql_release(RtSqlSlot *s);

void sql_val_free(SqlVal *v);
// SQLite stops at a NUL, which could drop the WHERE from a statement.
#define SQL_ERR_NUL "sql statement contains a NUL byte"
bool sql_extract_params(V list, SqlVal **out_params, int *out_count, char *err, size_t err_cap);
bool sql_params_json(V list, char **out, char *err, size_t err_cap);
bool sql_prepare(sqlite3 *db, const char *sql, size_t len, const SqlVal *params, int count,
                 sqlite3_stmt **stmt, char *err, size_t err_cap);
char *sql_b64_encode(const uint8_t *in, size_t len, size_t *out_len);
V sql_val_to_json(const SqlVal *v);

#endif
