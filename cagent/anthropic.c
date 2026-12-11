/* Anthropic 兼容的对外模型 API（服务端）。
 *
 * 官方 chat-demo（webui）按 DeepSeek 的 Anthropic 兼容协议调用：
 *   POST /anthropic/v1/messages     -> text/event-stream，事件以 message_stop 结束
 *   POST /anthropic/v1/files        -> multipart 上传附件，返回 FileObject
 *   DELETE /anthropic/v1/files/<id> -> 删除附件
 *   GET  /models                    -> 校验 API Key（见 http.c 的 /models 别名）
 *
 * 上游仍然走模型库里的 provider，OpenAI / Anthropic 两种 apiFormat 都支持；
 * 本文件只负责协议转换，不参与 WebUI 的会话落库。
 */
#include "common.h"

#define AN_FILES_DIR  "/tmp/anthropic-files"
#define AN_MAX_TOKENS 4096
#define AN_CHUNK_CP   24

#ifdef _WIN32
#  define an_mkdir(p) _mkdir(p)
#else
#  define an_mkdir(p) mkdir((p), 0700)
#endif

typedef struct {
    char      *content;
    char      *reasoning;
    long long  in_tokens;
    long long  out_tokens;
    char       model[256];   /* 实际使用的模型 id（可能是默认模型回退的结果） */
    char       err[512];
    int        http;
} an_reply_t;


/* ---------------------------------------------------------------- 小工具 */

static const char *an_find(const char *hay, size_t hlen, const char *needle, size_t nlen)
{
    size_t i;

    if (!nlen || hlen < nlen)
        return NULL;
    for (i = 0; i + nlen <= hlen; i++)
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0)
            return hay + i;
    return NULL;
}


static int an_starts_ci(const char *s, size_t n, const char *pfx)
{
    size_t k = strlen(pfx), i;

    if (n < k)
        return 0;
    for (i = 0; i < k; i++)
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)pfx[i]))
            return 0;
    return 1;
}


/* 从 "name=value; name2=..." 里取 value（支持引号） */
static void an_param(const char *s, size_t n, const char *key, char *out, size_t cap)
{
    size_t k = strlen(key), i;

    out[0] = 0;
    for (i = 0; i + k < n; i++) {
        size_t j;
        if (!an_starts_ci(s + i, n - i, key))
            continue;
        j = i + k;
        while (j < n && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j >= n || s[j] != '=')
            continue;
        j++;
        while (j < n && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j < n && s[j] == '"') {
            size_t a = ++j, b;
            while (j < n && s[j] != '"')
                j++;
            b = j;
            if (b - a >= cap)
                b = a + cap - 1;
            memcpy(out, s + a, b - a);
            out[b - a] = 0;
        } else {
            size_t a = j, b;
            while (j < n && s[j] != ';' && s[j] != ' ' && s[j] != '\t')
                j++;
            b = j;
            if (b - a >= cap)
                b = a + cap - 1;
            memcpy(out, s + a, b - a);
            out[b - a] = 0;
        }
        return;
    }
}


static void an_error(resp_t *rs, int status, const char *type, const char *msg)
{
    jv *root = jv_obj();
    jv *err = jv_obj();

    jv_obj_set_str(root, "type", "error");
    jv_obj_set_str(err, "type", type);
    jv_obj_set_str(err, "message", msg);
    jv_obj_set(root, "error", err);
    rs->status = status;
    resp_take_json(rs, root);   /* 顺带带上 CORS / no-cache */
}


/* SSE 的 error 帧：webui 收到后按 ApiError('stream', message) 展示 */
static void an_stream_error(sock_t fd, const char *type, const char *msg)
{
    jv *root = jv_obj();
    jv *err = jv_obj();

    jv_obj_set_str(root, "type", "error");
    jv_obj_set_str(err, "type", type);
    jv_obj_set_str(err, "message", msg);
    jv_obj_set(root, "error", err);
    sse_emit(fd, "error", root);
    jv_free(root);
}


/* 文件 id 只允许这些字符，避免 ../ 之类的路径穿越 */
static int an_id_ok(const char *id)
{
    size_t i;

    if (!id || !*id || strlen(id) > 96)
        return 0;
    for (i = 0; id[i]; i++)
        if (!isalnum((unsigned char)id[i]) && id[i] != '_' && id[i] != '-')
            return 0;
    return 1;
}


static void an_meta_path(char *out, size_t n, const char *id, const char *ext)
{
    snprintf(out, n, "%s/%s%s", AN_FILES_DIR, id, ext);
}


/* 取附件的原始文件名（上传时写进 <id>.json） */
static void an_file_name(const char *id, char *out, size_t n)
{
    char path[512];
    char buf[1024];
    size_t len;
    FILE *f;
    jv *doc;

    snprintf(out, n, "%s", id ? id : "文件");
    if (!an_id_ok(id))
        return;
    an_meta_path(path, sizeof path, id, ".json");
    f = fopen(path, "rb");
    if (!f)
        return;
    len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = 0;
    doc = jv_parse(buf, len);
    if (doc) {
        const char *fn = jv_get_str(doc, "filename");
        if (*fn)
            snprintf(out, n, "%s", fn);
        jv_free(doc);
    }
}


/* ---------------------------------------------------------------- 请求解析 */

static int an_wants_thinking(const jv *body)
{
    const jv *th = jv_obj_get(body, "thinking");

    if (!th)
        return 0;
    if (th->k == JV_BOOL)
        return th->u.b;
    if (th->k == JV_STR)
        return strcmp(th->u.s, "enabled") == 0;
    return jv_streq(jv_obj_get(th, "type"), "enabled");
}


/* 系统消息默认以后端为准：客户端没带 system（或为空）时用 cagent 的
 * AGENT_SYSTEM_PROMPT；带了就按请求走（webui 设置里显式允许重写时才会带）。
 * 要调整默认提示词只改 globals.c 的 AGENT_SYSTEM_PROMPT。 */
static char *an_system_text(const jv *body)
{
    const jv *sys = jv_obj_get(body, "system");
    sb_t b;

    sb_init(&b);
    if (sys && sys->k == JV_STR) {
        sb_puts(&b, sys->u.s);
    } else if (sys && sys->k == JV_ARR) {
        for (size_t i = 0; i < sys->n; i++) {
            const char *t = jv_get_str(sys->item[i], "text");
            if (*t) {
                if (b.len)
                    sb_putc(&b, '\n');
                sb_puts(&b, t);
            }
        }
    }
    if (b.p && b.len)
        return sb_take(&b);
    sb_free(&b);
#if defined(HAVE_AGENT) && !defined(_WIN32)
    return xstrdup(AGENT_SYSTEM_PROMPT);
#else
    return NULL;
#endif
}


static void an_content_text(const jv *content, sb_t *out)
{
    size_t i;

    if (!content)
        return;
    if (content->k == JV_STR) {
        sb_puts(out, content->u.s);
        return;
    }
    if (content->k != JV_ARR)
        return;
    for (i = 0; i < content->n; i++) {
        const jv *blk = content->item[i];
        const char *type = jv_get_str(blk, "type");
        if (strcmp(type, "text") == 0) {
            const char *t = jv_get_str(blk, "text");
            if (*t) {
                if (out->len)
                    sb_putc(out, '\n');
                sb_puts(out, t);
            }
        } else if (strcmp(type, "image") == 0 || strcmp(type, "document") == 0) {
            const char *fid = jv_get_str(jv_obj_get(blk, "source"), "file_id");
            char name[192];
            an_file_name(fid, name, sizeof name);
            if (out->len)
                sb_putc(out, '\n');
            sb_putf(out, "[附件: %s]", name);
        }
        /* thinking / server_tool_use / 搜索结果 / tool_use：不回灌上游 */
    }
}


/* 相邻同角色合并：Anthropic 上游按 user/assistant 交替组织消息 */
static void an_push_msg(jv *arr, const char *role, const char *text)
{
    if (arr->n) {
        jv *last = arr->item[arr->n - 1];
        if (strcmp(jv_get_str(last, "role"), role) == 0) {
            sb_t b;
            sb_init(&b);
            sb_puts(&b, jv_get_str(last, "content"));
            if (b.len)
                sb_puts(&b, "\n\n");
            sb_puts(&b, text);
            jv_obj_set_str(last, "content", b.p ? b.p : "");
            sb_free(&b);
            return;
        }
    }
    {
        jv *m = jv_obj();
        jv_obj_set_str(m, "role", role);
        jv_obj_set_str(m, "content", text);
        jv_arr_push(arr, m);
    }
}


static jv *an_messages_array(const jv *body)
{
    const jv *msgs = jv_obj_get(body, "messages");
    jv *arr = jv_arr();

    if (msgs && msgs->k == JV_ARR) {
        for (size_t i = 0; i < msgs->n; i++) {
            const jv *m = msgs->item[i];
            const char *role = jv_get_str(m, "role");
            const char *up;
            sb_t txt;

            if (strcmp(role, "assistant") == 0)
                up = "assistant";
            else if (strcmp(role, "user") == 0 || strcmp(role, "latest_reminder") == 0)
                up = "user";
            else
                continue;

            sb_init(&txt);
            an_content_text(jv_obj_get(m, "content"), &txt);
            if (txt.len)
                an_push_msg(arr, up, txt.p);
            sb_free(&txt);
        }
    }
    return arr;
}


/* 发往上游的请求体；msgs 会被 clone（所有权留在调用方） */
static char *an_request_body(const jv *msgs, const char *system, const char *model,
                             int api_format, int think, size_t *out_len)
{
    jv *top = jv_obj();
    jv *arr = jv_arr();
    sb_t b;

    jv_obj_set_str(top, "model", model);
    if (api_format != API_FORMAT_ANTHROPIC && system && *system) {
        jv *m = jv_obj();
        jv_obj_set_str(m, "role", "system");
        jv_obj_set_str(m, "content", system);
        jv_arr_push(arr, m);
    }
    for (size_t i = 0; i < msgs->n; i++)
        jv_arr_push(arr, jv_clone(msgs->item[i]));
    jv_obj_set(top, "messages", arr);
    jv_obj_set_int(top, "max_tokens", AN_MAX_TOKENS);

    if (api_format == API_FORMAT_ANTHROPIC) {
        if (system && *system)
            jv_obj_set_str(top, "system", system);
        if (think) {
            jv *th = jv_obj();
            jv_obj_set_str(th, "type", "enabled");
            jv_obj_set_int(th, "budget_tokens", 2048);
            jv_obj_set(top, "thinking", th);
        }
    } else {
        jv *th = jv_obj();
        jv_obj_set_bool(top, "stream", 0);
        jv_obj_set_str(th, "type", think ? "enabled" : "disabled");
        jv_obj_set(top, "thinking", th);
    }

    sb_init(&b);
    jv_dump(&b, top);
    jv_free(top);
    *out_len = b.len;
    return sb_take(&b);
}


/* 按上游格式解析回复：正文 / 思考 / token 用量 */
static int an_parse_reply(const char *data, size_t len, int api_format, an_reply_t *out)
{
    jv *doc = jv_parse(data, len);
    const jv *usage;
    int ok = 0;

    if (!doc || doc->k != JV_OBJ)
        goto done;

    if (api_format == API_FORMAT_ANTHROPIC) {
        const jv *content = jv_obj_get(doc, "content");
        sb_t txt, th;
        sb_init(&txt);
        sb_init(&th);
        if (content && content->k == JV_ARR) {
            for (size_t i = 0; i < content->n; i++) {
                const jv *blk = content->item[i];
                const char *type = jv_get_str(blk, "type");
                if (strcmp(type, "text") == 0)
                    sb_puts(&txt, jv_get_str(blk, "text"));
                else if (strcmp(type, "thinking") == 0)
                    sb_puts(&th, jv_get_str(blk, "thinking"));
            }
        }
        out->content = (txt.p && *txt.p) ? sb_take(&txt) : NULL;
        out->reasoning = (th.p && *th.p) ? sb_take(&th) : NULL;
        sb_free(&txt);
        sb_free(&th);
        usage = jv_obj_get(doc, "usage");
        out->in_tokens = jv_get_int(usage, "input_tokens", 0);
        out->out_tokens = jv_get_int(usage, "output_tokens", 0);
    } else {
        const jv *choices = jv_obj_get(doc, "choices");
        const jv *msg = NULL;
        const char *c, *r;

        if (choices && choices->k == JV_ARR && choices->n)
            msg = jv_obj_get(choices->item[0], "message");
        c = jv_get_str(msg, "content");
        r = jv_get_str(msg, "reasoning_content");
        out->content = *c ? xstrdup(c) : NULL;
        out->reasoning = *r ? xstrdup(r) : NULL;
        usage = jv_obj_get(doc, "usage");
        out->in_tokens = jv_get_int(usage, "prompt_tokens", 0);
        out->out_tokens = jv_get_int(usage, "completion_tokens", 0);
    }

    ok = (out->content && *out->content) || (out->reasoning && *out->reasoning);
done:
    jv_free(doc);
    return ok;
}


/* 调上游模型并解析。ping_fd >= 0 时在等待期间发 SSE 注释保活。 */
static int an_generate(req_t *rq, sock_t ping_fd, an_reply_t *out)
{
    jv *body = rq->json;
    const char *req_model = jv_get_str(body, "model");
    int think = an_wants_thinking(body);
    char *system = an_system_text(body);
    jv *msgs = an_messages_array(body);
    agent_provider_t provider;
    char *endpoint = NULL, *req = NULL;
    size_t req_len = 0;
    sb_t resp;
    int ok = 0;

    memset(out, 0, sizeof *out);
    sb_init(&resp);

    mock_log("[anthropic] req: msgs=%lu model=%s body=%luB",
             (unsigned long)msgs->n, req_model, (unsigned long)rq->body_len);
    if (!msgs->n) {
        snprintf(out->err, sizeof out->err, "messages 为空");
        goto done;
    }
    if (!provider_resolve(req_model, &provider)) {
        snprintf(out->err, sizeof out->err,
                 "模型库里没有可用的 provider（请先在 /v1/models 配置带 url 的模型）");
        goto done;
    }
    endpoint = provider_chat_endpoint(provider.url, provider.api_format);
    if (!endpoint) {
        snprintf(out->err, sizeof out->err, "provider url 为空");
        goto done;
    }
    req = an_request_body(msgs, system, provider.model, provider.api_format, think, &req_len);

#if defined(HAVE_AGENT) && !defined(_WIN32)
    {
        agent_loop_ctx_t lc;
        stop_cell_t cell;
        char auth[768];
        const char *hdrs[4];
        int nh = 0;

        memset(&lc, 0, sizeof lc);
        memset(&cell, 0, sizeof cell);
        lc.stop = &cell;
        lc.fd = ping_fd;
        lc.api_format = provider.api_format;
        lc.think_wanted = think;

        hdrs[nh++] = "Content-Type: application/json";
        if (provider.api_format == API_FORMAT_ANTHROPIC) {
            snprintf(auth, sizeof auth, "x-api-key: %s", provider.key);
            hdrs[nh++] = auth;
            hdrs[nh++] = "anthropic-version: 2023-06-01";
        } else {
            snprintf(auth, sizeof auth, "Authorization: Bearer %s",
                     *provider.key ? provider.key : "none");
            hdrs[nh++] = auth;
        }

        mock_log("[anthropic] -> %s format=%s model=%s msgs=%lu think=%d",
                 endpoint, provider.api_format == API_FORMAT_ANTHROPIC ? "anthropic" : "openai",
                 provider.model, (unsigned long)msgs->n, think);
        if (!agent_https_post(endpoint, hdrs, nh, req, req_len, &resp, &lc) ||
            resp.len == 0) {
            snprintf(out->err, sizeof out->err, "上游请求失败: %s (url=%s)",
                     lc.last_err[0] ? lc.last_err
                                    : (lc.last_http ? "empty response" : "curl error"),
                     endpoint);
            out->http = lc.last_http;
            goto done;
        }
        out->http = lc.last_http;
    }
    if (out->http >= 400) {
        snprintf(out->err, sizeof out->err, "上游返回 HTTP %d: %.300s", out->http,
                 resp.p ? resp.p : "");
        goto done;
    }
    if (!an_parse_reply(resp.p ? resp.p : "", resp.len, provider.api_format, out)) {
        snprintf(out->err, sizeof out->err, "上游响应无法解析: %.300s",
                 resp.p ? resp.p : "");
        goto done;
    }
    ok = 1;
#else
    snprintf(out->err, sizeof out->err,
             "当前构建未启用上游模型调用（需要 HAVE_AGENT 的 riscv64 版本）");
#endif

done:
    sb_free(&resp);
    free(req);
    free(endpoint);
    free(system);
    jv_free(msgs);
    if (!ok) {
        free(out->content);
        free(out->reasoning);
        out->content = out->reasoning = NULL;
        mock_log("[anthropic] fail: %s", out->err);
    }
    return ok;
}


/* ---------------------------------------------------------------- SSE 输出 */

static void an_usage(jv *obj, long long in_tok, long long out_tok)
{
    jv_obj_set_int(obj, "input_tokens", in_tok);
    jv_obj_set_int(obj, "cache_creation_input_tokens", 0);
    jv_obj_set_int(obj, "cache_read_input_tokens", 0);
    jv_obj_set_int(obj, "output_tokens", out_tok);
}


static int an_block_delta(sock_t fd, int index, const char *kind, const char *text)
{
    jv *d = jv_obj();
    jv *delta = jv_obj();
    int rc;

    jv_obj_set_str(d, "type", "content_block_delta");
    jv_obj_set_int(d, "index", index);
    jv_obj_set_str(delta, "type", kind);
    jv_obj_set_str(delta, strcmp(kind, "text_delta") == 0 ? "text" : "thinking", text);
    jv_obj_set(d, "delta", delta);
    rc = sse_emit(fd, "content_block_delta", d);
    jv_free(d);
    return rc;
}


/* 把一段文本按码点切片推成 delta；返回 -1 表示连接断了 */
static int an_send_text(sock_t fd, int index, const char *kind, const char *text)
{
    char **chunks;
    size_t n = 0, i;
    int rc = 0;

    if (!text || !*text)
        return 0;
    chunks = chunk_text(text, AN_CHUNK_CP, &n);
    for (i = 0; i < n; i++) {
        if (an_block_delta(fd, index, kind, chunks[i]) < 0) {
            rc = -1;
            break;
        }
        if (g_stream_delay > 0)
            sleep_secs(0.01 * g_stream_delay);
    }
    chunk_free(chunks, n);
    return rc;
}


/* ---------------------------------------------------------------- 会话落库
 *
 * 复用旧 C/S 的 chat_session / chat_message：payload 原样透传，
 * 因此这里直接存 webui 自己的消息对象（blocks/files 等），由前端读回。
 *   - 请求带 chat_session_id 且会话不存在时按该 id 建行，标题取首个提问；
 *   - 用户消息在调上游前写入，助手消息在生成成功后写入；
 *   - parentId/selectedChildId 同步落库，刷新后仍能定位当前分支。
 */
static const jv *an_last_of_role(const jv *body, const char *role)
{
    const jv *msgs = jv_obj_get(body, "messages");

    if (!msgs || msgs->k != JV_ARR)
        return NULL;
    for (size_t i = msgs->n; i > 0; i--) {
        const jv *m = msgs->item[i - 1];
        if (strcmp(jv_get_str(m, "role"), role) == 0)
            return m;
    }
    return NULL;
}


static int an_wants_search(const jv *body)
{
    const jv *tools = jv_obj_get(body, "tools");

    if (!tools || tools->k != JV_ARR)
        return 0;
    for (size_t i = 0; i < tools->n; i++)
        if (jv_streq(jv_obj_get(tools->item[i], "name"), "deepseek_web_search"))
            return 1;
    return 0;
}


/* 只取正文，不把附件占位符写进用户消息 */
static void an_text_only(const jv *content, sb_t *out)
{
    if (!content)
        return;
    if (content->k == JV_STR) {
        sb_puts(out, content->u.s);
        return;
    }
    if (content->k != JV_ARR)
        return;
    for (size_t i = 0; i < content->n; i++) {
        const jv *blk = content->item[i];
        if (strcmp(jv_get_str(blk, "type"), "text") != 0)
            continue;
        {
            const char *t = jv_get_str(blk, "text");
            if (!*t)
                continue;
            if (out->len)
                sb_putc(out, '\n');
            sb_puts(out, t);
        }
    }
}


/* 会话标题 = 首问前 24 个码点 */
static char *an_title_of(const jv *user)
{
    sb_t t;
    char *title = NULL;

    sb_init(&t);
    an_text_only(jv_obj_get(user, "content"), &t);
    if (t.len) {
        size_t n = 0;
        char **chunks = chunk_text(t.p, 24, &n);
        if (n) {
            char *p;
            title = xstrdup(chunks[0]);
            for (p = title; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t')
                    *p = ' ';
        }
        chunk_free(chunks, n);
    }
    sb_free(&t);
    return title;
}


/* 不存在就建会话行；返回新建时的标题（调用方 free），已存在返回 NULL */
static char *an_ensure_session(const char *sid, const char *model, const jv *user)
{
    jv *s = db_session(sid);
    jv *row;
    char *title;
    double t;

    if (s) {
        jv_free(s);
        return NULL;
    }
    title = an_title_of(user);
    if (!title || !*title) {
        free(title);
        title = xstrdup("新对话");
    }
    t = now_secs();
    row = jv_obj();
    jv_obj_set_str(row, "id", sid);
    jv_obj_set_str(row, "title", title);
    jv_obj_set_str(row, "title_type", "USER_INPUT");
    jv_obj_set_str(row, "model_type", "webui");
    jv_obj_set_str(row, "current_model", model);
    jv_obj_set_bool(row, "pinned", 0);
    jv_obj_set_real(row, "inserted_at", t);
    jv_obj_set_real(row, "updated_at", t);
    jv_obj_set_int(row, "version", 0);
    db_create_session_row(row);
    jv_free(row);
    return title;
}


/* 新消息挂到父消息下：父消息的 selectedChildId 指向它，刷新后仍显示这一分支 */
static void an_link_child(const char *sid, const char *parent_id, const char *child_id)
{
    jv *p;

    if (!parent_id || !*parent_id)
        return;
    p = db_message(sid, parent_id, NULL, NULL);
    if (!p)
        return;
    jv_obj_set_str(p, "selectedChildId", child_id);
    db_add_message(sid, p, 0, NULL);
    jv_free(p);
}


/* 写用户消息；返回消息 id（调用方 free） */
static char *an_store_user(const char *sid, const jv *msg)
{
    char *id = jv_get_idstr(msg, "id");
    char *parent = jv_get_idstr(msg, "parentId");
    const jv *parent_v = jv_obj_get(msg, "parentId");
    /* 显式 null 是根消息（编辑首条问题）；没传或空串才追加到末尾 */
    int explicit_root = parent_v && parent_v->k == JV_NULL;
    const jv *files = jv_obj_get(msg, "files");
    double created = jv_num(jv_obj_get(msg, "createdAt"));
    sb_t text;
    jv *p;

    if (!*id) {
        free(id);
        id = uuid4_str();
    }
    if (!*parent && !explicit_root) {
        jv *last = db_last_message(sid, NULL);
        if (last) {
            free(parent);
            parent = jv_get_idstr(last, "message_id");
            jv_free(last);
        }
    }
    sb_init(&text);
    an_text_only(jv_obj_get(msg, "content"), &text);
    p = jv_obj();
    jv_obj_set_str(p, "message_id", id);
    jv_obj_set_str(p, "id", id);
    jv_obj_set_str(p, "role", "user");
    jv_obj_set_str(p, "status", "done");
    jv_obj_set_real(p, "inserted_at", now_secs());
    jv_obj_set_real(p, "createdAt", created > 0 ? created : now_secs() * 1000.0);
    jv_obj_set_str(p, "content", text.p ? text.p : "");
    jv_obj_set(p, "files", (files && files->k == JV_ARR) ? jv_clone(files) : jv_arr());
    if (*parent) {
        jv_obj_set_str(p, "parent_id", parent);
        jv_obj_set_str(p, "parentId", parent);
    } else {
        jv_obj_set_null(p, "parent_id");
        jv_obj_set_null(p, "parentId");
    }
    db_add_message(sid, p, 0, NULL);
    jv_free(p);
    sb_free(&text);
    an_link_child(sid, parent, id);
    free(parent);
    return id;
}


/* tool_blocks 里已按真实时序带了分段思考，就不再补一条聚合思考 */
static int an_has_thinking(const jv *blocks)
{
    if (!blocks || blocks->k != JV_ARR)
        return 0;
    for (size_t i = 0; i < blocks->n; i++)
        if (jv_streq(jv_obj_get(blocks->item[i], "type"), "thinking"))
            return 1;
    return 0;
}


/* 写助手消息；续写时沿用前端传回的 id，避免刷新后出现两条。
 * tool_blocks 是本轮工具块（可为 NULL），按流里的顺序插在正文之前，
 * 这样刷新后 webui 仍能把「命令/输出」卡片重新渲染出来。
 * message_id 是本轮流式消息 id：生成中途也用同一个 id 落 WIP 进度，
 * 结束时原地覆盖成最终内容，刷新后不会多出一条。 */
static void an_store_reply(const char *sid, const jv *body, const char *model,
                           const char *user_id, const an_reply_t *rep,
                           const jv *tool_blocks, const char *message_id,
                           const char *status, int think, int search)
{
    const jv *msgs = jv_obj_get(body, "messages");
    const jv *prefix_msg = NULL;
    char *id = NULL;
    jv *p, *blocks, *usage;

    if (msgs && msgs->k == JV_ARR && msgs->n) {
        const jv *last = msgs->item[msgs->n - 1];
        if (jv_streq(jv_obj_get(last, "role"), "assistant") &&
            jv_truthy(jv_obj_get(last, "prefix"))) {
            prefix_msg = last;
            id = jv_get_idstr(last, "id");
            if (!*id) {
                free(id);
                id = NULL;
            }
        }
    }
    if (!id && message_id && *message_id)
        id = xstrdup(message_id);
    if (!id)
        id = uuid4_str();

    blocks = jv_arr();
    if (tool_blocks && tool_blocks->k == JV_ARR) {
        for (size_t i = 0; i < tool_blocks->n; i++)
            jv_arr_push(blocks, jv_clone(tool_blocks->item[i]));
    }
    if (!an_has_thinking(tool_blocks) && rep->reasoning && *rep->reasoning) {
        jv *blk = jv_obj();
        jv_obj_set_str(blk, "type", "thinking");
        jv_obj_set_str(blk, "thinking", rep->reasoning);
        jv_arr_push(blocks, blk);
    }
    {
        sb_t all;
        sb_init(&all);
        if (prefix_msg)
            an_content_text(jv_obj_get(prefix_msg, "content"), &all);
        if (rep->content && *rep->content)
            sb_puts(&all, rep->content);
        if (all.len) {
            jv *blk = jv_obj();
            jv_obj_set_str(blk, "type", "text");
            jv_obj_set_str(blk, "text", all.p);
            jv_arr_push(blocks, blk);
        }
        sb_free(&all);
    }

    usage = jv_obj();
    jv_obj_set_int(usage, "input_tokens", rep->in_tokens);
    jv_obj_set_int(usage, "cache_creation_input_tokens", 0);
    jv_obj_set_int(usage, "cache_read_input_tokens", 0);
    jv_obj_set_int(usage, "output_tokens", rep->out_tokens);

    p = jv_obj();
    jv_obj_set_str(p, "message_id", id);
    jv_obj_set_str(p, "id", id);
    jv_obj_set_str(p, "role", "assistant");
    jv_obj_set_str(p, "status", status && *status ? status : "done");
    jv_obj_set_real(p, "inserted_at", now_secs());
    jv_obj_set_real(p, "createdAt", now_secs() * 1000.0);
    jv_obj_set_str(p, "model", rep->model[0] ? rep->model : model);
    jv_obj_set_bool(p, "thinking", think);
    jv_obj_set_bool(p, "search", search);
    jv_obj_set_bool(p, "prefix", 1);
    jv_obj_set_str(p, "stopReason", "end_turn");
    jv_obj_set(p, "blocks", blocks);
    jv_obj_set(p, "usage", usage);
    if (user_id && *user_id) {
        jv_obj_set_str(p, "parent_id", user_id);
        jv_obj_set_str(p, "parentId", user_id);
    } else {
        jv_obj_set_null(p, "parent_id");
        jv_obj_set_null(p, "parentId");
    }
    db_add_message(sid, p, 0, NULL);
    jv_free(p);
    an_link_child(sid, user_id, id);
    free(id);
}


/* ---------------------------------------------------- agent loop（带 shell 工具）
 *
 * webui 这条链路没有工具调用能力，但后端 agent loop 有。这里把请求历史直接
 * 注入 adam，静默跑工具循环，工具生命周期转成 Anthropic 块下发：
 *   server_tool_use(kind=shell) -> shell_tool_result
 * 正文/思考在循环结束后按普通块发出。
 */
#if defined(HAVE_AGENT) && !defined(_WIN32)
typedef struct {
    sock_t fd;
    int    index;
    int    think_n;     /* 已下发的思考块数：有值时不再重复发聚合思考 */
    jv    *blocks;      /* 同步留一份，落库后刷新页面仍能显示工具卡片 */
    /* 生成中途的进度落库：刷新页面时能看到正在执行的卡片和数据 */
    const char *sid;
    const char *uid;
    const char *model;
    const char *mid;
    double      started;
    /* 正在进行中的 shell 结果块：命令输出以增量 delta 形式持续追加 */
    int         result_open;
    int         result_index;
    jv         *result_block;
    double      last_persist;
    /* 真流式：当前打开的思考(1)/正文(2)块 */
    int         stream_open;
    int         think_streamed;   /* 本轮思考已经边生成边下发 */
    int         text_streamed;    /* 最近一次模型调用已实时下发正文 */
} an_tool_ctx_t;


static const char *an_tool_status(const jv *frag)
{
    const char *st = jv_get_str(frag, "status");

    if (strcmp(st, "FINISHED") == 0)
        return "done";
    if (strcmp(st, "BACKGROUND") == 0)
        return "background";
    /* 用户中断：命令有输出、有耗时，只是没跑完，前端按“已中断”展示 */
    if (strcmp(st, "STOPPED") == 0)
        return "stopped";
    return "failed";
}


static void an_tool_id(char *out, size_t n, const jv *frag)
{
    snprintf(out, n, "shell_%lld", (long long)jv_get_int(frag, "stage_id", 0));
}


/* 生成中途把当前进度写成 WIP 助手消息（同一 message_id 反复覆盖）。
 * 刷新页面时 webui 先看到已有思考/工具卡，再接上后续进度。
 * 命令输出每秒都在变，delta 路径用 force=0 节流，避免把数据库写爆。 */
static void an_persist_progress(an_tool_ctx_t *tc, int force)
{
    jv *p;
    double now;

    if (!tc || !tc->sid || !*tc->sid || !tc->uid || !*tc->uid ||
        !tc->mid || !*tc->mid)
        return;
    now = now_secs();
    if (!force && now - tc->last_persist < 1.0)
        return;
    tc->last_persist = now;
    p = jv_obj();
    jv_obj_set_str(p, "message_id", tc->mid);
    jv_obj_set_str(p, "id", tc->mid);
    jv_obj_set_str(p, "role", "assistant");
    jv_obj_set_str(p, "status", "WIP");
    jv_obj_set_real(p, "inserted_at", tc->started);
    jv_obj_set_real(p, "createdAt", tc->started * 1000.0);
    jv_obj_set_str(p, "model", tc->model && *tc->model ? tc->model : "");
    jv_obj_set_bool(p, "prefix", 1);
    jv_obj_set_str(p, "stopReason", "end_turn");
    jv_obj_set(p, "blocks", tc->blocks ? jv_clone(tc->blocks) : jv_arr());
    jv_obj_set_str(p, "parent_id", tc->uid);
    jv_obj_set_str(p, "parentId", tc->uid);
    db_add_message(tc->sid, p, 0, NULL);
    jv_free(p);
}


/* 关闭实时下发中的思考/正文块（没有打开就什么也不做） */
static void an_stream_close(an_tool_ctx_t *tc)
{
    jv *d;

    if (!tc || tc->stream_open == 0)
        return;
    d = jv_obj();
    jv_obj_set_str(d, "type", "content_block_stop");
    jv_obj_set_int(d, "index", tc->index);
    sse_emit(tc->fd, "content_block_stop", d);
    jv_free(d);
    tc->index++;
    tc->stream_open = 0;
}


/* 实时下发一段思考(kind=1)或正文(kind=2)：需要时先开块，切换时先关旧块。 */
static void an_stream_chunk(an_tool_ctx_t *tc, int kind, const char *text)
{
    jv *d, *blk;
    const char *key = kind == 1 ? "thinking" : "text";

    if (!tc || tc->fd < 0 || !text || !*text)
        return;
    if (tc->stream_open != kind) {
        an_stream_close(tc);
        d = jv_obj();
        blk = jv_obj();
        jv_obj_set_str(d, "type", "content_block_start");
        jv_obj_set_int(d, "index", tc->index);
        jv_obj_set_str(blk, "type", key);
        jv_obj_set_str(blk, key, "");
        jv_obj_set(d, "content_block", blk);
        sse_emit(tc->fd, "content_block_start", d);
        jv_free(d);
        tc->stream_open = kind;
        if (kind == 1)
            tc->think_streamed = 1;
    }
    d = jv_obj();
    blk = jv_obj();
    jv_obj_set_str(d, "type", "content_block_delta");
    jv_obj_set_int(d, "index", tc->index);
    jv_obj_set_str(blk, "type", kind == 1 ? "thinking_delta" : "text_delta");
    jv_obj_set_str(blk, key, text);
    jv_obj_set(d, "delta", blk);
    sse_emit(tc->fd, "content_block_delta", d);
    jv_free(d);
    if (kind == 2)
        tc->text_streamed = 1;
}


/* 一段思考收尾：立刻按 Anthropic 的 thinking 块下发，保证和工具卡的交错顺序
 * 与真实时序一致（思考 -> 工具卡 -> 思考 -> 工具卡 -> ... -> 正文）。
 * 真流式下这段思考已经边生成边发过，这里只把打开的块收尾并落库。 */
static void an_tool_think(an_tool_ctx_t *tc, const jv *frag)
{
    const char *text = jv_get_str(frag, "content");
    jv *d, *blk;

    if (!tc || tc->fd < 0 || !text || !*text)
        return;
    if (tc->blocks) {
        jv *stored = jv_obj();
        jv_obj_set_str(stored, "type", "thinking");
        jv_obj_set_str(stored, "thinking", text);
        jv_arr_push(tc->blocks, stored);
    }
    if (tc->think_streamed) {
        an_stream_close(tc);
        tc->think_streamed = 0;
    } else {
        d = jv_obj();
        blk = jv_obj();
        jv_obj_set_str(d, "type", "content_block_start");
        jv_obj_set_int(d, "index", tc->index);
        jv_obj_set_str(blk, "type", "thinking");
        jv_obj_set_str(blk, "thinking", "");
        jv_obj_set(d, "content_block", blk);
        sse_emit(tc->fd, "content_block_start", d);
        jv_free(d);
        an_send_text(tc->fd, tc->index, "thinking_delta", text);
        d = jv_obj();
        jv_obj_set_str(d, "type", "content_block_stop");
        jv_obj_set_int(d, "index", tc->index);
        sse_emit(tc->fd, "content_block_stop", d);
        jv_free(d);
        tc->index++;
    }
    tc->think_n++;
    an_persist_progress(tc, 1);
}


static void an_tool_stop(an_tool_ctx_t *tc);

/* 工具开始：调用块是原子的，立刻关闭；随后开一个 status=running 的结果块，
 * 命令输出通过 shell_output_delta 增量追加，结束时用 shell_result_delta 收尾。 */
static void an_tool_start(an_tool_ctx_t *tc, const jv *frag)
{
    jv *d = jv_obj(), *blk = jv_obj(), *input = jv_obj(), *caller = jv_obj();
    jv *res, *content, *stored = NULL;
    char id[32];

    /* 真流式：工具调用前的正文/思考先收尾，再开工具卡 */
    an_stream_close(tc);
    tc->think_streamed = 0;
    tc->text_streamed = 0;

    an_tool_id(id, sizeof id, frag);
    jv_obj_set_str(d, "type", "content_block_start");
    jv_obj_set_int(d, "index", tc->index);
    jv_obj_set_str(blk, "type", "server_tool_use");
    jv_obj_set_str(blk, "id", id);
    jv_obj_set_str(blk, "name", "shell");
    jv_obj_set_str(blk, "kind", "shell");
    jv_obj_set_str(input, "command", jv_get_str(frag, "command"));
    jv_obj_set(blk, "input", input);
    jv_obj_set_str(caller, "type", "direct");
    jv_obj_set(blk, "caller", caller);
    jv_obj_set(d, "content_block", blk);
    if (tc->blocks)
        jv_arr_push(tc->blocks, jv_clone(blk));
    sse_emit(tc->fd, "content_block_start", d);
    jv_free(d);
    an_tool_stop(tc);            /* 关闭调用块 */

    res = jv_obj();
    content = jv_obj();
    jv_obj_set_str(res, "type", "shell_tool_result");
    jv_obj_set_str(res, "tool_use_id", id);
    jv_obj_set_str(res, "kind", "shell");
    jv_obj_set_str(content, "type", "shell_result");
    jv_obj_set_str(content, "status", "running");
    jv_obj_set_int(content, "exit_code", 0);
    jv_obj_set_str(content, "output", "");
    jv_obj_set_real(content, "elapsed_secs", 0);
    jv_obj_set_str(content, "output_path", "");
    jv_obj_set_real(content, "started_at", jv_num(jv_obj_get(frag, "started_at")));
    jv_obj_set_int(content, "tco_speed_step", 1);
    jv_obj_set(content, "tco_speed", jv_arr());
    jv_obj_set_null(content, "task_id");
    jv_obj_set_bool(content, "background", 0);
    jv_obj_set(res, "content", content);
    if (tc->blocks) {
        stored = jv_clone(res);
        jv_arr_push(tc->blocks, stored);
    }
    tc->result_block = stored;
    tc->result_index = tc->index;
    tc->result_open = 1;
    d = jv_obj();
    jv_obj_set_str(d, "type", "content_block_start");
    jv_obj_set_int(d, "index", tc->index);
    jv_obj_set(d, "content_block", res);
    sse_emit(tc->fd, "content_block_start", d);
    jv_free(d);
    an_persist_progress(tc, 1);   /* 命令开始：刷新就能看到「正在执行」的卡片 */
}


static void an_tool_stop(an_tool_ctx_t *tc)
{
    jv *d = jv_obj();

    jv_obj_set_str(d, "type", "content_block_stop");
    jv_obj_set_int(d, "index", tc->index);
    sse_emit(tc->fd, "content_block_stop", d);
    jv_free(d);
    tc->index++;
}


/* 命令运行中：把新输出增量推给前端（shell_output_delta），
 * 同时同步到落库块；落库按秒节流，避免输出密集时反复写库。 */
static void an_tool_delta(an_tool_ctx_t *tc, const char *text)
{
    jv *d, *delta;

    if (!tc || !text || !*text || !tc->result_open)
        return;
    if (tc->result_block) {
        jv *content = jv_obj_get(tc->result_block, "content");
        if (content && content->k == JV_OBJ) {
            sb_t out;
            sb_init(&out);
            sb_puts(&out, jv_get_str(content, "output"));
            sb_puts(&out, text);
            jv_obj_set_str(content, "output", out.p ? out.p : "");
            sb_free(&out);
        }
    }
    d = jv_obj();
    delta = jv_obj();
    jv_obj_set_str(d, "type", "content_block_delta");
    jv_obj_set_int(d, "index", tc->result_index);
    jv_obj_set_str(delta, "type", "shell_output_delta");
    jv_obj_set_str(delta, "text", text);
    jv_obj_set(d, "delta", delta);
    sse_emit(tc->fd, "content_block_delta", d);
    jv_free(d);
    an_persist_progress(tc, 0);
}


/* 命令运行中：把耗时/速度/输出路径等进度同步到结果块，
 * 中断或进程异常退出时刷新页面也能看到“跑了多久、输出了多少”。 */
static void an_tool_progress(an_tool_ctx_t *tc, const jv *frag)
{
    jv *d, *delta, *content;

    if (!tc || !tc->result_open || !tc->result_block)
        return;
    content = jv_obj_get(tc->result_block, "content");
    if (!content || content->k != JV_OBJ)
        return;
    if (jv_obj_get(frag, "elapsed_secs"))
        jv_obj_set_real(content, "elapsed_secs", jv_num(jv_obj_get(frag, "elapsed_secs")));
    if (jv_obj_get(frag, "tco_speed"))
        jv_obj_set(content, "tco_speed", jv_clone(jv_obj_get(frag, "tco_speed")));
    if (jv_obj_get(frag, "tco_speed_step"))
        jv_obj_set_int(content, "tco_speed_step", jv_get_int(frag, "tco_speed_step", 1));
    if (*jv_get_str(frag, "output_path"))
        jv_obj_set_str(content, "output_path", jv_get_str(frag, "output_path"));
    if (*jv_get_str(frag, "task_id"))
        jv_obj_set_str(content, "task_id", jv_get_str(frag, "task_id"));

    d = jv_obj();
    delta = jv_obj();
    jv_obj_set_str(d, "type", "content_block_delta");
    jv_obj_set_int(d, "index", tc->result_index);
    jv_obj_set_str(delta, "type", "shell_progress_delta");
    jv_obj_set_real(delta, "elapsed_secs", jv_num(jv_obj_get(content, "elapsed_secs")));
    jv_obj_set(delta, "tco_speed", jv_clone(jv_obj_get(content, "tco_speed")));
    jv_obj_set_int(delta, "tco_speed_step", jv_get_int(content, "tco_speed_step", 1));
    jv_obj_set_str(delta, "output_path", jv_get_str(content, "output_path"));
    jv_obj_set(d, "delta", delta);
    sse_emit(tc->fd, "content_block_delta", d);
    jv_free(d);
    an_persist_progress(tc, 0);
}


static void an_tool_done(an_tool_ctx_t *tc, const jv *frag)
{
    jv *d, *delta, *content;

    if (!tc || !tc->result_open)
        return;
    content = jv_obj();
    jv_obj_set_str(content, "type", "shell_result");
    jv_obj_set_str(content, "status", an_tool_status(frag));
    jv_obj_set_int(content, "exit_code", jv_get_int(frag, "exit_code", 0));
    jv_obj_set_str(content, "output", jv_get_str(frag, "result"));
    jv_obj_set_real(content, "elapsed_secs", jv_num(jv_obj_get(frag, "elapsed_secs")));
    jv_obj_set_str(content, "output_path", jv_get_str(frag, "output_path"));
    /* 每秒输出字符数采样：前端画速度折线 */
    {
        const jv *sp = jv_obj_get(frag, "tco_speed");
        jv_obj_set(content, "tco_speed", (sp && sp->k == JV_ARR) ? jv_clone(sp) : jv_arr());
    }
    /* 采样间隔与命令开始时间：hover 时把下标换算成“耗时 | 时刻” */
    jv_obj_set_int(content, "tco_speed_step", jv_get_int(frag, "tco_speed_step", 1));
    jv_obj_set_real(content, "started_at", jv_num(jv_obj_get(frag, "started_at")));
    jv_obj_set_bool(content, "background", jv_get_bool(frag, "background", 0));
    if (jv_get_bool(frag, "background", 0))
        jv_obj_set_str(content, "background_reason", jv_get_str(frag, "background_reason"));
    /* 资源用量：命令结束时 wait4 才有值，转后台的轮次不带 */
    if (jv_obj_get(frag, "cpu_secs"))
        jv_obj_set_real(content, "cpu_secs", jv_num(jv_obj_get(frag, "cpu_secs")));
    if (jv_obj_get(frag, "mem_kb"))
        jv_obj_set_int(content, "mem_kb", jv_get_int(frag, "mem_kb", 0));
    {
        const char *tid = jv_get_str(frag, "task_id");
        if (*tid)
            jv_obj_set_str(content, "task_id", tid);
        else
            jv_obj_set_null(content, "task_id");
    }
    /* 落库块换成最终内容（含完整输出） */
    if (tc->result_block)
        jv_obj_set(tc->result_block, "content", jv_clone(content));

    d = jv_obj();
    delta = jv_obj();
    jv_obj_set_str(d, "type", "content_block_delta");
    jv_obj_set_int(d, "index", tc->result_index);
    jv_obj_set_str(delta, "type", "shell_result_delta");
    jv_obj_set(delta, "content", content);
    jv_obj_set(d, "delta", delta);
    sse_emit(tc->fd, "content_block_delta", d);
    jv_free(d);

    d = jv_obj();
    jv_obj_set_str(d, "type", "content_block_stop");
    jv_obj_set_int(d, "index", tc->result_index);
    sse_emit(tc->fd, "content_block_stop", d);
    jv_free(d);
    tc->index = tc->result_index + 1;
    tc->result_open = 0;
    tc->result_block = NULL;
    an_persist_progress(tc, 1);     /* 命令结束：刷新能看到输出/速度 */
}


static void an_tool_event(void *ud, const char *type, const jv *frag)
{
    an_tool_ctx_t *tc = ud;

    if (!tc || tc->fd < 0 || !frag)
        return;
    if (strcmp(type, "start") == 0)
        an_tool_start(tc, frag);
    else if (strcmp(type, "done") == 0)
        an_tool_done(tc, frag);
    else if (strcmp(type, "think") == 0)
        an_tool_think(tc, frag);
    else if (strcmp(type, "delta") == 0)
        an_tool_delta(tc, jv_get_str(frag, "text"));
    else if (strcmp(type, "text") == 0)
        an_stream_chunk(tc, 2, jv_get_str(frag, "text"));
    else if (strcmp(type, "reasoning") == 0)
        an_stream_chunk(tc, 1, jv_get_str(frag, "text"));
    else if (strcmp(type, "tick") == 0)
        an_tool_progress(tc, frag);
}


/* 内容块里是否有可当提问的文本（纯工具结果的 user 消息不算提问） */
static int an_content_has_text(const jv *content)
{
    if (!content)
        return 0;
    if (content->k == JV_STR)
        return content->u.s && *content->u.s;
    if (content->k != JV_ARR)
        return 0;
    for (size_t i = 0; i < content->n; i++) {
        const jv *b = content->item[i];
        if (jv_streq(jv_obj_get(b, "type"), "text") && *jv_get_str(b, "text"))
            return 1;
    }
    return 0;
}


/* 把请求里的历史灌进 adam（最后一条有文本的 user 作为 prompt）。
 * shell 工具按原生 tool_calls / tool 消息回灌：模型能分清“这是真跑过的命令”，
 * 又不会像纯文本摘要那样被模仿成自己的输出格式。 */
static adam_history_t *an_build_history(const jv *body, sb_t *prompt, int *has_prompt)
{
    const jv *msgs = jv_obj_get(body, "messages");
    adam_history_t *h = adam_history_create();
    long last_user = -1;

    *has_prompt = 0;
    sb_init(prompt);
    if (!msgs || msgs->k != JV_ARR)
        return h;
    for (size_t i = 0; i < msgs->n; i++) {
        const jv *m = msgs->item[i];
        if (strcmp(jv_get_str(m, "role"), "user") == 0 &&
            an_content_has_text(jv_obj_get(m, "content")))
            last_user = (long)i;
    }
    for (size_t i = 0; i < msgs->n; i++) {
        const jv *m = msgs->item[i];
        const char *role = jv_get_str(m, "role");
        const jv *content = jv_obj_get(m, "content");
        sb_t text;

        if ((long)i == last_user) {
            an_text_only(content, prompt);
            *has_prompt = prompt->len > 0;
            continue;
        }
        if (strcmp(role, "assistant") == 0) {
            adam_tool_call_t calls[8];
            char *argbuf[8];
            int ncalls = 0;
            memset(calls, 0, sizeof calls);
            memset(argbuf, 0, sizeof argbuf);
            sb_init(&text);
            an_text_only(content, &text);
            if (content && content->k == JV_ARR) {
                for (size_t k = 0; k < content->n && ncalls < 8; k++) {
                    const jv *b = content->item[k];
                    const char *id, *cmd;
                    jv *doc;
                    sb_t js;
                    if (!jv_streq(jv_obj_get(b, "type"), "server_tool_use") ||
                        !jv_streq(jv_obj_get(b, "kind"), "shell"))
                        continue;
                    id = jv_get_str(b, "id");
                    cmd = jv_get_str(jv_obj_get(b, "input"), "command");
                    if (!*id || !*cmd)
                        continue;
                    doc = jv_obj();
                    jv_obj_set_str(doc, "command", cmd);
                    sb_init(&js);
                    jv_dump(&js, doc);
                    jv_free(doc);
                    calls[ncalls].id = id;
                    calls[ncalls].name = "shell";
                    argbuf[ncalls] = sb_take(&js);
                    calls[ncalls].arguments_json = argbuf[ncalls];
                    ncalls++;
                }
            }
            if (text.len || ncalls > 0)
                adam_history_append_assistant(h, text.p ? text.p : "",
                                              ncalls ? calls : NULL, (size_t)ncalls);
            for (int k = 0; k < ncalls; k++)
                free(argbuf[k]);
            sb_free(&text);
        } else if (strcmp(role, "user") == 0) {
            if (content && content->k == JV_ARR) {
                for (size_t k = 0; k < content->n; k++) {
                    const jv *b = content->item[k];
                    const jv *c;
                    const char *tid;
                    sb_t rb;
                    if (!jv_streq(jv_obj_get(b, "type"), "shell_tool_result"))
                        continue;
                    tid = jv_get_str(b, "tool_use_id");
                    c = jv_obj_get(b, "content");
                    if (!*tid || !c)
                        continue;
                    sb_init(&rb);
                    sb_putf(&rb, "[%s exit=%d]\n",
                            *jv_get_str(c, "status") ? jv_get_str(c, "status") : "done",
                            (int)jv_get_int(c, "exit_code", 0));
                    sb_puts(&rb, jv_get_str(c, "output"));
                    adam_history_append_tool(h, rb.p ? rb.p : "", tid);
                    sb_free(&rb);
                }
            }
            sb_init(&text);
            an_text_only(content, &text);
            if (text.len)
                adam_history_append_user(h, text.p);
            sb_free(&text);
        }
    }
    return h;
}


/* 走 agent loop：真实执行 shell 工具；返回最终思考/正文。
 * cell 是外部注册的停止标记：/api/v0/chat/stop_stream 靠它中断这一轮。 */
static int an_generate_agent(req_t *rq, sock_t ping_fd, an_tool_ctx_t *tc, an_reply_t *out,
                             stop_cell_t *cell)
{
    jv *body = rq->json;
    const char *req_model = jv_get_str(body, "model");
    char model_id[256];
    int think = an_wants_thinking(body);
    adam_history_t *history;
    sb_t prompt;
    int has_prompt = 0;
    jv *seed = NULL, *agent = NULL;
    int ok = 0;

    memset(out, 0, sizeof *out);
    history = an_build_history(body, &prompt, &has_prompt);
    if (!has_prompt) {
        snprintf(out->err, sizeof out->err, "messages 里没有可用的用户提问");
        goto done;
    }
    /* webui 的默认值 deepseek-flash 表示“由服务端挑默认模型”，不是模型库里的 id；
     * 这里按约定回退到默认 provider，而不是把它当成失效的绑定模型直接报错。 */
    {
        agent_provider_t probe;

        if (!provider_resolve_bound(req_model, &probe)) {
            if (!provider_resolve(NULL, &probe)) {
                snprintf(out->err, sizeof out->err,
                         "没有可用的模型：模型库里没有配置 provider（请求 model=%.120s）",
                         *req_model ? req_model : "(empty)");
                goto done;
            }
            mock_log("[anthropic] model=%.120s 不在模型库，回退默认模型 id=%s",
                     *req_model ? req_model : "(empty)", probe.id);
            snprintf(model_id, sizeof model_id, "%s", probe.id);
            req_model = model_id;
        }
        snprintf(out->model, sizeof out->model, "%s", probe.id);
    }
    seed = jv_obj();
    jv_obj_set_str(seed, "model", req_model);
    jv_obj_set_bool(seed, "thinking", think);
    jv_obj_set_str(seed, "prompt", prompt.p);

    mock_log("[anthropic] agent loop: model=%s msgs=%ld think=%d",
             *req_model ? req_model : DEFAULT_MODEL, (long)adam_history_count(history), think);
    agent = agent_run_dialog(seed, cell, ping_fd, history, an_tool_event, tc);
    if (!agent) {
        snprintf(out->err, sizeof out->err, "模型调用失败（agent loop 未返回结果）");
        goto done;
    }
    {
        const char *status = jv_get_str(agent, "status");
        const char *answer = jv_get_str(agent, "answer");
        const char *thinking = jv_get_str(agent, "thinking");

        if (strcmp(status, "FAILED") == 0) {
            snprintf(out->err, sizeof out->err, "%s",
                     *answer ? answer : "模型调用失败");
            goto done;
        }
        out->content = *answer ? xstrdup(answer) : NULL;
        out->reasoning = *thinking ? xstrdup(thinking) : NULL;
        out->out_tokens = jv_get_int(agent, "tokens", 0);
        ok = 1;
    }
done:
    jv_free(agent);
    jv_free(seed);
    adam_history_destroy(history);
    sb_free(&prompt);
    if (!ok) {
        free(out->content);
        free(out->reasoning);
        out->content = out->reasoning = NULL;
        mock_log("[anthropic] agent fail: %s", out->err);
    }
    return ok;
}
#endif


void anthropic_stream(req_t *rq, resp_t *rs)
{
    sock_t fd = rq->fd;
    const jv *body = rq->json;
    const char *req_model = jv_get_str(body, "model");
    /* 优先用客户端给的 message_id：webui 本地生成回复 id，停止按钮按它调
     * /api/v0/chat/stop_stream；没有或非法时才自己生成。 */
    char *mid = jv_get_idstr(body, "message_id");
    if (!an_id_ok(mid)) {
        free(mid);
        mid = uuid4_str();
    }
    char *sid = jv_get_idstr(body, "chat_session_id");
    char *session_title = NULL;
    char *user_id = NULL;
    an_reply_t rep;
    int think = an_wants_thinking(body);
    int search = an_wants_search(body);
    int index = 0, failed = 0;
    int generated = 0;        /* 生成函数是否真的跑过（决定要不要写最终消息） */
    int stopped = 0;          /* 用户/前端请求停止这一轮 */
    jv *tool_blocks = NULL;   /* agent 路径下收集本轮工具块，落库用 */
    int thinking_done = 0;    /* 思考已按段实时下发，结尾不再补聚合思考 */
    int text_streamed = 0;    /* 正文已随模型生成实时下发，结尾不再重发 */

    memset(&rep, 0, sizeof rep);

    (void)rs;
    /* 先落用户消息；会话不存在时按客户端 id 建行并生成标题 */
    if (*sid) {
        const jv *um = an_last_of_role(body, "user");
        if (um) {
            session_title = an_ensure_session(sid, req_model, um);
            user_id = an_store_user(sid, um);
        }
    }
    {
        jv *start = jv_obj(), *msg = jv_obj(), *usage = jv_obj();
        jv_obj_set_str(start, "type", "message_start");
        jv_obj_set_str(msg, "id", mid);
        jv_obj_set_str(msg, "type", "message");
        jv_obj_set_str(msg, "role", "assistant");
        jv_obj_set_str(msg, "model", *req_model ? req_model : DEFAULT_MODEL);
        jv_obj_set(msg, "content", jv_arr());
        jv_obj_set_null(msg, "stop_reason");
        jv_obj_set_null(msg, "stop_sequence");
        an_usage(usage, 0, 0);
        jv_obj_set(msg, "usage", usage);
        jv_obj_set(start, "message", msg);
        if (sse_emit(fd, "message_start", start) < 0)
            failed = 1;
        jv_free(start);
    }

#if defined(HAVE_AGENT) && !defined(_WIN32)
    {
        /* 走 agent loop：真实执行 shell 工具，工具状态实时转成 Anthropic 块 */
        an_tool_ctx_t tc;
        stop_cell_t cell;
        memset(&cell, 0, sizeof cell);
        /* 注册到活动流表：刷新后前端仍可用 /api/v0/chat/stop_stream 停掉这一轮 */
        if (*sid)
            stream_register(&cell, sid, mid);
        tc.fd = fd;
        tc.index = 0;
        tc.think_n = 0;
        tc.result_open = 0;
        tc.result_index = 0;
        tc.result_block = NULL;
        tc.last_persist = 0;
        tc.stream_open = 0;
        tc.think_streamed = 0;
        tc.text_streamed = 0;
        tool_blocks = jv_arr();
        tc.blocks = tool_blocks;
        tc.sid = sid;
        tc.uid = user_id;
        tc.model = rep.model;   /* an_generate_agent 解析后写入，供中途落库用 */
        tc.mid = mid;
        tc.started = now_secs();
        /* 先落一条空的 WIP：模型还没吐字时刷新，也能看到“正在生成” */
        an_persist_progress(&tc, 1);
        /* 即使 message_start 就写失败（用户刷新/关页），也把这一轮跑完并落库：
         * 前端回来要靠历史里的进度和最终内容恢复，不能因为连接断了就放弃。 */
        generated = 1;
        if (!an_generate_agent(rq, fd, &tc, &rep, &cell)) {
            an_stream_error(fd, "api_error", rep.err);
            failed = 1;
        }
        stopped = stream_stopped(&cell);
        an_stream_close(&tc);        /* 收尾：关闭仍在打开的实时思考/正文块 */
        text_streamed = tc.text_streamed;
        if (*sid)
            stream_unregister(&cell);
        index = tc.index;
        thinking_done = tc.think_n > 0;
    }
#else
    generated = 1;
    if (!an_generate(rq, fd, &rep)) {
        an_stream_error(fd, "api_error", rep.err);
        failed = 1;
    }
#endif

    if (!failed && !thinking_done && rep.reasoning && *rep.reasoning) {
        jv *d = jv_obj(), *blk = jv_obj();
        jv_obj_set_str(d, "type", "content_block_start");
        jv_obj_set_int(d, "index", index);
        jv_obj_set_str(blk, "type", "thinking");
        jv_obj_set_str(blk, "thinking", "");
        jv_obj_set(d, "content_block", blk);
        if (sse_emit(fd, "content_block_start", d) < 0)
            failed = 1;
        jv_free(d);
        if (!failed && an_send_text(fd, index, "thinking_delta", rep.reasoning) < 0)
            failed = 1;
        if (!failed) {
            jv *stop = jv_obj();
            jv_obj_set_str(stop, "type", "content_block_stop");
            jv_obj_set_int(stop, "index", index);
            if (sse_emit(fd, "content_block_stop", stop) < 0)
                failed = 1;
            jv_free(stop);
        }
        index++;
    }

    if (!failed && !text_streamed && rep.content && *rep.content) {
        jv *d = jv_obj(), *blk = jv_obj();
        jv_obj_set_str(d, "type", "content_block_start");
        jv_obj_set_int(d, "index", index);
        jv_obj_set_str(blk, "type", "text");
        jv_obj_set_str(blk, "text", "");
        jv_obj_set(d, "content_block", blk);
        if (sse_emit(fd, "content_block_start", d) < 0)
            failed = 1;
        jv_free(d);
        if (!failed && an_send_text(fd, index, "text_delta", rep.content) < 0)
            failed = 1;
        if (!failed) {
            jv *stop = jv_obj();
            jv_obj_set_str(stop, "type", "content_block_stop");
            jv_obj_set_int(stop, "index", index);
            if (sse_emit(fd, "content_block_stop", stop) < 0)
                failed = 1;
            jv_free(stop);
        }
        index++;
    }

    if (!failed) {
        jv *d = jv_obj(), *delta = jv_obj(), *usage = jv_obj();
        jv_obj_set_str(d, "type", "message_delta");
        jv_obj_set_str(delta, "stop_reason", "end_turn");
        jv_obj_set_null(delta, "stop_sequence");
        /* 新会话的首轮回复顺带把标题带给前端 */
        if (session_title && *session_title)
            jv_obj_set_str(delta, "title", session_title);
        jv_obj_set(d, "delta", delta);
        an_usage(usage, rep.in_tokens, rep.out_tokens);
        jv_obj_set(d, "usage", usage);
        if (sse_emit(fd, "message_delta", d) < 0)
            failed = 1;
        jv_free(d);
    }
    if (!failed) {
        jv *d = jv_obj();
        jv_obj_set_str(d, "type", "message_stop");
        sse_emit(fd, "message_stop", d);
        jv_free(d);
    }

    mock_log("[anthropic] stream done: content=%luB reasoning=%luB in=%lld out=%lld failed=%d",
             (unsigned long)(rep.content ? strlen(rep.content) : 0),
             (unsigned long)(rep.reasoning ? strlen(rep.reasoning) : 0),
             rep.in_tokens, rep.out_tokens, failed);
    /* 生成成功后落助手消息；失败时保留已写入的提问，由前端展示报错 */
    /* 生成成功后落助手消息；失败时保留已写入的提问，由前端展示报错。
     * 注意不能用 failed 判断：客户端刷新/断开也会让 failed=1，但这一轮其实
     * 已经跑完，必须把最终内容覆盖掉中途的 WIP，刷新回来才能看到结果。 */
    if (generated && *sid && user_id) {
        const char *final_state = stopped ? "INCOMPLETE" : "done";
        if (rep.err[0]) {
            /* 生成失败也要把中途的 WIP 收尾，否则刷新后一直停在“正在执行” */
            an_reply_t failed_rep;
            memset(&failed_rep, 0, sizeof failed_rep);
            failed_rep.content = rep.err;
            snprintf(failed_rep.model, sizeof failed_rep.model, "%s", rep.model);
            an_store_reply(sid, body, *req_model ? req_model : DEFAULT_MODEL, user_id,
                           &failed_rep, tool_blocks, mid, "FAILED", think, search);
        } else {
            an_store_reply(sid, body, *req_model ? req_model : DEFAULT_MODEL, user_id, &rep,
                           tool_blocks, mid, final_state, think, search);
        }
    }
    jv_free(tool_blocks);
    if (*sid)
        db_touch_session(sid, 0);
    free(sid);
    free(session_title);
    free(user_id);
    free(rep.content);
    free(rep.reasoning);
    free(mid);
}


/* ---------------------------------------------------------------- 端处理 */

void h_anthropic_messages(req_t *rq, resp_t *rs)
{
    const jv *msgs = jv_obj_get(rq->json, "messages");

    if (!msgs || msgs->k != JV_ARR || !msgs->n) {
        an_error(rs, 400, "invalid_request_error", "messages is required");
        return;
    }
    if (!strcmp(rq->method, "POST") && jv_get_bool(rq->json, "stream", 0)) {
        rs->sse = 1;
        rs->anthropic = 1;
        return;
    }
    /* 非流式：同步生成后一次性返回完整 message */
    {
        an_reply_t rep;
        if (!an_generate(rq, -1, &rep)) {
            an_error(rs, 502, "api_error", rep.err);
            return;
        }
        {
            jv *root = jv_obj(), *content = jv_arr(), *usage = jv_obj();
            char *mid = uuid4_str();
            jv_obj_set_str(root, "id", mid);
            jv_obj_set_str(root, "type", "message");
            jv_obj_set_str(root, "role", "assistant");
            jv_obj_set_str(root, "model", jv_get_str(rq->json, "model"));
            if (rep.reasoning && *rep.reasoning) {
                jv *blk = jv_obj();
                jv_obj_set_str(blk, "type", "thinking");
                jv_obj_set_str(blk, "thinking", rep.reasoning);
                jv_arr_push(content, blk);
            }
            {
                jv *blk = jv_obj();
                jv_obj_set_str(blk, "type", "text");
                jv_obj_set_str(blk, "text", rep.content ? rep.content : "");
                jv_arr_push(content, blk);
            }
            jv_obj_set(root, "content", content);
            jv_obj_set_str(root, "stop_reason", "end_turn");
            jv_obj_set_null(root, "stop_sequence");
            an_usage(usage, rep.in_tokens, rep.out_tokens);
            jv_obj_set(root, "usage", usage);
            resp_take_json(rs, root);
            free(mid);
            free(rep.content);
            free(rep.reasoning);
        }
    }
}


/* ---------------------------------------------------------------- Files API */

static int an_boundary(const char *ctype, char *out, size_t cap)
{
    const char *p;

    out[0] = 0;
    if (!ctype)
        return 0;
    for (p = ctype; *p; p++) {
        if (an_starts_ci(p, strlen(p), "boundary=")) {
            const char *v = p + 9;
            size_t n = 0;
            if (*v == '"') {
                v++;
                while (v[n] && v[n] != '"' && n + 1 < cap)
                    n++;
            } else {
                while (v[n] && v[n] != ';' && v[n] != ' ' && v[n] != '\t' && n + 1 < cap)
                    n++;
            }
            memcpy(out, v, n);
            out[n] = 0;
            return n > 0;
        }
    }
    return 0;
}


static void an_rfc3339_now(char *out, size_t n)
{
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}


void h_anthropic_files_upload(req_t *rq, resp_t *rs)
{
    char boundary[256], marker[288];
    const char *body = rq->body;
    size_t blen = rq->body_len;
    size_t mlen;
    const char *p;
    const char *file_data = NULL;
    size_t file_len = 0;
    char filename[256], mime[128];
    int have_file = 0;

    filename[0] = mime[0] = 0;
    if (!body || !an_boundary(rq->content_type, boundary, sizeof boundary)) {
        an_error(rs, 400, "invalid_request_error", "multipart/form-data boundary 缺失");
        return;
    }
    snprintf(marker, sizeof marker, "--%s", boundary);
    mlen = strlen(marker);

    p = an_find(body, blen, marker, mlen);
    while (p) {
        const char *after = p + mlen;
        size_t rest = (size_t)(body + blen - after);
        const char *hdrs, *hdr_end, *data, *next;
        size_t hdr_len;
        char *hdr_copy;
        int is_file = 0;
        char name[64] = "";

        if (rest >= 2 && after[0] == '-' && after[1] == '-')
            break;                       /* 结束边界 */
        if (rest >= 2 && after[0] == '\r' && after[1] == '\n') {
            after += 2;
            rest -= 2;
        } else if (rest >= 1 && after[0] == '\n') {
            after += 1;
            rest -= 1;
        }

        hdrs = after;
        hdr_end = an_find(after, rest, "\r\n\r\n", 4);
        if (hdr_end) {
            hdr_len = (size_t)(hdr_end - hdrs);
            data = hdr_end + 4;
        } else {
            hdr_end = an_find(after, rest, "\n\n", 2);
            if (!hdr_end)
                break;
            hdr_len = (size_t)(hdr_end - hdrs);
            data = hdr_end + 2;
        }

        hdr_copy = xmalloc(hdr_len + 1);
        memcpy(hdr_copy, hdrs, hdr_len);
        hdr_copy[hdr_len] = 0;
        {
            size_t i = 0;
            while (i < hdr_len) {
                size_t start = i, end;
                while (i < hdr_len && hdr_copy[i] != '\n')
                    i++;
                end = (i > start && hdr_copy[i - 1] == '\r') ? i - 1 : i;
                if (i < hdr_len)
                    i++;
                if (end == start)
                    continue;
                if (an_starts_ci(hdr_copy + start, end - start, "content-disposition")) {
                    const char *colon = memchr(hdr_copy + start, ':', end - start);
                    if (colon) {
                        size_t off = (size_t)(colon - hdr_copy) + 1;
                        an_param(hdr_copy + off, end - off, "name", name, sizeof name);
                        an_param(hdr_copy + off, end - off, "filename", filename,
                                 sizeof filename);
                    }
                } else if (an_starts_ci(hdr_copy + start, end - start, "content-type")) {
                    const char *colon = memchr(hdr_copy + start, ':', end - start);
                    if (colon) {
                        const char *v = colon + 1;
                        const char *vend = hdr_copy + end;
                        size_t n;
                        while (v < vend && (*v == ' ' || *v == '\t'))
                            v++;
                        n = (size_t)(vend - v);
                        if (n > sizeof mime - 1)
                            n = sizeof mime - 1;
                        memcpy(mime, v, n);
                        mime[n] = 0;
                    }
                }
            }
        }
        free(hdr_copy);

        if (strcmp(name, "file") == 0)
            is_file = 1;

        /* 找 data 之后的下一个 "\r\n--boundary" */
        {
            const char *scan = data;
            next = NULL;
            size_t left = (size_t)(body + blen - data);
            for (;;) {
                const char *cand = an_find(scan, left, "\r\n--", 4);
                if (!cand)
                    break;
                if ((size_t)(body + blen - (cand + 2)) >= mlen &&
                    memcmp(cand + 2, marker, mlen) == 0) {
                    next = cand;
                    break;
                }
                left -= (size_t)(cand + 4 - scan);
                scan = cand + 4;
            }
            if (!next)
                next = body + blen;
        }

        if (is_file && !have_file) {
            file_data = data;
            file_len = (size_t)(next - data);
            have_file = 1;
        }
        p = next < body + blen ? next + 2 : NULL;
    }

    if (!have_file) {
        an_error(rs, 400, "invalid_request_error", "缺少 file 字段");
        return;
    }
    {
        char *id = NULL;
        char path[512];
        FILE *f;
        char created[64];
        jv *file;

        an_mkdir(AN_FILES_DIR);
        {
            char *hex = uuid4_hex();
            id = xmalloc(strlen(hex) + 6);
            sprintf(id, "file_%s", hex);
            free(hex);
        }
        an_meta_path(path, sizeof path, id, ".bin");
        f = fopen(path, "wb");
        if (!f) {
            an_error(rs, 500, "api_error", "附件保存失败");
            free(id);
            return;
        }
        if (file_len)
            fwrite(file_data, 1, file_len, f);
        fclose(f);

        an_rfc3339_now(created, sizeof created);
        file = jv_obj();
        jv_obj_set_str(file, "id", id);
        jv_obj_set_str(file, "type", "file");
        jv_obj_set_int(file, "size_bytes", (long long)file_len);
        jv_obj_set_str(file, "created_at", created);
        jv_obj_set_str(file, "filename", *filename ? filename : "upload.bin");
        jv_obj_set_str(file, "mime_type",
                       *mime ? mime : "application/octet-stream");

        an_meta_path(path, sizeof path, id, ".json");
        f = fopen(path, "wb");
        if (f) {
            sb_t b;
            sb_init(&b);
            jv_dump(&b, file);
            if (b.len)
                fwrite(b.p, 1, b.len, f);
            fclose(f);
            sb_free(&b);
        }
        mock_log("[anthropic] file upload id=%s size=%lu name=%s",
                 id, (unsigned long)file_len, *filename ? filename : "-");
        resp_take_json(rs, file);
        free(id);
    }
}


void h_anthropic_file_delete(req_t *rq, resp_t *rs)
{
    const char *id = rq->path + strlen("/anthropic/v1/files/");
    char path[512];

    if (!an_id_ok(id)) {
        an_error(rs, 400, "invalid_request_error", "非法的 file_id");
        return;
    }
    an_meta_path(path, sizeof path, id, ".bin");
    remove(path);
    an_meta_path(path, sizeof path, id, ".json");
    remove(path);
    {
        jv *root = jv_obj();
        jv_obj_set_str(root, "id", id);
        jv_obj_set_str(root, "type", "file");
        jv_obj_set_bool(root, "deleted", 1);
        resp_take_json(rs, root);
    }
}


/* /models 与 /v1/models 共用同一个模型库处理器 */
void h_models_alias(req_t *rq, resp_t *rs)
{
    const char *save = rq->path;

    rq->path = "/v1/models";
    handle_models(rq, rs);
    rq->path = save;
}


void anthropic_dispatch(req_t *rq, resp_t *rs)
{
    const char *p = rq->path;
    const char *m = rq->method;

    if (strcmp(p, "/anthropic/v1/messages") == 0 && strcmp(m, "POST") == 0) {
        h_anthropic_messages(rq, rs);
        return;
    }
    if (strcmp(p, "/anthropic/v1/files") == 0 && strcmp(m, "POST") == 0) {
        h_anthropic_files_upload(rq, rs);
        return;
    }
    if (strncmp(p, "/anthropic/v1/files/", 20) == 0 && strcmp(m, "DELETE") == 0) {
        h_anthropic_file_delete(rq, rs);
        return;
    }
    an_error(rs, 404, "not_found_error", "unknown anthropic endpoint");
}
