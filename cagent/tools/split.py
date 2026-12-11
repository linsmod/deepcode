#!/usr/bin/env python3
"""把 cmock/mockserver.c 机械拆散到 cagent/（cmock 原文件不动）。

两遍：
  1) 结构索引：记录每个顶层函数的签名/起止行、宏块 (#if/#else/#endif) 的开合与
     每个块所处上下文；同时校验花括号与宏栈平衡。
  2) 生成：按功能名把函数分组到 .c；common.h 收声明与函数原型；全局变量只
     在 globals.c 定义一份。宏上下文用「差异输出」重建，避免 #else/#endif 失配。
第一遍只搬运，不改业务逻辑。
"""
import pathlib
import re
import shutil
from collections import defaultdict

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT.parent / "cmock" / "mockserver.c"
COND_START = ("#if", "#ifdef", "#ifndef")
COND_MID = ("#elif", "#else")


def lex(line, st):
    i = 0
    while i < len(line):
        c = line[i]
        if st["block"]:
            if c == "*" and i + 1 < len(line) and line[i + 1] == "/":
                st["block"] = False
                i += 2
                continue
            i += 1
            continue
        if st["string"]:
            if c == "\\":
                i += 2
                continue
            if c == '"':
                st["string"] = False
            i += 1
            continue
        if st["char"]:
            if c == "\\":
                i += 2
                continue
            if c == "'":
                st["char"] = False
            i += 1
            continue
        if c == "/" and i + 1 < len(line) and line[i + 1] == "*":
            st["block"] = True
            i += 2
            continue
        if c == "/" and i + 1 < len(line) and line[i + 1] == "/":
            break
        if c == '"':
            st["string"] = True
        elif c == "'":
            st["char"] = True
        elif c == "{":
            st["depth"] += 1
        elif c == "}":
            st["depth"] -= 1
        i += 1


def new_state():
    return {"depth": 0, "block": False, "string": False, "char": False}


def is_func_start(line):
    s = line.strip()
    if s.startswith(("typedef", "struct ", "union ", "enum ", "if (", "for (", "while (", "switch (")):
        return False
    if re.match(r"^(static\s+)?[A-Za-z_][\w\s\*]*\s+\**\w+\s*\(", line) and "{" in line:
        return True
    if not s or s.endswith(";"):
        return False
    return bool(re.match(r"^(static\s+)?[A-Za-z_][\w\s\*]*\s+\**\w+\s*\([^;]*$", line))


def func_name(line):
    m = re.search(r"(\w+)\s*\(", line)
    return m.group(1) if m else "?"


def signature(lines):
    sig = []
    for line in lines:
        s = line.strip()
        if not s or s.startswith(("/*", "*", "//")):
            continue
        if "{" in line:
            head = line.split("{", 1)[0].rstrip()
            if head:
                sig.append(head)
            break
        sig.append(line.rstrip())
    sig[0] = re.sub(r"^static\s+", "", sig[0])
    return sig


def tail_eq(text):
    depth, quote, i = 0, None, 0
    while i < len(text):
        c = text[i]
        if quote:
            if c == "\\":
                i += 2
                continue
            if c == quote:
                quote = None
        elif c in "\"'":
            quote = c
        elif c in "{[(":
            depth += 1
        elif c in "}])":
            depth -= 1
        elif c == "=" and depth == 0:
            return i
        i += 1
    return None


def array_size(lines):
    """数初始化列表顶层元素个数，用于 extern 数组带上维度。"""
    text = "\n".join(lines)
    start = text.find("{")
    if start < 0:
        return None
    depth, commas, quote, i = 0, 0, None, start
    last = ""
    while i < len(text):
        c = text[i]
        if quote:
            if c == "\\":
                i += 2
                continue
            if c == quote:
                quote = None
            last = c
        elif c in "\"'":
            quote = c
            last = c
        elif c == "{":
            depth += 1
            if depth == 1:
                last = ""
        elif c == "}":
            depth -= 1
            if depth == 0:
                return commas if last == "," else commas + 1
            last = c
        elif c == "," and depth == 1:
            commas += 1
            last = ","
        elif not c.isspace() and depth == 1:
            last = c
        i += 1
    return None


def top_semicolon(text, depth=0):
    quote, i = None, 0
    while i < len(text):
        c = text[i]
        if quote:
            if c == "\\":
                i += 2
                continue
            if c == quote:
                quote = None
        elif c in "\"'":
            quote = c
        elif c in "{[(":
            depth += 1
        elif c in "}])":
            depth -= 1
        elif c == ";" and depth == 0:
            return i
        i += 1
    return None


def extern_of(lines):
    text = " ".join(x.strip() for x in lines)
    text = re.sub(r"^static\s+", "", text)
    pos = top_semicolon(text)
    if pos is not None:
        text = text[:pos]
    pos = tail_eq(text)
    if pos is not None:
        text = text[:pos]
    text = text.strip()
    if "[]" in text:
        n = array_size(lines)
        if n:
            text = text.replace("[]", "[%d]" % n, 1)
    return "extern " + text + ";"


def target_of(n):
    rules = [
        ("jdom.c", lambda n: n.startswith(("jv_", "jp_")) or n == "sb_put_utf8"),
        ("util.c", lambda n: n in {
            "mock_log", "on_fatal", "install_crash_handlers", "access_log", "now_secs",
            "sleep_secs", "xmalloc", "xstrdup", "xstrndup", "hexval", "url_decode",
            "query_get", "parse_embedded_url",
        } or n.startswith(("sb_", "u8_", "py_", "strip_", "clip_", "auto_title"))),
        ("hash.c", lambda n: n in {
            "new_msg_id", "rng_next", "rand_bytes", "rol32", "crc32_buf", "rotl64",
            "pow_permute", "ds_pow_hash",
        } or n.startswith(("uuid4_", "sha1_"))),
        ("realapi.c", lambda n: n.startswith("real_")),
        ("store.c", lambda n: n.startswith("db_") or n in {"col_text", "col_real"}),
        ("reqresp.c", lambda n: n.startswith("resp_")),
        ("view.c", lambda n: n in {
            "seed_session_row", "seed_user_msg", "seed_assistant_msg", "session_view",
            "session_full", "history_payload", "user_payload", "user_current_payload",
        }),
        ("archive.c", lambda n: n.startswith("zip_") or n in {"build_zip", "build_export_zip"}),
        ("stream.c", lambda n: n.startswith("stream_")),
        ("agent.c", lambda n: n.startswith("agent_")),
        ("api_models.c", lambda n: n in {"model_send", "model_send_error", "handle_models"}),
        ("api.c", lambda n: n in {"handle_api", "is_generic_ok_path"} or n.startswith("h_")),
        ("static.c", lambda n: n.startswith(("mime_", "serve_")) or n in {
            "sniff_mime", "guess_mime", "is_asset", "host_in", "path_normalize",
            "archive_dir_path", "is_regular_file", "dir_exists", "path_join",
            "find_local_asset", "icon_fallback", "upstream_url_for", "unsafe_name",
            "cache_path_for_url", "log_miss_once", "upstream_fetch", "maybe_rewrite_manifest",
        }),
        ("sse.c", lambda n: n in {"send_all", "sse_emit", "persist_stream", "run_stream"}),
        ("http.c", lambda n: n in {
            "sock_recv_n", "read_head", "trim_dup", "parse_head", "http_date",
            "status_text", "send_response", "send_sse_head", "send_options",
            "basename_has_dot", "strip_chat_prefix", "dispatch", "handle_conn", "conn_thread",
        }),
        ("main.c", lambda n: n in {
            "usage", "take_value", "parse_args", "rm_rf", "on_signal", "banner",
            "listen_on", "serve_forever", "main",
        }),
        ("planner.c", lambda n: True),
    ]
    for target, pred in rules:
        if pred(n):
            return target
    return "misc.c"


def scan(lines):
    """返回 items：每项 kind/name/lines/sig/ctx；同时抛宏栈或花括号不平衡。"""
    items, ctx, pending = [], [], []
    i, n, seq = 0, len(lines), 0
    while i < n:
        line = lines[i]
        s = line.strip()
        if not s or s.startswith(("/*", "*", "//")):
            pending.append(line)
            i += 1
            continue
        if s.startswith("#"):
            first = s.split()[0]
            if first in COND_START:
                seq += 1
                ctx.append({"id": seq, "directive": line, "line": i + 1})
                i += 1
                continue
            if first in COND_MID:
                if not ctx:
                    raise SystemExit("宏失配: %s (line %d)" % (line, i + 1))
                ctx[-1]["directive"] = line
                i += 1
                continue
            if first == "#endif":
                if not ctx:
                    raise SystemExit("宏失配: %s (line %d)" % (line, i + 1))
                ctx.pop()
                i += 1
                continue
            body = [line]
            i += 1
            while i < n and lines[i].rstrip().endswith("\\"):
                body.append(lines[i])
                i += 1
            items.append({"kind": "decl", "lines": pending + body, "body": body,
                          "ctx": [dict(b) for b in ctx]})
            pending = []
            continue

        if is_func_start(line):
            st = new_state()
            body = pending + [line]
            lex(line, st)
            seen = "{" in line
            i += 1
            while i < n:
                if seen and st["depth"] == 0:
                    break
                cur = lines[i]
                if not cur.lstrip().startswith("#"):
                    lex(cur, st)
                body.append(cur)
                if st["depth"] > 0:
                    seen = True
                i += 1
            if not seen:
                raise SystemExit("函数未闭合: %s (line %d)" % (line, i + 1))
            code = [x for x in body if x.strip() and not x.strip().startswith(("/*", "*", "//"))]
            first = next(j for j, x in enumerate(body) if x is code[0])
            body[first] = re.sub(r"^static\s+", "", body[first])
            items.append({"kind": "func", "name": func_name(line), "lines": body,
                          "sig": signature(body), "ctx": [dict(b) for b in ctx]})
            pending = []
            continue

        st = new_state()
        body = pending + [line]
        before = st["depth"]
        lex(line, st)
        if st["depth"] == 0 and top_semicolon(line, before) is not None:
            items.append({"kind": "decl", "lines": body, "body": body[len(pending):],
                          "ctx": [dict(b) for b in ctx]})
            pending = []
            i += 1
            continue
        i += 1
        while i < n:
            cur = lines[i]
            if cur.lstrip().startswith("#"):
                body.append(cur)
                i += 1
                continue
            before = st["depth"]
            lex(cur, st)
            body.append(cur)
            i += 1
            if st["depth"] == 0 and top_semicolon(cur, before) is not None:
                break
        items.append({"kind": "decl", "lines": body, "body": body[len(pending):],
                      "ctx": [dict(b) for b in ctx]})
        pending = []
    if ctx:
        raise SystemExit("宏块未闭合: %s" % [(b["directive"], b.get("line")) for b in ctx])
    return items


class CtxWriter:
    """按上下文差异输出宏指令，保证 #if/#else/#endif 成对。"""

    def __init__(self):
        self.cur = []
        self.out = []

    def write(self, ctx, lines):
        cur = self.cur
        k = 0
        while k < len(cur) and k < len(ctx) and cur[k]["id"] == ctx[k]["id"]:
            k += 1
        for j in range(k):
            if cur[j]["directive"] != ctx[j]["directive"]:
                self.out.append(ctx[j]["directive"])
        for b in reversed(cur[k:]):
            self.out.append("#endif")
        for b in ctx[k:]:
            self.out.append(b["directive"])
        self.out += lines
        self.cur = [dict(b) for b in ctx]

    def blank(self):
        self.out.append("")

    def finish(self):
        for _ in reversed(self.cur):
            self.out.append("#endif")
        self.cur = []
        return self.out

    def text(self):
        return "\n".join(self.out) + "\n"


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def is_var_decl(raw):
    first = raw[0].lstrip()
    if first.startswith(("#", "typedef", "struct ", "union ", "enum ", "//", "/*")):
        return False
    text = " ".join(x.strip() for x in raw)
    head = text.split("=", 1)[0]
    return ";" in text and "(" not in head


def main():
    for old in list(ROOT.glob("*.c")) + [ROOT / "common.h"]:
        if old.name not in {"sqlite3.c", "model.c"} and old.exists():
            old.unlink()
    lines = SRC.read_text(encoding="utf-8").splitlines()
    items = scan(lines)
    funcs = [x for x in items if x["kind"] == "func"]
    decls = [x for x in items if x["kind"] == "decl"]

    hdr = CtxWriter()
    hdr.write([], [
        "/* generated by tools/split.py from cmock/mockserver.c -- 机械拆分，勿手改 */",
        "#ifndef CG_COMMON_H", "#define CG_COMMON_H", "",
        "#ifdef _WIN32", '#include "_win_compat.h"', "#endif", "",
    ])
    var_decls = []
    for item in decls:
        raw = item["body"]
        text = " ".join(x.strip() for x in raw)
        is_var = is_var_decl(raw)
        if is_var:
            var_decls.append(item)
        else:
            out_lines = list(item["lines"])
            for j, x in enumerate(out_lines):
                s = x.strip()
                if s.startswith("static ") and "(" in s and s.endswith(";"):
                    out_lines[j] = re.sub(r"^static\s+", "", x)
            hdr.write(item["ctx"], out_lines)
            hdr.blank()
    for item in funcs:
        if item["name"] != "main":
            hdr.write(item["ctx"], [" ".join(item["sig"]) + ";"])
            hdr.blank()
    for item in var_decls:
        hdr.write(item["ctx"], [extern_of(item["body"])])
        hdr.blank()
    hdr.write([], ["#endif /* CG_COMMON_H */", ""])
    write(ROOT / "common.h", hdr.text())

    g = CtxWriter()
    g.write([], ["/* generated: 顶层全局变量只定义一份 */", '#include "common.h"', ""])
    for item in decls:
        raw = item["body"]
        text = " ".join(x.strip() for x in raw)
        is_var = is_var_decl(raw)
        if is_var:
            g.write(item["ctx"], [re.sub(r"^static\s+", "", x) for x in raw])
            g.blank()
    g.finish()
    write(ROOT / "globals.c", g.text())

    sources = defaultdict(list)
    for item in funcs:
        sources[target_of(item["name"])].append(item)
    for name, group in sorted(sources.items()):
        w = CtxWriter()
        w.write([], ["/* generated by tools/split.py from cmock/mockserver.c */",
                     '#include "common.h"', ""])
        for item in group:
            w.write(item["ctx"], item["lines"])
            w.blank()
        w.finish()
        write(ROOT / name, w.text())

    for asset in ("sqlite3.c", "sqlite3.h", "model.c", "model.h", "_win_compat.h"):
        src = ROOT.parent / "cmock" / asset
        if src.exists() and not (ROOT / asset).exists():
            shutil.copyfile(src, ROOT / asset)

    print("functions:", len(funcs), "decls:", len(decls))
    for name, group in sorted(sources.items()):
        print("  %-14s %3d funcs" % (name, len(group)))
    print("  common.h       %4d lines" % len(hdr.out))
    print("  globals.c      %4d lines" % len(g.out))


if __name__ == "__main__":
    main()
