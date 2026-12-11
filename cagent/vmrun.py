#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把 cagent 发布到 RVVM userland VM（复用现有实例，不 rm）。

从 cmock/vmrun.py 拷来并改成 cagent 专用：
  - 构建: cagent/build_agent.py -> cagent/_build/cagent-rv64
  - 部署: 直接复制到 supervisor 数据卷（guest 的 /persist），不走 ssh 上传
  - 实例: 默认 cagent-live
  - 卷内文件名: 默认 cagent（run.sh 按它 exec）
  - 重启: stop + us restart
  - 日志: 走 us volume tail，不在宿主侧直接打开卷内文件

用法:
    python cagent/vmrun.py                         # 编译 + 部署 + 重启 + 跟日志
    python cagent/vmrun.py --no-build              # 用现有 cagent/_build/cagent-rv64
    python cagent/vmrun.py --instance cagent-live --app-port 8899
    python cagent/vmrun.py --no-follow             # 部署完打印日志尾部就退出
    python cagent/vmrun.py --logs                  # 只看日志
    python cagent/vmrun.py --no-www                # 不构建/部署 webui（默认会部署）

webui 源目录固定为 E:\\deepseek-webui\\webui（官方 chat-demo 源码）：
  默认每次发布都会先构建 webui/dist（生产模式、同源 API），再把产物
  复制到 /persist 根目录；旧的 webui/ 不再部署。
  构建可用环境变量覆盖 API 地址：WEBUI_API_ORIGIN（默认空串 = 同源）。

环境变量:
    RVVM_ROOT    RVVM 仓库位置（默认 H:\\github_repos\\RVVM）
    RVVM_DATA_ROOT supervisor 数据根目录（supervisor 用 --data-root 指定时必填）
    ZIG          zig 可执行文件（默认依次试 PATH、WinGet 包目录）
"""

import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time
import urllib.request

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent                       # deepseek-webui
RVVM = pathlib.Path(os.environ.get("RVVM_ROOT", r"H:\github_repos\RVVM"))
US = RVVM / "tools" / "supervisor" / "us.py"
DATA_ROOT = pathlib.Path(
    os.environ.get("RVVM_DATA_ROOT")
    or (pathlib.Path(os.environ.get("LOCALAPPDATA", "")) / "rvvm-supervisor")
)
INSTANCE = "cagent-live"
BINARY = "cagent"
WEBUI = ROOT / "webui"
WEBUI_API_ORIGIN = os.environ.get("WEBUI_API_ORIGIN", "")


def log(msg):
    print("[cagent-vmrun] " + msg, flush=True)


# ---------------------------------------------------------------- zig / 构建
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
    raise SystemExit("[cagent-vmrun] 找不到可用的 zig（设 ZIG=<zig.exe 路径>）")


def build():
    """调 cagent/build_agent.py，返回 cagent/_build/cagent-rv64。"""
    zig = find_zig()
    env = dict(os.environ)
    env["PATH"] = str(pathlib.Path(zig).parent) + os.pathsep + env.get("PATH", "")
    env["ZIG"] = zig
    log("build: zig=%s" % zig)
    r = subprocess.run([sys.executable, str(HERE / "build_agent.py")],
                       cwd=str(HERE), env=env)
    if r.returncode:
        raise SystemExit("[cagent-vmrun] build_agent.py 失败（exit %d）" % r.returncode)
    out = HERE / "_build" / "cagent-rv64"
    if not out.exists():
        raise SystemExit("[cagent-vmrun] 构建产物不存在: %s" % out)
    return out


# ---------------------------------------------------------------- supervisor
_TOKEN = None
_TOKEN_DONE = False


def _resolve_token():
    """逐个试 release.*/token，找出 daemon 当前接受的那个。"""
    global _TOKEN, _TOKEN_DONE
    if _TOKEN_DONE:
        return _TOKEN
    _TOKEN_DONE = True
    cands = []
    if os.environ.get("US_TOKEN_FILE"):
        cands.append(pathlib.Path(os.environ["US_TOKEN_FILE"]))
    cands.append(None)
    cands += sorted(RVVM.glob("release.*/runtime/supervisor/token"),
                    key=lambda p: p.stat().st_mtime, reverse=True)
    for c in cands:
        cmd = [sys.executable, str(US)]
        if c:
            cmd += ["--token-file", str(c)]
        try:
            r = subprocess.run(cmd + ["health"], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=30)
        except OSError:
            continue
        if r.returncode == 0:
            _TOKEN = c
            log("token: %s" % (c or "us.py 默认发现"))
            return _TOKEN
    raise SystemExit("[cagent-vmrun] 连不上 supervisor（%s）：daemon 没起，或设 US_TOKEN_FILE" % US)


def us(*args, timeout=180):
    tok = _resolve_token()
    cmd = [sys.executable, str(US)]
    if tok:
        cmd += ["--token-file", str(tok)]
    cmd += list(args)
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=timeout)
    return r.returncode, r.stdout.decode("utf-8", "replace").strip()


def us_stream(*args):
    tok = _resolve_token()
    cmd = [sys.executable, str(US)]
    if tok:
        cmd += ["--token-file", str(tok)]
    cmd += list(args)
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        for line in p.stdout:
            sys.stdout.write(line.decode("utf-8", "replace"))
            sys.stdout.flush()
        p.wait()
    except KeyboardInterrupt:
        p.terminate()
        p.wait()


def inspect(inst):
    rc, out = us("inspect", inst)
    if rc:
        raise SystemExit("[cagent-vmrun] us inspect %s 失败: %s" % (inst, out))
    try:
        return json.loads(out.splitlines()[-1])
    except ValueError:
        raise SystemExit("[cagent-vmrun] inspect 输出不是 JSON: %s" % out[:200])


def volume_of(info):
    data = info.get("data")
    if not data:
        raise SystemExit("[cagent-vmrun] 实例 %s 没有数据卷（先 us start %s --data ...）"
                         % (info.get("name"), info.get("name")))
    vol = DATA_ROOT / "volumes" / data
    if not vol.is_dir():
        raise SystemExit("[cagent-vmrun] 数据卷目录不存在: %s" % vol)
    return vol


# ---------------------------------------------------------------- 部署
def deploy(binary, vol, name=BINARY):
    dst = vol / name
    if dst.exists():
        bak = vol / (name + ".prev")
        shutil.copyfile(dst, bak)
        log("备份旧二进制 -> %s" % bak.name)
    shutil.copyfile(binary, dst)
    log("部署 %s (%d B) -> %s" % (name, dst.stat().st_size, dst))
    return dst


def ensure_run_sh(vol, bin_name=BINARY):
    """确保 run.sh 明确关闭 env 覆盖；保留用户其它 env（测试时可改回 1）。"""
    p = vol / "run.sh"
    if not p.exists():
        p.write_text(
            "#!/bin/sh\n"
            "chmod +x /persist/%s 2>/dev/null\n"
            "export AGENT_USE_ENV=0\n"
            "exec /persist/%s --host 0.0.0.0 --port 8899 --wwwroot /persist "
            "--db /persist/mock.db --stream-delay 0 --think-secs 0\n" % (bin_name, bin_name),
            encoding="utf-8", newline="\n")
        log("写入默认 run.sh")
        return
    text = p.read_text(encoding="utf-8", errors="replace")
    if "AGENT_USE_ENV=" not in text:
        lines = text.splitlines()
        insert_at = 1 if lines and lines[0].startswith("#!") else 0
        lines.insert(insert_at, "export AGENT_USE_ENV=0")
        p.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
        log("run.sh 加入 AGENT_USE_ENV=0（DB 模式）")
    else:
        log("run.sh 已有 AGENT_USE_ENV 设置")


def build_webui():
    """构建 webui/dist（生产模式、默认同源 API）。返回 dist 目录，缺失时 None。"""
    if not WEBUI.is_dir():
        log("跳过 webui：%s 不存在" % WEBUI)
        return None

    node = shutil.which("node")
    rspack = WEBUI / "node_modules" / "@rspack" / "cli" / "bin" / "rspack.js"
    if not node:
        raise SystemExit("[cagent-vmrun] 找不到 node（部署 webui 需要 Node.js）")
    if not rspack.exists():
        log("webui 依赖缺失，先安装")
        npx = shutil.which("npx")
        if not npx:
            raise SystemExit("[cagent-vmrun] webui 依赖缺失且找不到 npx，请手动安装")
        if os.name == "nt":
            install = ["cmd", "/c", npx, "--yes", "pnpm", "install", "--frozen-lockfile"]
        else:
            install = [npx, "--yes", "pnpm", "install", "--frozen-lockfile"]
        if subprocess.run(install, cwd=str(WEBUI)).returncode:
            raise SystemExit("[cagent-vmrun] webui 依赖安装失败")

    dist = WEBUI / "dist"
    if dist.exists():
        shutil.rmtree(dist)
    env = dict(os.environ)
    env["NODE_ENV"] = "production"
    env["CHAT_API_ORIGIN"] = WEBUI_API_ORIGIN
    log("构建 webui: apiOrigin=%r -> %s" % (WEBUI_API_ORIGIN, dist))
    r = subprocess.run([node, str(rspack), "build", "-c", "rspack.config.ts"],
                       cwd=str(WEBUI), env=env)
    if r.returncode or not (dist / "index.html").exists():
        raise SystemExit("[cagent-vmrun] webui 构建失败")
    return dist


def deploy_www(vol):
    """把 webui 构建产物放到 webroot（/persist 根目录）。

    dist 里的 index.html / static/ 等按相对路径直接铺到根目录；cagent 的
    SPA 回退会把无扩展名路径都回到 index.html。
    """
    dist = build_webui()
    if not dist:
        return
    n = 0
    for f in dist.rglob("*"):
        if not f.is_file():
            continue
        rel = f.relative_to(dist)
        dst = vol / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(f, dst)
        n += 1
    log("web UI: webui %d 个文件 -> %s" % (n, vol))


def restart(inst, timeout=150):
    info = inspect(inst)
    if info.get("actual") == "running":
        log("stop %s" % inst)
        rc, out = us("stop", inst)
        if rc:
            raise SystemExit("[cagent-vmrun] stop 失败: %s" % out)
        time.sleep(2)
    log("restart %s" % inst)
    rc, out = us("restart", inst)
    if rc:
        raise SystemExit("[cagent-vmrun] restart 失败: %s" % out)
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        info = inspect(inst)
        if info.get("stage") == "done" and info.get("ssh_ready"):
            log("实例就绪: port=%s pid=%s %.1fs" % (info.get("port"), info.get("pid"),
                                                    time.monotonic() - t0))
            return info
        time.sleep(2)
    raise SystemExit("[cagent-vmrun] 实例 %.0fs 内没就绪: %s" % (timeout, info))


def health(app_port, tries=15):
    url = "http://127.0.0.1:%d/v1/models" % app_port
    for _ in range(tries):
        try:
            with urllib.request.urlopen(url, timeout=3) as r:
                if r.status == 200:
                    log("HTTP 就绪: %s" % url)
                    return True
        except OSError:
            pass
        time.sleep(1)
    log("HTTP 未就绪（%s）：看日志确认 run.sh 是否起来了" % url)
    return False


# ---------------------------------------------------------------- 日志
def follow(volume, tail=40, follow_=True):
    args = ["volume", "tail", volume, "run.log", "-n", str(tail)]
    if follow_:
        log("跟日志 %s/run.log（Ctrl+C 退出）" % volume)
        args.append("-f")
    us_stream(*args)


# ---------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--instance", default=INSTANCE, help="实例名（默认 %s）" % INSTANCE)
    ap.add_argument("--app-port", type=int, default=8899, help="guest 里 cagent 的端口（默认 8899）")
    ap.add_argument("--no-build", action="store_true", help="不编译，直接用现有 cagent/_build/cagent-rv64")
    ap.add_argument("--binary", help="指定要部署的二进制")
    ap.add_argument("--bin-name", default=BINARY,
                    help="卷里的文件名，run.sh 按它 exec（默认 %s）" % BINARY)
    ap.add_argument("--no-restart", action="store_true", help="只放文件，不动实例")
    ap.add_argument("--no-follow", action="store_true", help="打印日志尾部后退出")
    ap.add_argument("--no-health", action="store_true", help="不做 HTTP 健康检查")
    ap.add_argument("--logs", action="store_true", help="只跟日志")
    ap.add_argument("--tail", type=int, default=40, help="先打印日志最后 N 行（默认 40）")
    ap.add_argument("--no-www", action="store_true",
                    help="不构建/部署 webui（默认构建并部署）")
    args = ap.parse_args()

    info = inspect(args.instance)
    vol = volume_of(info)

    if args.logs:
        follow(info["data"], args.tail, not args.no_follow)
        return

    binary = None
    if args.binary:
        binary = pathlib.Path(args.binary)
        if not binary.exists():
            raise SystemExit("[cagent-vmrun] 指定二进制不存在: %s" % binary)
    elif not args.no_build:
        binary = build()
    else:
        cur = HERE / "_build" / "cagent-rv64"
        if not cur.exists():
            raise SystemExit("[cagent-vmrun] --no-build 但产物不存在: %s" % cur)
        binary = cur
    deploy(binary, vol, args.bin_name)
    ensure_run_sh(vol, args.bin_name)
    if not args.no_www:
        deploy_www(vol)

    if args.no_restart:
        log("--no-restart：不动实例")
        return

    restart(args.instance)
    if not args.no_health:
        health(args.app_port)
    follow(info["data"], args.tail, not args.no_follow)


if __name__ == "__main__":
    main()
