/* generated: 顶层全局变量只定义一份 */
#include "common.h"

const char *g_host = "127.0.0.1";

int         g_port = 8899;

char        g_wwwroot[1024] = "/wwwroot";

char        g_db_path[1024] = "mock.db";

model_store_t *g_models;             /* 模型库：与会话库同一个 SQLite 文件 */

pthread_mutex_t g_model_lock = PTHREAD_MUTEX_INITIALIZER;

char        g_cache_dir[1300];

char        g_cdn_base[512] = "https://fe-static.deepseek.com/chat/";

int         g_offline = 0;

int         g_no_cache = 0;

int         g_no_rewrite = 0;

int         g_body_log_limit = 2048;

double      g_stream_delay = 1.0;

double      g_think_secs = 12.0;

int         g_clear_cache = 0;

int         g_reset_db = 0;

#if defined(HAVE_AGENT) && !defined(_WIN32)
char          *g_agent_url;

char          *g_agent_key;

char          *g_agent_model;

int            g_agent_enabled;

long           g_agent_max_tools = 2200;  /* AGENT_MAX_TOOL_CALLS：单轮工具调用次数上限 */

pthread_mutex_t g_agent_lock = PTHREAD_MUTEX_INITIALIZER; /* 排队：同一时刻只跑一个 agent 回合 */

long long      g_agent_task_seq;

#endif
pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

pthread_mutex_t g_rng_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t        g_rng_state;

const uint64_t POW_RC[24] = {
    0x0000000000000001ull, 0x0000000000008082ull, 0x800000000000808Aull,
    0x8000000080008000ull, 0x000000000000808Bull, 0x0000000080000001ull,
    0x8000000080008081ull, 0x8000000000008009ull, 0x000000000000008Aull,
    0x0000000000000088ull, 0x0000000080008009ull, 0x000000008000000Aull,
    0x000000008000808Bull, 0x800000000000008Bull, 0x8000000000008089ull,
    0x8000000000008003ull, 0x8000000000008002ull, 0x8000000000000080ull,
    0x000000000000800Aull, 0x800000008000000Aull, 0x8000000080008081ull,
    0x8000000000008080ull, 0x0000000080000001ull, 0x8000000080008008ull
};

const int POW_ROT[5][5] = {
    { 0, 36,  3, 41, 18 },
    { 1, 44, 10, 45,  2 },
    { 62, 6, 43, 15, 61 },
    { 28, 55, 25, 21, 56 },
    { 27, 20, 39,  8, 14 }
};

const char *const SEARCH_SITES[4][2] = {
    { "示例百科", "https://example.com/wiki/" },
    { "示例文档", "https://example.com/docs/" },
    { "示例博客", "https://example.com/blog/" },
    { "示例论坛", "https://example.com/forum/" },
};

const char *const REPLY_INTROS[3] = {
    ("先说结论：这是 **mock 服务器** 流式生成的示例回复，用来验证 Markdown 渲染、"
     "搜索卡片与引用角标。"),
    "换个说法再来一次：以下内容由 **本地 mock** 现场拼出来，不经过任何真实后端。",
    "第 {n} 次生成：同一套脚本、不同的开场白，用来确认 regenerate 真的换了内容。",
};

#if defined(HAVE_CURL)
char *g_real_thinking = NULL;

int  g_real_used = 0;   /* 本次 plan_build 是否成功走了真 API */

#endif
const char *DB_SCHEMA =
    "CREATE TABLE IF NOT EXISTS chat_session (\n"
    "    id          TEXT PRIMARY KEY,\n"
    "    title       TEXT    NOT NULL,\n"
    "    title_type  TEXT    NOT NULL DEFAULT 'BLANK',\n"
    "    model_type  TEXT    NOT NULL DEFAULT 'deepseek_chat',\n"
    "    current_model TEXT  NOT NULL DEFAULT '',\n"
    "    pinned      INTEGER NOT NULL DEFAULT 0,\n"
    "    inserted_at REAL    NOT NULL,\n"
    "    updated_at  REAL    NOT NULL,\n"
    "    version     INTEGER NOT NULL DEFAULT 0\n"
    ");\n"
    "CREATE TABLE IF NOT EXISTS chat_message (\n"
    "    message_id  TEXT PRIMARY KEY,\n"
    "    session_id  TEXT NOT NULL REFERENCES chat_session(id) ON DELETE CASCADE,\n"
    "    parent_id   TEXT,\n"
    "    role        TEXT NOT NULL,\n"
    "    status      TEXT NOT NULL,\n"
    "    inserted_at REAL    NOT NULL,\n"
    "    payload     TEXT NOT NULL,\n"
    "    cursor      INTEGER NOT NULL DEFAULT 0,\n"
    "    plan        TEXT\n"
    ");\n"
    "CREATE INDEX IF NOT EXISTS idx_msg_session ON chat_message(session_id, inserted_at);\n"
    "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);\n";

sqlite3          *g_db;

pthread_mutex_t   g_db_lock = PTHREAD_MUTEX_INITIALIZER;

pthread_mutex_t   g_state_lock = PTHREAD_MUTEX_INITIALIZER;

char              g_mock_token[64];

int               g_training_allowed = 1;

jv               *g_tts_voices;        /* 启动时 parse 一次，只读 */

jv               *g_search_providers;

export_state_t g_export = { 0.0, "NONE" };

const char *SEARCH_PROVIDERS_JSON =
    "["
    "{\"provider_id\":\"dhb\","
    "\"brand_icon\":\"/api/https://cdn.deepseek.com/search-providers/dhb.svg\","
    "\"brand_name\":\"电话邦\",\"inline_display\":\"icon_text\",\"priority\":0,"
    "\"citation_dedupe_scope\":\"message\"},"
    "{\"provider_id\":\"zhihu\","
    "\"brand_icon\":\"/api/https://cdn.deepseek.com/search-providers/zhihu.png\","
    "\"brand_name\":\"知乎\",\"inline_display\":\"icon_text\",\"priority\":1,"
    "\"citation_dedupe_scope\":\"message\"},"
    "{\"provider_id\":\"ths\","
    "\"brand_icon\":\"/api/https://cdn.deepseek.com/search-providers/tonghuashun.png\","
    "\"brand_name\":\"同花顺\",\"inline_display\":\"icon_text\","
    "\"summary_display\":\"icon_text\",\"priority\":2,"
    "\"citation_dedupe_scope\":\"message\"}"
    "]";

const char *TTS_VOICES_JSON =
    "["
    "{\"voice_id\":\"mira\","
    "\"name_i18n\":{\"zh\":\"贝壳\",\"en\":\"Mira\"},"
    "\"description_i18n\":{\"zh\":\"百变活泼\",\"en\":\"Versatile & Playful\"},"
    "\"gender\":\"female\",\"languages\":[\"zh\",\"en\"],\"demo_urls\":{},"
    "\"color_palette\":{\"c1\":\"#E9F7FF\",\"c2\":\"#A1D0F5\",\"c3\":\"#698FD5\"},"
    "\"is_default\":true},"
    "{\"voice_id\":\"echo\","
    "\"name_i18n\":{\"zh\":\"白浪\",\"en\":\"Echo\"},"
    "\"description_i18n\":{\"zh\":\"明朗坚定\",\"en\":\"Clear & Steady\"},"
    "\"gender\":\"male\",\"languages\":[\"zh\",\"en\"],\"demo_urls\":{},"
    "\"color_palette\":{\"c1\":\"#E8F5E9\",\"c2\":\"#A5D6A7\",\"c3\":\"#4C9A5B\"},"
    "\"is_default\":false},"
    "{\"voice_id\":\"stella\","
    "\"name_i18n\":{\"zh\":\"海星\",\"en\":\"Stella\"},"
    "\"description_i18n\":{\"zh\":\"俏皮甜美\",\"en\":\"Sweet & Playful\"},"
    "\"gender\":\"female\",\"languages\":[\"zh\",\"en\"],\"demo_urls\":{},"
    "\"color_palette\":{\"c1\":\"#FFF3E0\",\"c2\":\"#FFE19E\",\"c3\":\"#F7C15E\"},"
    "\"is_default\":false},"
    "{\"voice_id\":\"tide\","
    "\"name_i18n\":{\"zh\":\"暗潮\",\"en\":\"Tide\"},"
    "\"description_i18n\":{\"zh\":\"低沉浑厚\",\"en\":\"Deep & Calm\"},"
    "\"gender\":\"male\",\"languages\":[\"zh\",\"en\"],\"demo_urls\":{},"
    "\"color_palette\":{\"c1\":\"#ECEFF1\",\"c2\":\"#B0BEC5\",\"c3\":\"#546E7A\"},"
    "\"is_default\":false}"
    "]";

stop_cell_t *g_active;

#if defined(HAVE_AGENT) && !defined(_WIN32)
const char *AGENT_SYSTEM_PROMPT =
    "You are an agent inside an isolated Linux VM. Use the shell tool to run commands. "
    "Keep commands bounded: use head/tail/grep and redirect big output to a file "
    "(raw output is truncated to 6000 characters before you see it). "
    "A command running more than 30 seconds is moved to a background task: you get a "
    "task id, a pid and an output path instead of waiting; the process keeps running, so "
    "inspect the output later or stop it with kill. "
    "Every result carries a task_ref like $ref:task-1796945539-2; to run the exact same "
    "command again, pass that $ref string as the command argument instead of repeating it. "
    "Results for commands that took 10 seconds or longer also include the output rate trace "
    "(speed_samples, one sample per speed_step seconds, default 1) so you can tell a "
    "slow-but-progressing command from a stuck one; pass report_speed=true to get the same "
    "samples for shorter commands, and speed_step=3|6|10 to sample long runs less densely. "
    "To inspect a finished task's trace without re-running it, pass command=$ref:task-<id> "
    "with speed_only=true (add speed_step to get a coarser view; stored samples are "
    "resampled down when possible). "
    "When a command did not run to completion the result says why, in one line: "
    "Interrupted reason=ESCKey|StopButton|SysUpdate|SysCloseNormal means someone stopped it "
    "(user pressed ESC, pressed stop, or the system was upgrading/shutting down), while "
    "TimedOut reason=SysKillProc|SysKillProcTree means it was killed for time (SysKillProc "
    "only the main process, SysKillProcTree the whole process tree). Do not confuse those "
    "with a command that failed on its own, which shows a non-zero exit_code instead. "
    "After running the commands you need, answer the user briefly.";

agent_cmd_t *g_agent_tasks;

#endif
const route_t ROUTES[] = {
    { "/api/v0/client/settings",             h_client_settings },
    { "/api/v0/client/settings/report",      h_settings_report },
    { "/api/v0/client/span",                 h_client_span },
    { "/api/v0/telemetry",                   h_telemetry },
    { "/api/v0/users",                       h_users },
    { "/api/v0/chat_session/fetch_page",     h_fetch_page },
    { "/api/v0/chat_session/create",         h_session_create },
    { "/api/v0/chat_session/delete",         h_session_delete },
    { "/api/v0/chat_session/delete_all",     h_session_delete_all },
    { "/api/v0/chat_session/update_title",   h_update_title },
    { "/api/v0/chat_session/batch_update_pinned", h_batch_update_pinned },
    { "/api/v0/chat/history_messages",       h_history_messages },
    { "/api/v0/chat/create_pow_challenge",   h_create_pow_challenge },
    { "/api/v0/chat/completion",             h_completion },
    { "/api/v0/chat/continue",               h_continue },
    { "/api/v0/chat/resume_stream",          h_continue },
    { "/api/v0/chat/regenerate",             h_regenerate },
    { "/api/v0/chat/edit_message",           h_edit_message },
    { "/api/v0/chat/stop_stream",            h_stop_stream },
    { "/api/v0/chat/task_status",            h_task_status },
    { "/api/v0/chat/message_feedback",       h_message_feedback },
    { "/api/v0/chat/tts/voices",             h_tts_voices },
    { "/api/v0/export_all",                  h_export_all },
    { "/api/v0/download_export_history",     h_download_export },
};

const mime_ent_t MIME_TABLE[] = {
    { ".html",  "text/html; charset=utf-8" },
    { ".css",   "text/css; charset=utf-8" },
    { ".js",    "application/javascript; charset=utf-8" },
    { ".mjs",   "application/javascript; charset=utf-8" },
    { ".下载",  "application/javascript; charset=utf-8" },
    { ".json",  "application/json; charset=utf-8" },
    { ".map",   "application/json; charset=utf-8" },
    { ".svg",   "image/svg+xml" },
    { ".png",   "image/png" },
    { ".jpg",   "image/jpeg" },
    { ".jpeg",  "image/jpeg" },
    { ".webp",  "image/webp" },
    { ".gif",   "image/gif" },
    { ".avif",  "image/avif" },
    { ".ico",   "image/x-icon" },
    { ".woff",  "font/woff" },
    { ".woff2", "font/woff2" },
    { ".ttf",   "font/ttf" },
    { ".otf",   "font/otf" },
    { ".wasm",  "application/wasm" },
    { ".txt",   "text/plain; charset=utf-8" },
    { ".xml",   "text/xml; charset=utf-8" },
    { ".mp3",   "audio/mpeg" },
    { ".wav",   "audio/wav" },
    { ".m4a",   "audio/mp4" },
    { ".mp4",   "video/mp4" },
    { ".webm",  "video/webm" },
    { ".pdf",   "application/pdf" },
    { ".zip",   "application/zip" },
};

const char *const ASSET_EXTS[] = {
    "html", "htm", "css", "js", "mjs", "cjs", "wasm", "json", "map",
    "png", "jpg", "jpeg", "gif", "webp", "avif", "svg", "ico", "bmp",
    "woff", "woff2", "ttf", "otf", "eot",
    "mp3", "wav", "ogg", "m4a", "mp4", "webm", "pdf", "txt", "xml", "bin",
};

const char *const STATIC_HOSTS[] = {
    "fe-static.deepseek.com", "static.deepseek.com", "cdn.deepseek.com",
};

char          g_miss_logged[64][256];

int           g_miss_logged_n;

pthread_mutex_t g_miss_lock = PTHREAD_MUTEX_INITIALIZER;

long g_sse_bytes;   /* 累计下发的 SSE 字节数（诊断用） */

pthread_mutex_t g_conn_lock = PTHREAD_MUTEX_INITIALIZER;

int             g_conn_count;

