#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sql_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Deep-Copied Parameter & Cell Types (Thread-Safe across Dirty Pool)
// ---------------------------------------------------------------------------

void sql_val_free(SqlVal *v) {
    if (!v) return;
    free(v->s);
    v->s = NULL;
    v->len = 0;
}

bool sql_extract_params(V list, SqlVal **out_params, int *out_count, char *err, size_t err_cap) {
    *out_params = NULL;
    *out_count = 0;
    if (list.kind != V_LIST) {
        snprintf(err, err_cap, "sql params must be a List<Json>");
        return false;
    }
    int n = size(list);
    if (n < 0 || n > RT_SQL_MAX_PARAMS) {
        snprintf(err, err_cap, "sql param count exceeds limit (%d)", RT_SQL_MAX_PARAMS);
        return false;
    }
    if (n == 0) return true;

    SqlVal *arr = (SqlVal *)calloc((size_t)n, sizeof(SqlVal));
    if (!arr) {
        snprintf(err, err_cap, "out of memory");
        return false;
    }
    *out_params = arr;
    *out_count = n;

    V roots[1] = {list};
    LmFrame frame = {lm_top, roots, 1};
    lm_top = &frame;

    for (int i = 0; i < n; i++) {
        V item = at(roots[0], i);
        if ((is_tag(item, "SqlValue") || is_tag(item, "SqlBlob")) && size(item) == 1)
            item = at(item, 0);
        if (item.kind == V_UNIT || is_tag(item, "Null")) {
            arr[i].kind = SQL_VAL_NULL;
        } else if (is_tag(item, "Boolean") && size(item) == 1) {
            arr[i].kind = SQL_VAL_BOOL;
            arr[i].i = at(item, 0).i ? 1 : 0;
        } else if (is_tag(item, "Integer") && size(item) == 1) {
            arr[i].kind = SQL_VAL_INT;
            arr[i].i = at(item, 0).i;
        } else if (is_tag(item, "Decimal") && size(item) == 1) {
            arr[i].kind = SQL_VAL_FLOAT;
            arr[i].f = at(item, 0).f;
            // SQLite would store NaN as NULL, and an infinity can't be read back.
            if (!isfinite(arr[i].f)) {
                snprintf(err, err_cap, "sql param %d is not a finite number", i + 1);
                goto fail;
            }
        } else if (is_tag(item, "Text") && size(item) == 1) {
            V tv = at(item, 0);
            size_t slen = (size_t)size(tv);
            if (slen > RT_SQL_MAX_CELL_BYTES) {
                snprintf(err, err_cap, "sql text param exceeds 1 MiB limit");
                goto fail;
            }
            arr[i].kind = SQL_VAL_TEXT;
            arr[i].s = (char *)malloc(slen + 1);
            if (!arr[i].s) { snprintf(err, err_cap, "out of memory"); goto fail; }
            if (slen > 0) memcpy(arr[i].s, str(tv), slen);
            arr[i].s[slen] = '\0';
            arr[i].len = slen;
        } else if (is_tag(item, "Array") || is_tag(item, "Object")) {
            // Serialize nested JSON values cleanly to JSON text for JSON columns.
            V enc;
            const char *why = lm_json_try_encode(item, &enc);
            if (why) {
                snprintf(err, err_cap, "sql param %d: %s", i + 1, why);
                goto fail;
            }
            size_t slen = (size_t)size(enc);
            if (slen > RT_SQL_MAX_CELL_BYTES) {
                snprintf(err, err_cap, "sql encoded json param exceeds 1 MiB limit");
                goto fail;
            }
            arr[i].kind = SQL_VAL_TEXT;
            arr[i].s = (char *)malloc(slen + 1);
            if (!arr[i].s) { snprintf(err, err_cap, "out of memory"); goto fail; }
            if (slen > 0) memcpy(arr[i].s, str(enc), slen);
            arr[i].s[slen] = '\0';
            arr[i].len = slen;
        } else if (item.kind == V_INT) {
            arr[i].kind = SQL_VAL_INT;
            arr[i].i = item.i;
        } else if (item.kind == V_FLOAT) {
            arr[i].kind = SQL_VAL_FLOAT;
            arr[i].f = item.f;
        } else if (item.kind == V_BOOL) {
            arr[i].kind = SQL_VAL_BOOL;
            arr[i].i = item.i ? 1 : 0;
        } else if (item.kind == V_STRING) {
            size_t slen = (size_t)size(item);
            if (slen > RT_SQL_MAX_CELL_BYTES) {
                snprintf(err, err_cap, "sql string param exceeds 1 MiB limit");
                goto fail;
            }
            arr[i].kind = SQL_VAL_TEXT;
            arr[i].s = (char *)malloc(slen + 1);
            if (!arr[i].s) { snprintf(err, err_cap, "out of memory"); goto fail; }
            if (slen > 0) memcpy(arr[i].s, str(item), slen);
            arr[i].s[slen] = '\0';
            arr[i].len = slen;
        } else if (item.kind == V_BYTES) {
            size_t blen = v_bytes_len(item);
            if (blen > RT_SQL_MAX_CELL_BYTES) {
                snprintf(err, err_cap, "sql bytes param exceeds 1 MiB limit");
                goto fail;
            }
            arr[i].kind = SQL_VAL_BLOB;
            arr[i].s = (char *)malloc(blen ? blen : 1);
            if (!arr[i].s) { snprintf(err, err_cap, "out of memory"); goto fail; }
            if (blen > 0) memcpy(arr[i].s, v_bytes_ptr(item), blen);
            arr[i].len = blen;
        } else {
            snprintf(err, err_cap, "unsupported sql param kind at index %d", i);
            goto fail;
        }
    }

    lm_top = frame.prev;
    return true;

fail:
    lm_top = frame.prev;
    return false;
}

// The parameters as JSON text, for an external driver.
bool sql_params_json(V list, char **out, char *err, size_t err_cap) {
    V roots[2] = {list, VUNIT};
    LmFrame frame = {lm_top, roots, 2};
    lm_top = &frame;
    int count = size(list);
    roots[1] = lm_list_sized(count);
    for (int i = 0; i < count; i++) {
        V item = at(roots[0], i);
        if (is_tag(item, "SqlValue")) item = at(item, 0);
        if (item.kind == V_BYTES || is_tag(item, "SqlBlob")) {
            snprintf(err, err_cap, "external sql drivers do not support BLOB parameters");
            lm_top = frame.prev;
            return false;
        }
        lm_list_put(roots[1], i, item);
    }
    V enc;
    const char *why = lm_json_try_encode(tag("Array", 1, &roots[1]), &enc);
    *out = why ? NULL : strndup(str(enc), (size_t)size(enc));
    if (!*out) snprintf(err, err_cap, "sql params: %s", why ? why : "out of memory");
    lm_top = frame.prev;
    return *out != NULL;
}

// True when only spaces, comments and semicolons are left.
static bool sql_is_blank(const char *s) {
    for (;;) {
        s += strspn(s, " \t\r\n\f;");
        if (s[0] == '-' && s[1] == '-') {
            s += strcspn(s, "\n");
        } else if (s[0] == '/' && s[1] == '*') {
            const char *end = strstr(s + 2, "*/");
            if (!end) return true; // SQLite closes an open comment at the end
            s = end + 2;
        } else {
            return !*s;
        }
    }
}

static int sql_bind_params(sqlite3_stmt *stmt, const SqlVal *params, int count) {
    for (int i = 0; i < count; i++) {
        int idx = i + 1;
        int rc = SQLITE_OK;
        switch (params[i].kind) {
        case SQL_VAL_NULL:
            rc = sqlite3_bind_null(stmt, idx);
            break;
        case SQL_VAL_BOOL:
        case SQL_VAL_INT:
            rc = sqlite3_bind_int64(stmt, idx, (sqlite3_int64)params[i].i);
            break;
        case SQL_VAL_FLOAT:
            rc = sqlite3_bind_double(stmt, idx, params[i].f);
            break;
        case SQL_VAL_TEXT:
            rc = sqlite3_bind_text(stmt, idx, params[i].s ? params[i].s : "",
                                   (int)params[i].len, SQLITE_TRANSIENT);
            break;
        case SQL_VAL_BLOB:
            rc = sqlite3_bind_blob(stmt, idx, params[i].s ? params[i].s : "",
                                   (int)params[i].len, SQLITE_TRANSIENT);
            break;
        }
        if (rc != SQLITE_OK) return rc;
    }
    return SQLITE_OK;
}

// Prepare the statement in `sql` and bind its parameters. *stmt is NULL for blank SQL.
// Running only the first of two statements, or reading a missing parameter as NULL, would
// hide a mistake, so both are errors.
bool sql_prepare(sqlite3 *db, const char *sql, size_t len, const SqlVal *params, int count,
                 sqlite3_stmt **stmt, char *err, size_t err_cap) {
    const char *rest = "";
    *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, (int)len, stmt, &rest) != SQLITE_OK) {
        snprintf(err, err_cap, "sqlite prepare failed: %s", sqlite3_errmsg(db));
        return false;
    }
    int want = *stmt ? sqlite3_bind_parameter_count(*stmt) : 0;
    if (!sql_is_blank(rest)) {
        snprintf(err, err_cap, "sql holds more than one statement, use sql::exec_batch");
    } else if (want != count) {
        snprintf(err, err_cap, "sql statement takes %d params, got %d", want, count);
    } else if (*stmt && sql_bind_params(*stmt, params, count) != SQLITE_OK) {
        snprintf(err, err_cap, "sqlite bind failed: %s", sqlite3_errmsg(db));
    } else {
        return true;
    }
    sqlite3_finalize(*stmt);
    *stmt = NULL;
    return false;
}

char *sql_b64_encode(const uint8_t *in, size_t len, size_t *out_len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = ((len + 2) / 3) * 4;
    char *out = (char *)malloc(olen + 1);
    if (!out) return NULL;
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | (uint32_t)in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = tbl[(v >> 6) & 63];
        out[o++] = tbl[v & 63];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}

V sql_val_to_json(const SqlVal *v) {
    switch (v->kind) {
    case SQL_VAL_NULL:
        return tag("Null", 0, NULL);
    case SQL_VAL_BOOL: {
        V b = vb(v->i != 0);
        return tag("Boolean", 1, &b);
    }
    case SQL_VAL_INT: {
        V x = vi(v->i);
        return tag("Integer", 1, &x);
    }
    case SQL_VAL_FLOAT: {
        V f = vf(v->f);
        return tag("Decimal", 1, &f);
    }
    case SQL_VAL_TEXT:
    case SQL_VAL_BLOB: {
        V s = literal(v->s ? v->s : "", v->len);
        return tag("Text", 1, &s);
    }
    }
    return tag("Null", 0, NULL);
}
