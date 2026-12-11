/* model.c -- 用 SQLite(JSON1) 管理模型列表，供 mockprovider 使用。
 *
 * 一条模型就是一个 JSON 对象，doc 原样存在 models.doc：
 *   {"id":"...","name":"...","vendor":"...","url":"...","apiKey":"...",
 *    "maxInputTokens":N,"maxOutputTokens":N,
 *    "supportsToolCall":bool,"supportsImages":bool,"supportsReasoning":bool,
 *    "reasoning":{"supportedEfforts":[...]},
 *    "contextWindow":{"supportedLengths":[...],"defaultLength":N}}
 * 未知字段保留；缺字段补默认值。构造、查询、局部更新、批量导入全部走
 * SQLite 的 json_* 函数，C 侧不引第三方 JSON 库。
 *
 * 编译：cc -std=c11 -O2 -Wall -Wextra -c model.c
 */

#include "model.h"
#include "sqlite3.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct model_store {
    sqlite3* db;
    char     err[512];
};

static const char* SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS models ("
    "id TEXT PRIMARY KEY NOT NULL,"
    "doc TEXT NOT NULL CHECK(json_valid(doc) AND json_type(doc)='object'"
    " AND json_extract(doc,'$.id')=id),"
    "created_at INTEGER NOT NULL DEFAULT (unixepoch()),"
    "updated_at INTEGER NOT NULL DEFAULT (unixepoch())"
    ");"
    "CREATE INDEX IF NOT EXISTS models_name_idx ON models(json_extract(doc,'$.name'));";

/* 默认只放一个指向本地 provider 的占位模型，不写任何真实 key。 */
static const char* SEED_SQL =
    "INSERT OR IGNORE INTO models(id,doc) VALUES('mock-model', json_object("
    "'id','mock-model','name','mock-model','vendor','Custom',"
    "'url','http://127.0.0.1:9100/v1','apiKey','sk-mock',"
    "'maxInputTokens',960000,'maxOutputTokens',65536,"
    "'supportsToolCall',1,'supportsImages',0,'supportsReasoning',1,"
    "'reasoning',json_object('supportedEfforts',json('[\"low\",\"high\",\"max\"]')),"
    "'contextWindow',json_object('supportedLengths',json('[300000,600000]'),"
    "'defaultLength',300000)));";

/* 用 json_set 补默认值，json_patch 保住 reasoning / contextWindow 里的其它字段。 */
static const char* NORMALIZE_SQL =
    "SELECT json_set(json(?1),"
    "'$.id', ?2,"
    "'$.name', coalesce(json_extract(?1,'$.name'), ?2),"
    "'$.vendor', coalesce(json_extract(?1,'$.vendor'), 'Custom'),"
    "'$.url', coalesce(json_extract(?1,'$.url'), ''),"
    "'$.apiKey', coalesce(json_extract(?1,'$.apiKey'), ''),"
    "'$.maxInputTokens', CAST(coalesce(json_extract(?1,'$.maxInputTokens'),128000) AS INTEGER),"
    "'$.maxOutputTokens', CAST(coalesce(json_extract(?1,'$.maxOutputTokens'),8192) AS INTEGER),"
    "'$.supportsToolCall', CAST(coalesce(json_extract(?1,'$.supportsToolCall'),0) AS INTEGER),"
    "'$.supportsImages', CAST(coalesce(json_extract(?1,'$.supportsImages'),0) AS INTEGER),"
    "'$.supportsReasoning', CAST(coalesce(json_extract(?1,'$.supportsReasoning'),0) AS INTEGER),"
    "'$.reasoning', json_patch(coalesce(json_extract(?1,'$.reasoning'), json('{}')),"
    " json_object('supportedEfforts', coalesce(json_extract(?1,'$.reasoning.supportedEfforts'), json('[]')))),"
    "'$.contextWindow', json_patch(coalesce(json_extract(?1,'$.contextWindow'), json('{}')),"
    " json_object('supportedLengths', coalesce(json_extract(?1,'$.contextWindow.supportedLengths'), json('[]')),"
    " 'defaultLength', CAST(coalesce(json_extract(?1,'$.contextWindow.defaultLength'),"
    " coalesce(json_extract(?1,'$.maxInputTokens'),128000)) AS INTEGER)))"
    ")";

static const char* LIST_SQL =
    "SELECT json_object('object','list','data',"
    " coalesce(json_group_array(json_set(json(doc),'$.object','model')), json('[]')))"
    " FROM (SELECT doc FROM models ORDER BY id)";

static const char* EXPORT_SQL =
    "SELECT coalesce(json_group_array(json(doc)), json('[]'))"
    " FROM (SELECT doc FROM models ORDER BY id)";

/* ------------------------------------------------------------------ 缓冲区 */
static int mstr_reserve(mstr_t* s, size_t need)
{
    size_t cap = s->cap ? s->cap : 256;
    char*  p;
    if (need > (size_t)-1 / 2) {
        return -1;
    }
    while (cap < need) {
        cap *= 2;
    }
    p = (char*)realloc(s->data, cap);
    if (!p) {
        return -1;
    }
    s->data = p;
    s->cap  = cap;
    return 0;
}

static int mstr_append(mstr_t* s, const char* p, size_t n)
{
    if (mstr_reserve(s, s->len + n + 1) < 0) {
        return -1;
    }
    memcpy(s->data + s->len, p, n);
    s->len += n;
    s->data[s->len] = 0;
    return 0;
}

static int mstr_puts(mstr_t* s, const char* p)
{
    return mstr_append(s, p, strlen(p));
}

void mstr_free(mstr_t* s)
{
    if (!s) {
        return;
    }
    free(s->data);
    s->data = NULL;
    s->len = s->cap = 0;
}

/* ------------------------------------------------------------------ 错误 */
static int errfmt(model_store_t* st, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(st->err, sizeof(st->err), fmt, ap);
    va_end(ap);
    return MODEL_ERROR;
}

static int badfmt(model_store_t* st, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(st->err, sizeof(st->err), fmt, ap);
    va_end(ap);
    return MODEL_BAD_INPUT;
}

static int sqlerr(model_store_t* st, const char* what)
{
    return errfmt(st, "%s: %s", what, sqlite3_errmsg(st->db));
}

static int exec_sql(model_store_t* st, const char* sql, const char* what)
{
    char* e = NULL;
    if (sqlite3_exec(st->db, sql, NULL, NULL, &e) != SQLITE_OK) {
        errfmt(st, "%s: %s", what, e ? e : sqlite3_errmsg(st->db));
        sqlite3_free(e);
        return MODEL_ERROR;
    }
    return MODEL_OK;
}

static sqlite3_stmt* prepare(model_store_t* st, const char* sql)
{
    sqlite3_stmt* s = NULL;
    if (sqlite3_prepare_v2(st->db, sql, -1, &s, NULL) != SQLITE_OK) {
        sqlerr(st, "prepare");
        return NULL;
    }
    return s;
}

static int bind_text(model_store_t* st, sqlite3_stmt* s, int i, const char* v)
{
    if (sqlite3_bind_text(s, i, v, -1, SQLITE_TRANSIENT) != SQLITE_OK) {
        return sqlerr(st, "bind");
    }
    return 1;
}

static int step_done(model_store_t* st, sqlite3_stmt* s, const char* what)
{
    if (sqlite3_step(s) != SQLITE_DONE) {
        return sqlerr(st, what);
    }
    return 1;
}

/* 成功返回 1，失败返回 0（与 mstr_* 的 0/-1 约定相反，便于调用处直接用）。 */
static int col_text(mstr_t* out, sqlite3_stmt* s, int col)
{
    const unsigned char* p = sqlite3_column_text(s, col);
    int                  n = sqlite3_column_bytes(s, col);
    if (!p) {
        return mstr_puts(out, "") == 0;
    }
    return mstr_append(out, (const char*)p, (size_t)n) == 0;
}

/* JSON 种类：1=object，2=array，0=其它/非法（st->err 已填）。 */
static int json_kind(model_store_t* st, const char* json)
{
    sqlite3_stmt* s = prepare(st, "SELECT json_type(?1)");
    int           kind = 0;
    if (!s) {
        return 0;
    }
    if (bind_text(st, s, 1, json)) {
        int r = sqlite3_step(s);
        if (r == SQLITE_ROW) {
            const unsigned char* t = sqlite3_column_text(s, 0);
            if (t && strcmp((const char*)t, "object") == 0) {
                kind = 1;
            } else if (t && strcmp((const char*)t, "array") == 0) {
                kind = 2;
            }
        } else if (r == SQLITE_ERROR) {
            badfmt(st, "JSON 解析失败: %s", sqlite3_errmsg(st->db));
        } else {
            sqlerr(st, "json_type");
        }
    }
    sqlite3_finalize(s);
    return kind;
}

static int check_object(model_store_t* st, const char* doc)
{
    if (json_kind(st, doc) != 1) {
        if (!st->err[0]) {
            badfmt(st, "模型必须是 JSON 对象");
        }
        return 0;
    }
    return 1;
}

static int doc_id(model_store_t* st, const char* doc, char* out, size_t n)
{
    sqlite3_stmt* s = prepare(st, "SELECT json_extract(?1,'$.id')");
    int           got = 0;
    if (!s) {
        return 0;
    }
    if (bind_text(st, s, 1, doc) && sqlite3_step(s) == SQLITE_ROW &&
        sqlite3_column_type(s, 0) == SQLITE_TEXT) {
        const unsigned char* p = sqlite3_column_text(s, 0);
        int                  k = sqlite3_column_bytes(s, 0);
        if (p && k > 0) {
            size_t take = (size_t)k;
            if (take >= n) {
                take = n - 1;
            }
            memcpy(out, p, take);
            out[take] = 0;
            got = 1;
        }
    }
    sqlite3_finalize(s);
    return got;
}

static int normalize_doc(model_store_t* st, const char* doc, const char* id, mstr_t* out)
{
    sqlite3_stmt* s = prepare(st, NORMALIZE_SQL);
    int           rc = MODEL_ERROR;
    if (!s) {
        return rc;
    }
    if (bind_text(st, s, 1, doc) && bind_text(st, s, 2, id)) {
        if (sqlite3_step(s) == SQLITE_ROW) {
            if (col_text(out, s, 0) == 0) {
                errfmt(st, "结果缓冲区不足");
            } else {
                rc = MODEL_OK;
            }
        } else {
            badfmt(st, "模型 JSON 无法规范化: %s", sqlite3_errmsg(st->db));
        }
    }
    sqlite3_finalize(s);
    return rc;
}

/* ------------------------------------------------------------------ 生命周期 */
int model_open(const char* path, model_store_t** out, char* err, size_t errn)
{
    model_store_t* st;
    int            rc;
    if (!out) {
        return MODEL_ERROR;
    }
    *out = NULL;
    st = (model_store_t*)calloc(1, sizeof(*st));
    if (!st) {
        if (err && errn) snprintf(err, errn, "out of memory");
        return MODEL_ERROR;
    }
    rc = sqlite3_open_v2(path, &st->db,
                         SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                         NULL);
    if (rc != SQLITE_OK) {
        if (err && errn) {
            snprintf(err, errn, "%s", st->db ? sqlite3_errmsg(st->db) : "out of memory");
        }
        if (st->db) sqlite3_close(st->db);
        free(st);
        return MODEL_ERROR;
    }
    rc = exec_sql(st, "PRAGMA busy_timeout=5000", "busy_timeout");
    if (rc == MODEL_OK) rc = exec_sql(st, SCHEMA_SQL, "schema");
    if (rc == MODEL_OK) rc = exec_sql(st, SEED_SQL, "seed");
    if (rc != MODEL_OK) {
        if (err && errn) snprintf(err, errn, "%s", st->err);
        sqlite3_close(st->db);
        free(st);
        return MODEL_ERROR;
    }
    *out = st;
    return MODEL_OK;
}

void model_close(model_store_t* st)
{
    if (!st) {
        return;
    }
    if (st->db) sqlite3_close(st->db);
    free(st);
}

const char* model_error(model_store_t* st)
{
    return st ? st->err : "模型库未打开";
}

/* ------------------------------------------------------------------ CRUD */
int model_get(model_store_t* st, const char* id, mstr_t* out)
{
    sqlite3_stmt* s = prepare(st, "SELECT doc FROM models WHERE id=?1");
    int           rc = MODEL_ERROR;
    int           r;
    if (!s) {
        return rc;
    }
    if (!bind_text(st, s, 1, id)) {
        sqlite3_finalize(s);
        return rc;
    }
    r = sqlite3_step(s);
    if (r == SQLITE_ROW) {
        if (col_text(out, s, 0) == 0) {
            errfmt(st, "结果缓冲区不足");
        } else {
            rc = MODEL_OK;
        }
    } else if (r == SQLITE_DONE) {
        errfmt(st, "模型不存在: %s", id);
        rc = MODEL_NOT_FOUND;
    } else {
        sqlerr(st, "get");
    }
    sqlite3_finalize(s);
    return rc;
}

int model_create(model_store_t* st, const char* doc, mstr_t* out)
{
    mstr_t        norm;
    sqlite3_stmt* s;
    char          id[256];
    int           rc;
    memset(&norm, 0, sizeof(norm));
    if (!check_object(st, doc)) {
        return MODEL_BAD_INPUT;
    }
    if (!doc_id(st, doc, id, sizeof(id))) {
        return badfmt(st, "模型缺少非空字符串 id");
    }
    rc = normalize_doc(st, doc, id, &norm);
    if (rc != MODEL_OK) {
        mstr_free(&norm);
        return rc;
    }
    s = prepare(st, "INSERT INTO models(id,doc) VALUES(?1,?2)");
    if (!s) {
        mstr_free(&norm);
        return MODEL_ERROR;
    }
    if (!bind_text(st, s, 1, id) || !bind_text(st, s, 2, norm.data)) {
        rc = MODEL_ERROR;
    } else {
        int r = sqlite3_step(s);
        if (r == SQLITE_DONE) {
            rc = MODEL_OK;
        } else if (r == SQLITE_CONSTRAINT) {
            errfmt(st, "模型 id 已存在: %s", id);
            rc = MODEL_EXISTS;
        } else {
            errfmt(st, "insert: %s", sqlite3_errmsg(st->db));
            rc = MODEL_ERROR;
        }
    }
    sqlite3_finalize(s);
    mstr_free(&norm);
    if (rc == MODEL_OK) {
        rc = model_get(st, id, out);
    }
    return rc;
}

int model_list(model_store_t* st, mstr_t* out)
{
    sqlite3_stmt* s = prepare(st, LIST_SQL);
    int           rc = MODEL_ERROR;
    if (!s) {
        return rc;
    }
    if (sqlite3_step(s) == SQLITE_ROW) {
        if (col_text(out, s, 0) == 0) {
            errfmt(st, "结果缓冲区不足");
        } else {
            rc = MODEL_OK;
        }
    } else {
        sqlerr(st, "list");
    }
    sqlite3_finalize(s);
    return rc;
}

int model_update(model_store_t* st, const char* id, const char* patch, mstr_t* out)
{
    sqlite3_stmt* s;
    mstr_t        patched, norm;
    int           rc = MODEL_ERROR;
    int           r;
    memset(&patched, 0, sizeof(patched));
    memset(&norm, 0, sizeof(norm));
    if (!check_object(st, patch)) {
        return MODEL_BAD_INPUT;
    }
    s = prepare(st, "SELECT json_patch(doc, ?2) FROM models WHERE id=?1");
    if (!s) {
        return MODEL_ERROR;
    }
    if (!bind_text(st, s, 1, id) || !bind_text(st, s, 2, patch)) {
        sqlite3_finalize(s);
        return MODEL_ERROR;
    }
    r = sqlite3_step(s);
    if (r == SQLITE_ROW) {
        if (col_text(&patched, s, 0) == 0) {
            errfmt(st, "结果缓冲区不足");
        }
    } else if (r == SQLITE_DONE) {
        errfmt(st, "模型不存在: %s", id);
        rc = MODEL_NOT_FOUND;
    } else {
        sqlerr(st, "patch");
    }
    sqlite3_finalize(s);
    if (rc == MODEL_NOT_FOUND || !patched.data) {
        mstr_free(&patched);
        return rc;
    }
    rc = normalize_doc(st, patched.data, id, &norm);
    mstr_free(&patched);
    if (rc != MODEL_OK) {
        mstr_free(&norm);
        return rc;
    }
    s = prepare(st, "UPDATE models SET doc=?2, updated_at=unixepoch() WHERE id=?1");
    if (!s) {
        mstr_free(&norm);
        return MODEL_ERROR;
    }
    if (!bind_text(st, s, 1, id) || !bind_text(st, s, 2, norm.data) ||
        !step_done(st, s, "update")) {
        rc = MODEL_ERROR;
    } else {
        rc = MODEL_OK;
    }
    sqlite3_finalize(s);
    mstr_free(&norm);
    if (rc == MODEL_OK) {
        rc = model_get(st, id, out);
    }
    return rc;
}

int model_delete(model_store_t* st, const char* id)
{
    sqlite3_stmt* s = prepare(st, "DELETE FROM models WHERE id=?1");
    int           rc = MODEL_ERROR;
    if (!s) {
        return rc;
    }
    if (bind_text(st, s, 1, id) && step_done(st, s, "delete")) {
        if (sqlite3_changes(st->db) == 0) {
            errfmt(st, "模型不存在: %s", id);
            rc = MODEL_NOT_FOUND;
        } else {
            rc = MODEL_OK;
        }
    }
    sqlite3_finalize(s);
    return rc;
}

/* ------------------------------------------------------------------ 导入导出 */
int model_export(model_store_t* st, mstr_t* out)
{
    sqlite3_stmt* s = prepare(st, EXPORT_SQL);
    int           rc = MODEL_ERROR;
    if (!s) {
        return rc;
    }
    if (sqlite3_step(s) == SQLITE_ROW) {
        if (col_text(out, s, 0) == 0) {
            errfmt(st, "结果缓冲区不足");
        } else {
            rc = MODEL_OK;
        }
    } else {
        sqlerr(st, "export");
    }
    sqlite3_finalize(s);
    return rc;
}

/* 取 payload 里的模型数组：对象看 models / data，数组直接用。 */
static int import_array(model_store_t* st, const char* payload, mstr_t* out)
{
    int kind = json_kind(st, payload);
    if (kind == 2) {
        return mstr_puts(out, payload) == 0;
    }
    if (kind == 1) {
        const char* keys[2] = { "$.models", "$.data" };
        int         i;
        for (i = 0; i < 2; i++) {
            sqlite3_stmt* s = prepare(st, "SELECT json_extract(?1, ?2)");
            int           ok = 0;
            if (!s) {
                return 0;
            }
            if (bind_text(st, s, 1, payload) && bind_text(st, s, 2, keys[i])) {
                if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_type(s, 0) == SQLITE_TEXT) {
                    ok = col_text(out, s, 0) && json_kind(st, out->data) == 2;
                }
            }
            sqlite3_finalize(s);
            if (ok) {
                return 1;
            }
            mstr_free(out);
        }
        badfmt(st, "导入内容需要是数组，或含 models / data 数组的对象");
        return 0;
    }
    if (!st->err[0]) {
        badfmt(st, "导入内容不是 JSON 数组或对象");
    }
    return 0;
}

int model_import(model_store_t* st, const char* payload, int replace,
                 int* added, int* updated, int* skipped)
{
    mstr_t        src, val, norm;
    sqlite3_stmt* each = NULL, *exists = NULL, *ins = NULL, *upd = NULL;
    int           rc = MODEL_ERROR, in_tx = 0, a = 0, u = 0, sk = 0;
    memset(&src, 0, sizeof(src));
    memset(&val, 0, sizeof(val));
    memset(&norm, 0, sizeof(norm));
    if (added) *added = 0;
    if (updated) *updated = 0;
    if (skipped) *skipped = 0;
    if (!import_array(st, payload, &src)) {
        return MODEL_BAD_INPUT;
    }

    each   = prepare(st, "SELECT json_type(value), json_extract(value,'$.id'), json(value)"
                         " FROM json_each(?1)");
    exists = prepare(st, "SELECT 1 FROM models WHERE id=?1");
    ins    = prepare(st, "INSERT INTO models(id,doc) VALUES(?1,?2)");
    upd    = prepare(st, "UPDATE models SET doc=?2, updated_at=unixepoch() WHERE id=?1");
    if (!each || !exists || !ins || !upd) {
        goto done;
    }
    if (exec_sql(st, "BEGIN IMMEDIATE", "begin") != MODEL_OK) {
        goto done;
    }
    in_tx = 1;
    if (replace && exec_sql(st, "DELETE FROM models", "replace") != MODEL_OK) {
        goto done;
    }
    if (!bind_text(st, each, 1, src.data)) {
        goto done;
    }
    for (;;) {
        sqlite3_stmt* dst;
        char          id[256];
        int           r = sqlite3_step(each);
        int           existed;
        if (r == SQLITE_DONE) {
            break;
        }
        if (r != SQLITE_ROW) {
            sqlerr(st, "json_each");
            goto done;
        }
        {
            const unsigned char* tp = sqlite3_column_text(each, 0);
            const unsigned char* ip = sqlite3_column_text(each, 1);
            const unsigned char* vp = sqlite3_column_text(each, 2);
            int                  vn = sqlite3_column_bytes(each, 2);
            size_t               k;
            if (!tp || strcmp((const char*)tp, "object") != 0 ||
                sqlite3_column_type(each, 1) != SQLITE_TEXT || !ip ||
                sqlite3_column_bytes(each, 1) == 0 || !vp) {
                sk++;
                continue;
            }
            k = (size_t)sqlite3_column_bytes(each, 1);
            if (k >= sizeof(id)) k = sizeof(id) - 1;
            memcpy(id, ip, k);
            id[k] = 0;
            mstr_free(&val);
            if (mstr_append(&val, (const char*)vp, (size_t)vn) < 0) {
                errfmt(st, "结果缓冲区不足");
                goto done;
            }
        }
        mstr_free(&norm);
        rc = normalize_doc(st, val.data, id, &norm);
        if (rc != MODEL_OK) {
            goto done;
        }
        sqlite3_reset(exists);
        if (!bind_text(st, exists, 1, id)) goto done;
        r = sqlite3_step(exists);
        if (r == SQLITE_ROW) {
            existed = 1;
        } else if (r == SQLITE_DONE) {
            existed = 0;
        } else {
            sqlerr(st, "exists");
            goto done;
        }
        sqlite3_reset(exists);
        dst = existed ? upd : ins;
        sqlite3_reset(dst);
        if (!bind_text(st, dst, 1, id) || !bind_text(st, dst, 2, norm.data) ||
            !step_done(st, dst, "import write")) {
            goto done;
        }
        if (existed) u++; else a++;
    }
    if (exec_sql(st, "COMMIT", "commit") != MODEL_OK) {
        goto done;
    }
    in_tx = 0;
    rc = MODEL_OK;

done:
    if (in_tx) {
        sqlite3_exec(st->db, "ROLLBACK", NULL, NULL, NULL);
    }
    sqlite3_finalize(each);
    sqlite3_finalize(exists);
    sqlite3_finalize(ins);
    sqlite3_finalize(upd);
    mstr_free(&src);
    mstr_free(&val);
    mstr_free(&norm);
    if (rc == MODEL_OK) {
        if (added) *added = a;
        if (updated) *updated = u;
        if (skipped) *skipped = sk;
    } else {
        if (rc != MODEL_BAD_INPUT) {
            rc = MODEL_ERROR;
        }
        if (!st->err[0]) {
            errfmt(st, "导入失败");
        }
    }
    return rc;
}

int model_public_doc(model_store_t* st, const char* doc, mstr_t* out)
{
    sqlite3_stmt* s = prepare(st, "SELECT json_set(json(?1),'$.object','model')");
    int           rc = MODEL_ERROR;
    if (!s) {
        return rc;
    }
    if (bind_text(st, s, 1, doc)) {
        if (sqlite3_step(s) == SQLITE_ROW) {
            if (col_text(out, s, 0) == 0) {
                errfmt(st, "结果缓冲区不足");
            } else {
                rc = MODEL_OK;
            }
        } else {
            badfmt(st, "模型 JSON 非法: %s", sqlite3_errmsg(st->db));
        }
    }
    sqlite3_finalize(s);
    return rc;
}
