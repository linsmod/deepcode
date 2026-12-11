#ifndef MODEL_H
#define MODEL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 返回值：成功 0；其余见下。详细信息用 model_error() 取。 */
#define MODEL_OK        0
#define MODEL_NOT_FOUND 1
#define MODEL_EXISTS    2
#define MODEL_BAD_INPUT 3
#define MODEL_ERROR     4

typedef struct model_store model_store_t;

/* 可增长字符串：调用方用 mstr_free() 释放。 */
typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} mstr_t;

void mstr_free(mstr_t* s);

/* 打开/关闭模型库。path 用 ":memory:" 可建内存库；失败时写 err。 */
int  model_open(const char* path, model_store_t** out, char* err, size_t errn);
void model_close(model_store_t* st);
const char* model_error(model_store_t* st);

/* CRUD。doc / patch 都必须是 JSON 对象，doc 必须带非空字符串 id。
 * out 返回规范化后的完整模型 JSON（update 也返回更新后的完整对象）。 */
int model_create(model_store_t* st, const char* doc, mstr_t* out);
int model_get(model_store_t* st, const char* id, mstr_t* out);
int model_list(model_store_t* st, mstr_t* out);       /* OpenAI list 信封 */
int model_update(model_store_t* st, const char* id, const char* patch, mstr_t* out);
int model_delete(model_store_t* st, const char* id);

/* 导出为模型 JSON 数组；导入接受数组、{"models": [...]} 或 {"data": [...]}。
 * replace=1 时先清空库；三个计数可为 NULL。 */
int model_export(model_store_t* st, mstr_t* out);
int model_import(model_store_t* st, const char* payload, int replace,
                 int* added, int* updated, int* skipped);

/* 给 OpenAI 风格响应用：在模型 JSON 上补一个 "object":"model"。 */
int model_public_doc(model_store_t* st, const char* doc, mstr_t* out);

#ifdef __cplusplus
}
#endif

#endif /* MODEL_H */
