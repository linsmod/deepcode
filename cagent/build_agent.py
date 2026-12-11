#!/usr/bin/env python3
"""编译 cagent 的 riscv64-linux-musl 版本。

依赖：
  - zig（PATH / ZIG / WinGet 包目录）
  - adam 源码：浅克隆并缓存到 <TEMP>/agent-build/adam，首次构建需要网络
  - sqlite：直接用仓库里的 cagent/sqlite3.c，不走网络

adam 上游在 ADAM_NO_CURL 路径上留了 http_fn 的 TODO 占位，这里用
cagent/adam-http-fn.inc 精确替换，并额外打两个补丁：
  - tool_calls[].function.arguments 反转义（否则工具拿不到 command）
  - reasoning_content 透传（DeepSeek thinking 模式带 tools 时必须回传）

用法:
    python cagent/build_agent.py
产物:
    cagent/_build/cagent-rv64
"""
import os
import pathlib
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
WORK = pathlib.Path(os.environ.get("TEMP", "/tmp")) / "agent-build"
ADAM = "https://github.com/sqliteai/adam"

ADAM_GATES = ["ADAM_NO_CURL", "ADAM_NO_LOCAL", "ADAM_NO_VOICE",
              "ADAM_NO_PTHREADS", "ADAM_NO_SQLITE"]
# adam 参与编译的源文件（.m 与 main.c 除外；各文件内容由特性门裁剪）
ADAM_SRCS = ["arena", "adam", "adam_json", "adam_http", "adam_stream",
             "adam_voice", "adam_audio", "adam_session", "adam_local",
             "adam_stt_local", "adam_memory", "adam_evolve", "adam_research",
             "adam_tools", "adam_cache", "adam_net_curl"]

SOURCES = [
    "globals.c", "util.c", "jdom.c", "hash.c", "planner.c", "realapi.c",
    "store.c", "reqresp.c", "view.c", "archive.c", "stream.c", "agent.c",
    "api.c", "api_models.c", "anthropic.c", "static.c", "sse.c", "http.c",
    "main.c", "model.c", "sqlite3.c",
]

PATCH_MARK = "cmock:adam-http-fn v2"
REASON_MARK = "cmock:reasoning v1"


# ---------------------------------------------------------------- zig
def find_zig():
    """找能跑 `zig version` 的 zig（WinGet Links 可能是坏重解析点）。"""
    cands = []
    if os.environ.get("ZIG"):
        cands.append(os.environ["ZIG"])
    w = shutil.which("zig")
    if w:
        cands.append(w)
    pkgs = pathlib.Path(os.environ.get("LOCALAPPDATA", "")) / "Microsoft" / "WinGet" / "Packages"
    if pkgs.is_dir():
        cands += sorted(str(p) for p in pkgs.glob("zig.zig_*/zig-*/zig.exe"))
    for c in cands:
        try:
            r = subprocess.run([c, "version"], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=30)
        except OSError:
            continue
        if r.returncode == 0:
            return c
    raise SystemExit("[cagent] 找不到可用的 zig（设 ZIG=<zig.exe 路径>）")


# ---------------------------------------------------------------- adam 补丁
def _rm_retry(path, retries=5):
    """Windows 上 .git pack 文件句柄释放有延迟，删除带重试。"""
    for _ in range(retries):
        try:
            shutil.rmtree(path)
            return
        except PermissionError:
            time.sleep(1)
    shutil.rmtree(path)


def _patch_adam_reasoning(d):
    """DeepSeek thinking 模式：带 tools 的轮次必须把 reasoning_content 原样回传，
    否则后续请求可能被拒（400）。adam 目前把 reasoning 整个丢了，这里补四件事：
      1. adam_message_t / adam_llm_response_t 各加一个 reasoning_content；
      2. 响应解析里取 reasoning_content；
      3. 工具轮把 assistant 消息的 reasoning 存进 history；
      4. 请求序列化时带上 reasoning_content。
    返回 True 表示这次真的改了（调用方据此让 .o 全部重编）。"""
    ah = d / "src" / "adam.h"
    ac = d / "src" / "adam.c"
    aj = d / "src" / "adam_json.c"

    hs = ah.read_text(encoding="utf-8")
    if REASON_MARK in hs:
        return False

    edits_h = [
        (
            "    // For ROLE_TOOL: which tool call this result belongs to\n"
            "    char                *tool_call_id;      // malloc'd (or NULL)\n",
            "    // %s: DeepSeek thinking 模式下必须跟 tool_calls 一起回传\n"
            "    char                *reasoning_content; // malloc'd (or NULL)\n"
            "\n"
            "    // For ROLE_TOOL: which tool call this result belongs to\n"
            "    char                *tool_call_id;      // malloc'd (or NULL)\n" % REASON_MARK,
        ),
        (
            "    const char          *content;           // assistant text (NULL if tool_calls only)\n",
            "    const char          *content;           // assistant text (NULL if tool_calls only)\n"
            "    const char          *reasoning_content; // thinking mode (arena-owned, or NULL)\n",
        ),
    ]
    for old, new in edits_h:
        if old not in hs:
            raise SystemExit("[cagent] adam.h 锚点缺失: " + old.strip()[:40])
        hs = hs.replace(old, new)
    ah.write_text(hs, encoding="utf-8", newline="\n")

    cs = ac.read_text(encoding="utf-8")
    edits_c = [
        (
            "static void adam_message_free(adam_message_t *m) {\n"
            "    if (!m) return;\n"
            "    free(m->content);\n",
            "static void adam_message_free(adam_message_t *m) {\n"
            "    if (!m) return;\n"
            "    free(m->content);\n"
            "    free(m->reasoning_content);\n",
        ),
        (
            "        dst->content_len = src->content_len;\n",
            "        dst->content_len = src->content_len;\n"
            "        dst->reasoning_content = src->reasoning_content\n"
            "            ? strdup(src->reasoning_content) : NULL;\n"
            "        if (src->reasoning_content && !dst->reasoning_content) goto fail;\n",
        ),
        (
            "        adam_history_append_assistant(history, resp.content ? resp.content : \"\",\n"
            "                                      resp.tool_calls, resp.tool_call_count);\n",
            "        adam_history_append_assistant(history, resp.content ? resp.content : \"\",\n"
            "                                      resp.tool_calls, resp.tool_call_count);\n"
            "        if (resp.reasoning_content && *resp.reasoning_content &&\n"
            "            history->count > 0) {\n"
            "            adam_message_t *lastm = &history->items[history->count - 1];\n"
            "            free(lastm->reasoning_content);\n"
            "            lastm->reasoning_content = strdup(resp.reasoning_content);\n"
            "        }\n",
        ),
    ]
    for old, new in edits_c:
        if old not in cs:
            raise SystemExit("[cagent] adam.c 锚点缺失: " + old.strip()[:40])
        cs = cs.replace(old, new)
    ac.write_text(cs, encoding="utf-8", newline="\n")

    js = aj.read_text(encoding="utf-8")
    edits_j = [
        (
            "                        if (tok_eq(json, &tokens[m], \"content\")) {\n"
            "                            if (tokens[m+1].type == JSMN_STRING) {\n"
            "                                resp.content = tok_str_unesc(arena, json, &tokens[m+1]);\n"
            "                            }\n"
            "                            m += 2;\n"
            "                        } else if (tok_eq(json, &tokens[m], \"tool_calls\") && tokens[m+1].type == JSMN_ARRAY) {\n",
            "                        if (tok_eq(json, &tokens[m], \"content\")) {\n"
            "                            if (tokens[m+1].type == JSMN_STRING) {\n"
            "                                resp.content = tok_str_unesc(arena, json, &tokens[m+1]);\n"
            "                            }\n"
            "                            m += 2;\n"
            "                        } else if (tok_eq(json, &tokens[m], \"reasoning_content\")) {\n"
            "                            if (tokens[m+1].type == JSMN_STRING)\n"
            "                                resp.reasoning_content = tok_str_unesc(arena, json, &tokens[m+1]);\n"
            "                            m += 2;\n"
            "                        } else if (tok_eq(json, &tokens[m], \"tool_calls\") && tokens[m+1].type == JSMN_ARRAY) {\n",
        ),
        (
            "                abuf_str(b, \"}}\");\n"
            "            }\n"
            "            abuf_str(b, \"]}\");\n"
            "        } else if (msgs[i].role == ADAM_ROLE_USER && msgs[i].attachment_count > 0) {\n",
            "                abuf_str(b, \"}}\");\n"
            "            }\n"
            "            abuf_str(b, \"]\");\n"
            "            if (msgs[i].reasoning_content && *msgs[i].reasoning_content) {\n"
            "                abuf_str(b, \",\\\"reasoning_content\\\":\");\n"
            "                abuf_json_cstr(b, msgs[i].reasoning_content);\n"
            "            }\n"
            "            abuf_str(b, \"}\");\n"
            "        } else if (msgs[i].role == ADAM_ROLE_USER && msgs[i].attachment_count > 0) {\n",
        ),
    ]
    for old, new in edits_j:
        if old not in js:
            raise SystemExit("[cagent] adam_json.c 锚点缺失: " + old.strip()[:40])
        js = js.replace(old, new)
    aj.write_text(js, encoding="utf-8", newline="\n")

    print("[cagent] adam reasoning_content patch applied")
    return True


def _invalidate_adam_objs():
    for o in WORK.glob("adam-*.o"):
        try:
            o.unlink()
        except OSError:
            pass


def _patch_adam_json(aj):
    """OpenAI 响应的 tool_calls[].function.arguments 是 JSON **字符串**，
    上游用 tok_str()（原样拷贝，保留 \\" 转义）而不是 tok_str_unesc()，于是
    反转给模型的历史里 arguments 变成 `{\\\"command\\\":...}`，模型照猫画虎
    再包一层 {"arguments":"..."}，工具永远拿不到 command。这里改成反转义。"""
    s = aj.read_text(encoding="utf-8")
    if "tc_args = tok_str_unesc(" in s:
        return
    old = "tc_args = tok_str(arena, json, &tokens[v+1]);"
    if old not in s:
        raise SystemExit("[cagent] adam_json.c 里找不到 arguments 解析锚点，上游可能已更新")
    s = s.replace(old, "tc_args = tok_str_unesc(arena, json, &tokens[v+1]);")
    aj.write_text(s, encoding="utf-8", newline="\n")
    print("[cagent] adam_json arguments unescape patch applied")


def _patch_adam(ac):
    """在 adam.c 上应用 http_fn 实现（幂等：已 patch 则跳过）。

    锚点替换会把上游 TODO 分支（含它自己的 `}`）整段吃掉，所以补丁体之后
    必须补回 `if (s->http_fn) {` 的闭括号，否则 dispatch_llm 少一层 `}`，
    后面所有函数都会报 "function definition is not allowed here"。
    """
    s = ac.read_text(encoding="utf-8")
    if PATCH_MARK in s:
        return
    todo_block = (
        "    if (s->http_fn) {\n"
        "        // TODO: build request JSON, call http_fn, parse response\n"
        "        return (adam_llm_response_t){\n"
        "            .error = ADAM_ERR_PROVIDER,\n"
        "            .error_msg = arena_strdup(arena, \"http_fn not yet implemented\"),\n"
        "        };\n"
        "    }\n"
    )
    if todo_block not in s:
        # 旧脚本留下的半截补丁（无标记、无锚点）：从 git 还原 pristine 再打。
        print("[cagent] adam.c 处于旧补丁状态，git restore 后重打")
        subprocess.run(["git", "-C", str(ac.parent.parent), "checkout", "--",
                        "src/adam.c"], check=True)
        s = ac.read_text(encoding="utf-8")
        if todo_block not in s:
            raise SystemExit("[cagent] adam.c 里找不到 http_fn TODO 锚点，上游可能已更新")
    body = (HERE / "adam-http-fn.inc").read_text(encoding="utf-8").rstrip("\n") + "\n"
    s = s.replace(todo_block,
                  "    // %s\n    if (s->http_fn) {\n" % PATCH_MARK + body + "    }\n")
    s = s.replace('#include "adam_net.h"\n',
                  '#include "adam_net.h"\n#include "adam_json.h"\n')
    ac.write_text(s, encoding="utf-8", newline="\n")
    print("[cagent] adam http_fn patch applied")


def _is_git_repo(d):
    """`.git` 目录存在不代表可用：旧脚本删 pack 文件半途失败会留下残缺 .git。"""
    if not (d / ".git").exists():
        return False
    r = subprocess.run(["git", "-C", str(d), "rev-parse", "--git-dir"],
                       capture_output=True, text=True)
    return r.returncode == 0


STREAM_MARK = "cmock:http-stream v1"
REASON_STREAM_MARK = "cmock:reasoning-stream v1"


def _patch_adam_streaming(d):
    """给 adam 接一条真正的 SSE 传输，让模型边生成边把正文/思考交给嵌入方。

    - adam.h: settings 增加 http_stream_fn/http_stream_ctx 与 on_reasoning；
    - adam.c: dispatch 优先走 adam_llm_call_http_stream；ADAM_NO_CURL 下
      adam_net_post_streaming 转调嵌入方的 http_stream_fn（失败自动回退阻塞）；
    - adam_stream.c: 累积 reasoning_content 并实时转发，结束时写回 resp。

    返回 True 表示这次改过文件（调用方据此让 .o 全部重编）。
    """
    changed = False
    ah = d / "src" / "adam.h"
    ac = d / "src" / "adam.c"
    ast = d / "src" / "adam_stream.c"

    hs = ah.read_text(encoding="utf-8")
    if STREAM_MARK not in hs:
        anchor = ("typedef void (*adam_stream_fn)(void *ctx, const char *chunk, size_t len,\n"
                  "                               int is_done);\n")
        if anchor not in hs:
            raise SystemExit("[cagent] adam.h 流式回调锚点缺失")
        hs = hs.replace(anchor, anchor + (
            "\n// %s: 嵌入方提供的 SSE 传输（无 libcurl 构建使用）\n"
            "typedef int (*adam_http_stream_fn)(void *ctx,\n"
            "                                   const char *url, const char *method,\n"
            "                                   const char *auth_header,\n"
            "                                   const char *body, size_t body_len,\n"
            "                                   int (*on_chunk)(void *, const uint8_t *, size_t),\n"
            "                                   void *chunk_ctx, long *http_code);\n") % STREAM_MARK)
        settings_anchor = ("    adam_stream_fn       on_stream;          // default: NULL (blocking mode)\n"
                           "    void                *stream_ctx;         // default: NULL\n")
        if settings_anchor not in hs:
            raise SystemExit("[cagent] adam.h settings 流式字段锚点缺失")
        hs = hs.replace(settings_anchor, settings_anchor + (
            "\n    // %s\n"
            "    adam_http_stream_fn  http_stream_fn;     // embedder SSE transport\n"
            "    void                *http_stream_ctx;\n"
            "    adam_stream_fn       on_reasoning;       // thinking deltas (may be NULL)\n") % STREAM_MARK)
        ah.write_text(hs, encoding="utf-8", newline="\n")
        changed = True

    cs = ac.read_text(encoding="utf-8")
    if STREAM_MARK not in cs:
        dispatch_anchor = "    if (s->http_fn) {\n"
        if dispatch_anchor not in cs:
            raise SystemExit("[cagent] adam.c dispatch 流式锚点缺失")
        cs = cs.replace(dispatch_anchor, (
            "    // %s: 嵌入方提供 SSE 传输时优先真流式（Anthropic 格式保持阻塞路径）\n"
            "    if (s->http_stream_fn && s->on_stream && s->api_format != ADAM_API_ANTHROPIC) {\n"
            "        adam_llm_response_t sresp = adam_llm_call_http_stream(\n"
            "            arena, s, msgs, msg_count, s->tools, s->tool_count);\n"
            "        if (sresp.error == ADAM_OK) return sresp;\n"
            "    }\n" % STREAM_MARK) + dispatch_anchor, 1)
        stub = (
            "adam_net_response_t adam_net_post_streaming(\n"
            "    adam_settings_t *s, const char *url, const char *auth_header,\n"
            "    const char *body, const char **extra_headers,\n"
            "    adam_net_stream_fn on_chunk, void *stream_ctx, int handle_id\n"
            ") {\n"
            "    UNUSED_PARAM(s); UNUSED_PARAM(url); UNUSED_PARAM(auth_header);\n"
            "    UNUSED_PARAM(body); UNUSED_PARAM(extra_headers);\n"
            "    UNUSED_PARAM(on_chunk); UNUSED_PARAM(stream_ctx);\n"
            "    UNUSED_PARAM(handle_id);\n"
            "    return (adam_net_response_t){ .error = ADAM_ERR_CURL };\n"
            "}\n"
        )
        if stub not in cs:
            raise SystemExit("[cagent] adam.c streaming 桩锚点缺失")
        repl = (
            "adam_net_response_t adam_net_post_streaming(\n"
            "    adam_settings_t *s, const char *url, const char *auth_header,\n"
            "    const char *body, const char **extra_headers,\n"
            "    adam_net_stream_fn on_chunk, void *stream_ctx, int handle_id\n"
            ") {\n"
            "    // %s: 交给嵌入方（cagent）用 curl -N 边收边喂 on_chunk\n"
            "    if (s && s->http_stream_fn) {\n"
            "        adam_net_response_t r = {0};\n"
            "        long code = 0;\n"
            "        int rc = s->http_stream_fn(s->http_stream_ctx, url, \"POST\", auth_header,\n"
            "                                   body, body ? strlen(body) : 0,\n"
            "                                   on_chunk, stream_ctx, &code);\n"
            "        r.http_code = code;\n"
            "        r.error = (rc == 0) ? ADAM_OK : ADAM_ERR_PROVIDER;\n"
            "        UNUSED_PARAM(extra_headers); UNUSED_PARAM(handle_id);\n"
            "        return r;\n"
            "    }\n"
            "    UNUSED_PARAM(s); UNUSED_PARAM(url); UNUSED_PARAM(auth_header);\n"
            "    UNUSED_PARAM(body); UNUSED_PARAM(extra_headers);\n"
            "    UNUSED_PARAM(on_chunk); UNUSED_PARAM(stream_ctx);\n"
            "    UNUSED_PARAM(handle_id);\n"
            "    return (adam_net_response_t){ .error = ADAM_ERR_CURL };\n"
            "}\n" % STREAM_MARK)
        cs = cs.replace(stub, repl)
        ac.write_text(cs, encoding="utf-8", newline="\n")
        changed = True

    ss = ast.read_text(encoding="utf-8")
    if REASON_STREAM_MARK not in ss:
        ctx_anchor = ("    // Accumulated text content\n"
                      "    char                *text_buf;\n"
                      "    size_t               text_len;\n"
                      "    size_t               text_cap;\n")
        if ctx_anchor not in ss:
            raise SystemExit("[cagent] adam_stream.c 文本缓冲锚点缺失")
        ss = ss.replace(ctx_anchor, ctx_anchor + (
            "\n    // %s: 思考增量（OpenAI 兼容端的 reasoning_content）\n"
            "    char                *reason_buf;\n"
            "    size_t               reason_len;\n"
            "    size_t               reason_cap;\n") % REASON_STREAM_MARK)

        content_anchor = "            // Match \"content\" (OpenAI) or \"text\" (Gemini parts)\n"
        if content_anchor not in ss:
            raise SystemExit("[cagent] adam_stream.c content 锚点缺失")
        ss = ss.replace(content_anchor, (
            "            // %s: reasoning_content 增量（DeepSeek/Qwen 思考模式）\n"
            "            if (sse_tok_eq(data, &tokens[i], \"reasoning_content\") && tokens[i+1].type == JSMN_STRING) {\n"
            "                size_t rlen = (size_t)(tokens[i+1].end - tokens[i+1].start);\n"
            "                char *rtext = malloc(rlen + 1);\n"
            "                if (!rtext) continue;\n"
            "                memcpy(rtext, data + tokens[i+1].start, rlen);\n"
            "                rtext[rlen] = '\\0';\n"
            "                rlen = json_unescape(rtext, rlen);\n"
            "                if (rlen > 0) {\n"
            "                    if (ctx->reason_len + rlen >= ctx->reason_cap) {\n"
            "                        size_t new_cap = (ctx->reason_cap + rlen) * 2;\n"
            "                        char *nb = realloc(ctx->reason_buf, new_cap);\n"
            "                        if (nb) { ctx->reason_buf = nb; ctx->reason_cap = new_cap; }\n"
            "                    }\n"
            "                    if (ctx->reason_len + rlen < ctx->reason_cap) {\n"
            "                        memcpy(ctx->reason_buf + ctx->reason_len, rtext, rlen);\n"
            "                        ctx->reason_len += rlen;\n"
            "                        ctx->reason_buf[ctx->reason_len] = '\\0';\n"
            "                        if (ctx->settings->on_reasoning)\n"
            "                            ctx->settings->on_reasoning(ctx->settings->stream_ctx,\n"
            "                                                        rtext, rlen, 0);\n"
            "                    }\n"
            "                }\n"
            "                free(rtext);\n"
            "                break;\n"
            "            }\n\n") % REASON_STREAM_MARK + content_anchor, 1)

        init_anchor = ("    ctx.text_buf = calloc(1, 4096);\n"
                       "    ctx.text_cap = 4096;\n")
        if init_anchor not in ss:
            raise SystemExit("[cagent] adam_stream.c 初始化锚点缺失")
        ss = ss.replace(init_anchor, init_anchor +
                        "    ctx.reason_buf = calloc(1, 4096);\n"
                        "    ctx.reason_cap = 4096;\n")

        resp_anchor = ("        // Copy text content to arena\n"
                       "        if (ctx.text_len > 0) {\n"
                       "            resp.content = arena_strdup(arena, ctx.text_buf);\n"
                       "        }\n")
        if resp_anchor not in ss:
            raise SystemExit("[cagent] adam_stream.c 结果锚点缺失")
        ss = ss.replace(resp_anchor, resp_anchor + (
            "\n        // %s\n"
            "        if (ctx.reason_len > 0) {\n"
            "            resp.reasoning_content = arena_strdup(arena, ctx.reason_buf);\n"
            "        }\n") % REASON_STREAM_MARK)

        free_anchor = "    free(ctx.text_buf);\n    free(ctx.line_buf);\n"
        if free_anchor not in ss:
            raise SystemExit("[cagent] adam_stream.c 释放锚点缺失")
        ss = ss.replace(free_anchor,
                        "    free(ctx.text_buf);\n    free(ctx.line_buf);\n    free(ctx.reason_buf);\n")

        ast.write_text(ss, encoding="utf-8", newline="\n")
        changed = True

    if changed:
        print("[cagent] adam streaming patch applied")
    return changed


def ensure_adam():
    """浅克隆 adam 并打补丁。

    clone 与 patch 解耦：目录已存在时只补 patch，避免 Windows 删 .git 卡句柄。
    """
    d = WORK / "adam"
    ac = d / "src" / "adam.c"
    if ac.exists() and _is_git_repo(d):
        _patch_adam(ac)
        _patch_adam_json(d / "src" / "adam_json.c")
        if _patch_adam_reasoning(d):
            _invalidate_adam_objs()   # 改了 adam.h，所有对象都得重编
        if _patch_adam_streaming(d):
            _invalidate_adam_objs()
        return
    if d.exists():
        # 没有 .git 的树（旧脚本删 .git 卡句柄后的残留）无法 restore，只能重建。
        # Windows 上直接 rmtree 常常被占用；先改名，失败再尽力删，残留不影响新 clone。
        print("[cagent] adam 目录无 .git，重建")
        stale = WORK / ("adam.stale-%d" % int(time.time()))
        try:
            d.rename(stale)
            d = stale
        except OSError:
            pass
        try:
            _rm_retry(d)
        except OSError as e:
            print("[cagent] 残留目录删除失败（忽略）:", e)
        d = WORK / "adam"
    print("[cagent] clone adam")
    subprocess.run(["git", "clone", "--depth", "1", ADAM, str(d)], check=True)
    _patch_adam(ac)
    _patch_adam_json(d / "src" / "adam_json.c")
    if _patch_adam_reasoning(d):
        _invalidate_adam_objs()
    if _patch_adam_streaming(d):
        _invalidate_adam_objs()


def compile_adam(target, flags):
    """把 adam 源码编译为 riscv64 对象文件（与 cagent 同目标）。"""
    src = WORK / "adam" / "src"
    objs = []
    for name in ADAM_SRCS:
        o = WORK / f"adam-{name}.o"
        objs.append(o)
        c = src / f"{name}.c"
        # 关键：源文件比 .o 新就必须重编。_patch_adam 会改写 adam.c，
        # 之前只判 `o.exists()`，导致补丁后仍链旧的 TODO 版 adam.o。
        if o.exists() and o.stat().st_mtime >= c.stat().st_mtime:
            continue
        print(f"[cagent] adam {name}.c -> {o.name}")
        r = subprocess.run(["zig", "cc", "-target", target,
                            "-std=gnu11", "-D_POSIX_C_SOURCE=200809L",
                            "-D_GNU_SOURCE", "-O1", *flags,
                            "-I", str(src), "-c",
                            str(c), "-o", str(o)],
                           capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f"[cagent] adam {name}.c 编译失败:\n{r.stdout}\n{r.stderr}")
    return objs


# ---------------------------------------------------------------- main
def main():
    WORK.mkdir(parents=True, exist_ok=True)
    zig = find_zig()
    os.environ["PATH"] = str(pathlib.Path(zig).parent) + os.pathsep + os.environ.get("PATH", "")
    ensure_adam()

    target = "riscv64-linux-musl"
    gates = [f"-D{g}=1" for g in ADAM_GATES]
    adam_objs = compile_adam(target, gates)

    out = HERE / "_build" / "cagent-rv64"
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = [zig, "cc", "-target", target, "-O2", "-std=c11",
           "-DHAVE_AGENT=1", *gates,
           "-I", str(HERE), "-I", str(WORK), "-I", str(WORK / "adam" / "src"),
           *[str(HERE / s) for s in SOURCES],
           *[str(o) for o in adam_objs],
           "-lpthread", "-lm", "-o", str(out)]
    print("[cagent] zig cc ->", out)
    r = subprocess.run(cmd)
    if r.returncode:
        raise SystemExit(r.returncode)
    print("[cagent] OK:", out, out.stat().st_size, "B")


if __name__ == "__main__":
    main()
