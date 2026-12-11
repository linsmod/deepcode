# cagent

`cagent` 是运行在 RVVM userland VM 里的 C 版 DeepSeek 网页存档 mock 服务器。它同时承担：

1. 托管存档版 DeepSeek WebUI；
2. 提供 `/api/v0/*` mock 接口；
3. 提供 `/v1/models` 模型库管理；
4. 在 agent 模式下调用 OpenAI-compatible 上游并流式回写工具/正文；
5. 在 guest 内执行 shell 命令并把输出流式回前端。

当前默认模型来源是 **SQLite 模型库 `/v1/models`**；环境变量只作为显式测试覆盖。

---

## 架构总览

### 部署形态

```text
Windows 宿主
  └─ RVVM supervisor (us.py, :7911)
       └─ guest (riscv64-linux-musl)
            ├─ /persist/cagent   本程序（HTTP + agent loop）
            ├─ /persist/         webui 构建产物（静态站点 + SPA 回退）
            ├─ /persist/mock.db  chat_session / chat_message / 模型库
            └─ /tmp/agent-tasks/<task_id>/{output.txt,speed.txt}
```

webui 与 cagent 同源部署（默认 `http://<host>:8899`），模型服务在宿主网络栈上，
guest 内以 `127.0.0.1:8080` 访问。

### 三个入口

| 入口 | 作用 |
| --- | --- |
| `/anthropic/v1/messages` | webui 主链路：Anthropic 兼容协议，SSE 流式返回 |
| `/api/v0/*` | 会话/历史/停止（`stop_stream`）/后台任务状态（`task_status`） |
| `/v1/models` | 模型库（SQLite），决定实际使用的 provider |

### 一次对话的完整链路

```text
webui ── POST /anthropic/v1/messages (stream=true)
  └─ anthropic_stream()
       ├─ 建/取会话、写用户消息、发 message_start
       └─ an_generate_agent()
            ├─ 请求历史 → adam history（原生 tool_calls / role:"tool"）
            ├─ agent_run() → adam_run()
            │    ├─ 真流式：curl -N → SSE 解析 → thinking/text 增量回调
            │    │    → content_block_delta（思考/正文实时下发）
            │    ├─ 模型要求调 shell → 下发工具卡片（server_tool_use + shell_tool_result）
            │    │    → fork/exec 真执行，输出增量推卡片，结果按 tool 消息回喂模型
            │    └─ 循环直到模型给出最终正文或到达工具调用次数上限
            └─ 收尾：关闭打开的块 → 落库助手消息（blocks：思考/工具/正文）
  └─ message_delta → message_stop
```

### 线程与并发

- 每个 HTTP 连接一个 detached 线程；流式响应就是该线程自己写 socket。
- agent 回合用 `g_agent_lock` 全局串行；等待锁时也发保活。
- 命令执行在独立 worker 线程，主线程每 50ms 把新输出推到 SSE。
- 心跳每 1s 发一行 `: ping` 注释，同时把 WIP 进度写库（刷新/resume 可见）。

### 真流式（token 级）

- adam 侧补丁 `cmock:http-stream v1` + `cmock:reasoning-stream v1`：
  设置 `http_stream_fn` / `on_stream` / `on_reasoning`，无 curl 构建下把
  `adam_net_post_streaming` 转给嵌入方。
- cagent 的 `agent_http_stream_fn` 用 `curl -N` 边收边喂 SSE 解析器；
  失败自动回退到阻塞 `agent_http_fn`。
- 桥接层（`anthropic.c`）按需开 `thinking`/`text` 块，增量下发；
  工具/结束时关块；已实时下发的正文在结尾不重复发送。

### 命令、采样与后台任务

- `fork + sh -c` 执行命令，stdout/stderr 合并；输出先净化成合法 UTF-8
  （非法字节/控制符 → `U+FFFD`）再进卡片与回喂模型，落盘文件保留原始字节。
- 速度采样只有一处：worker 每个 `step` 秒（1/3/6/10）把窗口内字符数换算成
  `chars/sec`，同时写 `speed.txt` 和内存采样表并清零计数；主线程只把新点转发给前端。
- 前台等待超过 30s 转后台：卡片记录 `task_id`、`pid`、输出路径；任务继续跑。
- `/api/v0/chat/task_status?task_id=…` 从文件读最新输出尾部、速度采样和终态，
  前端对“已转后台”的卡片轮询，刷新/回合结束后卡片仍会继续更新。

### 历史与工具消息

会话落在 `chat_session` / `chat_message`，payload 存 webui 自己的消息对象
（`blocks` 含思考、工具卡片、正文）。下一轮请求时：

- 正文按普通 `text` 回传；
- shell 调用与结果按**原生工具消息**回灌：assistant 的 `server_tool_use` →
  `adam_history_append_assistant(tool_calls)`，结果的 `shell_tool_result` →
  `adam_history_append_tool(tool_use_id)`；
- 已完成的 agent 回复会在内部 plan 中保存 provider history（含工具调用 ID/参数、
  `role:"tool"` 结果及 provider 返回的 `reasoning_content`）；续聊时优先恢复这份结构化历史，
  老消息没有快照时仍按文本历史回退；
- 有工具块但没有正文的中断轮次也会保留（保留提问与工具记录）。

### 上限与兜底

| 项 | 值 |
| --- | --- |
| 单轮工具调用次数 | `AGENT_MAX_TOOL_CALLS`，默认 2200（到顶返回最终回答并结束） |
| 单次模型调用 | `curl --max-time 180` |
| 流式静默看门狗 | 120s 没有新字节则中止 |
| socket 写 | 非阻塞 + 单次 `send_all` 最多 10s；连接 `SO_SNDTIMEO=30s` |
| 停止 | `stop_stream` 置标记 → kill 命令、回合收成 `INCOMPLETE` |

---

## 1. 当前线上状态

| 项 | 当前值 |
| --- | --- |
| 实例名 | `cagent-live` |
| supervisor SSH 端口 | 由 supervisor 动态分配（`us inspect cagent-live port`，当前 `7986`） |
| HTTP 端口 | `8899` |
| 数据卷 | `cagent-589bc40c-ef8507b5` |
| 卷目录 | supervisor 的 `--data-root` 下 `volumes/cagent-589bc40c-ef8507b5`（当前 `F:\userland_vm-userdata`；发布时用 `RVVM_DATA_ROOT` 指定） |
| guest 内程序 | `/persist/cagent` |
| 会话库 | `/persist/mock.db` |
| WebUI 源目录 | `E:\deepseek-webui\webui`（构建产物部署） |
| provider 模式 | DB 默认，`AGENT_USE_ENV=0` |
| 默认模型 | `local-8080` |
| 默认模型 URL | `http://127.0.0.1:8080/` |
| 默认 upstream model 字段 | `Qwen3.5` |
| 默认 apiKey | `sk-local` |

当前 `127.0.0.1:8080` 上已有 OpenAI-compatible 模型服务。  
旧的 `local-8000` 记录仍保留，但已取消默认；`8000` 端口没有服务，不能再作为默认 provider。

正常日志应类似：

```text
[agent] https_post start: http://127.0.0.1:8080/v1/chat/completions
```

如果仍看到 `127.0.0.1:8000`，说明模型库里默认模型没切过来，或 env 覆盖被打开。

`run.sh` 里仍保留旧 env 变量，但 `AGENT_USE_ENV=0`，所以旧 env 不生效。

---

## 2. 代码组织

主要文件：

| 文件 | 作用 |
| --- | --- |
| `main.c` | 参数解析、启动、打开会话库和模型库 |
| `http.c` | HTTP 解析、路由分发、连接线程 |
| `api.c` | `/api/v0/*`：会话、消息、completion、continue、regenerate、edit、stop |
| `api_models.c` | `/v1/models` CRUD / import / export |
| `model.c` | SQLite JSON 模型库实现 |
| `store.c` | 会话/消息 SQLite 存取 |
| `sse.c` | SSE 流主流程 `run_stream()` |
| `stream.c` | stop cell 注册、停止标记 |
| `planner.c` | 步骤序列生成：agent 重放、真模型正文，或 FAILED 错误 |
| `agent.c` | agent loop、工具调用、命令执行、provider 调用 |
| `realapi.c` | `HAVE_CURL` 时的真 API 非 agent 调用；当前 cagent 构建默认不开 |
| `util.c` | provider 解析、endpoint 拼接、日志、编码/URL 工具 |
| `jdom.c` | 内置 JSON DOM |
| `static.c` | 静态资源、回源缓存、WebUI 资源映射 |
| `globals.c` | 全局变量、路由表 |
| `common.h` | 公共结构、类型、函数声明 |
| `build_agent.py` | 交叉编译 riscv64 agent 版（含 adam 拉取与打补丁） |
| `adam-http-fn.inc` | 填进 adam 的 `http_fn` 实现片段，由 `build_agent.py` 注入 |
| `vmrun.py` | 编译 + 部署 + 重启 + 健康检查 + 日志 |
| `tools/split.py` | 历史拆分脚本 |

注意：很多 `.c` 文件头还写着 `generated by tools/split.py`，但当前开发策略是**直接改 `cagent/`**，不要再随手跑 `split.py` / `make regen`，否则会覆盖当前改动。

---

## 3. 构建

### 3.1 本机版

```powershell
cd e:\deepseek-webui\cagent
make
```

本机 Windows 构建不会启用 agent 分支；agent 需要 Linux/RISC-V guest 环境。

### 3.2 guest agent 版

```powershell
python cagent/build_agent.py
```

产物：

```text
cagent/_build/cagent-rv64
```

构建特征：

- target: `riscv64-linux-musl`
- `-DHAVE_AGENT=1`
- 不启用 `HAVE_CURL`
- 依赖 zig，脚本会自动找 `ZIG` / PATH / WinGet 里的 zig
- adam 源码浅克隆到 `%TEMP%\agent-build\adam`（首次构建需网络），之后复用缓存
- adam 补丁由脚本自身完成：`cagent/adam-http-fn.inc` 填 http_fn、`arguments` 反转义、`reasoning_content` 透传
- sqlite 直接用 `cagent/sqlite3.c`，不下载

---

## 4. 发布

推荐直接用 `cagent/vmrun.py`，它从 `cmock/vmrun.py` 改来，已经适配 cagent。

### 4.1 默认发布

```powershell
python cagent/vmrun.py
```

默认做这些事：

1. 调 `cagent/build_agent.py` 编译；
2. 通过 supervisor 找到 `cagent-live` 的数据卷；
3. 备份旧二进制为 `cagent.prev`；
4. 复制新二进制为 `/persist/cagent`；
5. 确保 `run.sh` 有 `AGENT_USE_ENV=0`；
6. **默认部署 `E:\deepseek-webui\webui`**；
7. stop + restart 实例；
8. 检查 `http://127.0.0.1:8899/v1/models`；
9. 跟 `run.log`。

### 4.2 常用参数

```text
--no-build       不编译，用现有 cagent/_build/cagent-rv64
--no-follow      部署完打印日志尾部后退出
--logs           只看日志
--no-www         不部署 webui（默认会部署）
--no-restart     只放文件，不重启
--no-health      不做 HTTP 健康检查
--instance NAME  指定实例，默认 cagent-live
--app-port N     指定 guest HTTP 端口，默认 8899
--tail N         --logs / 部署后先看多少行日志
```

例如：

```powershell
python cagent/vmrun.py --no-build --no-follow
python cagent/vmrun.py --logs --no-follow --tail 80
```

### 4.3 WebUI 部署规则

webui 源目录固定为官方 chat-demo 源码：

```text
E:\deepseek-webui\webui
```

每次发布（未带 `--no-www`）都会：

1. 用 Node 跑 `rspack build`（`NODE_ENV=production`）生成 `webui/dist`；
2. 按 `CHAT_API_ORIGIN` 注入 API 地址，默认空串 = 与页面同源；
3. 把 `dist/` 下的 `index.html`、`static/` 等按相对路径复制到 `/persist` 根目录。

旧的 `webui/` 不参与部署。构建期可用环境变量 `WEBUI_API_ORIGIN`
覆盖 API 地址；`--no-www` 可跳过整个构建/复制步骤。

---

## 5. guest 内启动参数

当前 `run.sh` 实际执行：

```sh
export AGENT_USE_ENV=0
exec /persist/cagent \
  --host 0.0.0.0 \
  --port 8899 \
  --wwwroot /persist \
  --db /persist/mock.db \
  --stream-delay 0 \
  --think-secs 0
```

完整参数可用：

```text
--host HOST
--port N
--wwwroot DIR
--db PATH
--offline
--stream-delay X
--think-secs S
--reset-db
--no-rewrite
--body-log N
--cdn URL
--cache-dir DIR
--no-cache
--clear-cache
--rewrite-host HOST
--rewrite-asset-host H
-h, --help
```

静态资源缓存目录默认是：

```text
<wwwroot>/_upstream_cache
```

也就是 guest 里的：

```text
/persist/_upstream_cache
```

---

## 6. HTTP 接口

### 6.1 WebUI 兼容接口

主要路由在 `globals.c`：

```text
/api/v0/client/settings
/api/v0/users
/api/v0/chat_session/fetch_page
/api/v0/chat_session/create
/api/v0/chat_session/delete
/api/v0/chat_session/update_title
/api/v0/chat/history_messages
/api/v0/chat/create_pow_challenge
/api/v0/chat/completion
/api/v0/chat/continue
/api/v0/chat/resume_stream
/api/v0/chat/regenerate
/api/v0/chat/edit_message
/api/v0/chat/stop_stream
/api/v0/chat/task_status
/api/v0/chat/message_feedback
/api/v0/chat/tts/voices
/api/v0/export_all
/api/v0/download_export_history
```

`/api/<absolute-url>` 会被解析成本地静态资源或 `_upstream_cache` 文件。

### 6.2 模型库接口

模型库和会话库是同一个 SQLite 文件：`--db PATH`。

```text
GET    /v1/models
POST   /v1/models
GET    /v1/models/<id>
PUT    /v1/models/<id>
PATCH  /v1/models/<id>
DELETE /v1/models/<id>
GET    /v1/models/export
POST   /v1/models/import
```

模型文档示例：

```json
{
  "id": "local-8080",
  "name": "本地 OpenAI 兼容模型",
  "vendor": "Local",
  "url": "http://127.0.0.1:8080/",
  "apiKey": "sk-local",
  "model": "Qwen3.5",
  "default": true,
  "maxInputTokens": 128000,
  "maxOutputTokens": 8192,
  "supportsToolCall": true,
  "supportsImages": false,
  "supportsReasoning": false,
  "reasoning": { "supportedEfforts": [] },
  "contextWindow": {
    "supportedLengths": [128000],
    "defaultLength": 128000
  }
}
```

字段说明：

- `id`：模型唯一 key
- `name`：显示名
- `url`：provider 基址或完整 endpoint
- `apiKey`：上游 Bearer key，可为空
- `model`：实际发给上游的 `model` 字段；空时回退到 `id`
- `apiFormat`：`openai`（默认）或 `anthropic`，决定 endpoint、鉴权头和响应解析
- `default` / `isDefault`：默认模型标记
- 未知字段会保留

更新默认模型示例：

```powershell
$body='{"default":true,"model":"Qwen3.5"}'
Invoke-WebRequest -UseBasicParsing -Method Patch `
  -Uri 'http://127.0.0.1:8899/v1/models/local-8080' `
  -Headers @{ 'Content-Type'='application/json' } `
  -Body $body
```

---

## 7. Provider 解析：DB 默认，env 测试

核心函数在 `util.c`：

```c
int provider_resolve(const char *wanted, agent_provider_t *out);
int provider_resolve_bound(const char *model_id, agent_provider_t *out);
char *provider_chat_endpoint(const char *base);
```

### 7.1 会话绑定模型

会话表现在有 `current_model` 字段：

- 新会话创建时绑定当前默认模型；
- 启动时会把老会话的 `current_model` 回填为默认模型；
- `completion / continue / regenerate / edit_message` 请求入口都会重新查库校验绑定模型；
- `agent_run()` 每次调用前再次按绑定 ID 查库刷新 URL / key / model；
- seed 里的 `model` 使用会话绑定 ID；
- `ready.model_type` 回显绑定模型 ID。

DB 模式下 `provider_resolve_bound()` 只按 ID 精确查模型记录，**不回退默认**。  
如果同名模型被删除、URL 为空或记录不存在，入口直接返回：

```json
{ "biz_code": 12, "biz_msg": "model invalid" }
```

不会落新消息，也不会开流。

日志：

```text
[provider] source=db id=local-8080 model=Qwen3.5 url=http://127.0.0.1:8080/
[agent] provider: source=db id=local-8080 model=Qwen3.5 url=http://127.0.0.1:8080/
```

`provider_resolve()` 仍用于创建会话时选择默认模型；请求执行期走严格的 `provider_resolve_bound()`。

模型库变更立即生效，因为解析发生在每次请求里。

### 7.2 env 测试覆盖

只有显式设置以下任一开关时 env 才生效：

```text
AGENT_USE_ENV=1
AGENT_TEST_ENV=1
```

也接受 `1 / t / T / y / Y / on` 这些真值。

env 模式使用：

```text
AGENT_PROVIDER_URL
AGENT_API_KEY
AGENT_PREFER_MODEL
```

日志会显示：

```text
source=env-test
```

当前线上 `run.sh` 是 `AGENT_USE_ENV=0`，所以旧 env 不会覆盖 DB。

注意启动日志这句只是说明“有 env 覆盖入口”，不代表 env 已启用：

```text
[agent] enabled: provider=db (env override via AGENT_USE_ENV=1)
```

实际以每轮请求里的 `provider source=db / env-test` 为准。

### 7.3 endpoint 拼接

`provider_chat_endpoint(base, api_format)` 按协议格式归一：

```text
openai（默认）:
http://host:8080/              -> http://host:8080/v1/chat/completions
http://host:8080/v1            -> http://host:8080/v1/chat/completions
http://host:8080/v1/chat/completions -> 原样使用

anthropic:
https://api.anthropic.com      -> https://api.anthropic.com/v1/messages
https://api.anthropic.com/v1   -> https://api.anthropic.com/v1/messages
https://api.anthropic.com/v1/messages -> 原样使用
```

### 7.4 Anthropic 协议

模型文档里写 `"apiFormat": "anthropic"` 即走 Anthropic Messages 协议，
其余字段（`url` / `apiKey` / `model`）含义不变：

```json
{
  "id": "claude-1",
  "name": "Claude",
  "url": "https://api.anthropic.com",
  "apiKey": "sk-ant-xxx",
  "model": "claude-sonnet-4-5",
  "apiFormat": "anthropic"
}
```

协议差异都由 cagent 处理，模型库不用区分：

- endpoint 用 `/v1/messages`；
- 鉴权头是 `x-api-key: <key>`，另补 `anthropic-version: 2023-06-01`；
- `system` 由 adam 提到顶层，工具调用转 `tool_use` / `tool_result` 块；
- 思考开关用 `thinking:{"type":"enabled","budget_tokens":2048}`，且该轮 `temperature` 强制为 1；
- 思考内容从响应的 `content[]` 里 `type=="thinking"` 的块取出，仍按 THINK 片段推给前端。

缺省或其它取值一律按 `openai` 处理，老模型文档不受影响。

### 7.5 对外 Anthropic 兼容 API

除了作为客户端调用上游，cagent 也对外提供 Anthropic Messages 协议，
官方 chat-demo（`webui/`）可以直接把它当模型服务：

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| POST | `/anthropic/v1/messages` | `stream:true` 时返回 Anthropic SSE；否则返回完整 message |
| POST | `/anthropic/v1/files` | multipart 上传附件（`file` + 可选 `purpose`），返回 FileObject |
| DELETE | `/anthropic/v1/files/<id>` | 删除附件 |
| GET | `/models` | 与 `/v1/models` 同一处理器，供客户端校验 API Key |

- 请求里的 `system` / `messages`（含 `latest_reminder`）/ `thinking` 会转成模型库
  provider 的格式：OpenAI 上游加一条 system 消息，Anthropic 上游放顶层 `system`；
- `system` 默认为空时使用后端 `AGENT_SYSTEM_PROMPT`（以后端设置为准）；请求显式带
  非空 `system` 时才用请求值。webui 设置页「系统提示词」默认“不允许重写”，
  改成“允许重写”才会把前端提示词带给上游；
- 图片/文档块按 Files API 上传，回灌上游时降级为 `[附件: 文件名]` 文本占位；
- SSE 事件顺序按真实时序交错：`message_start` →
  （`thinking` → `server_tool_use` + `shell_tool_result`）重复若干轮 → `text` →
  `message_delta` → `message_stop`；`thinking` 在每轮模型响应到达时下发，因此一段思考
  可以跟多个工具卡，刷新后顺序不变；等待上游/命令执行期间每秒发 `: ping` 注释保活；
- shell 结果块在命令**开始时**就以 `status:"running"` 下发，命令运行中通过
  `shell_output_delta` 增量追加输出（前端卡片实时滚动），结束时用
  `shell_result_delta` 一次性补齐 status/exit_code/耗时/速度采样等字段并关闭块；
  中途的进度同样按秒落库，刷新后能看到已产生的输出；
- 生成走 agent loop（`agent_run_dialog`）：请求里的历史注入 adam，工具循环静默执行，
  模型调用 `shell` 时命令真的在 guest 里跑，工具生命周期映射成 Anthropic 块下发
  （`server_tool_use{kind:"shell",input:{command}}` + `shell_tool_result{content:{status,
  exit_code,output,tco_speed,output_path,...}}`）；webui 把它们渲染成可折叠的「命令/输出」
  卡片，卡片带速度折线（每秒输出字符数采样）和 footer 文件（完整输出落盘路径，点击复制）。
  工具块与正文一起写进助手消息的 `payload.blocks`，刷新/换设备后卡片仍在；agent 路径使用
  后端 `AGENT_SYSTEM_PROMPT`（前端「允许重写系统提示词」不会改变它）；
- 请求的 `model` 不在模型库里时（webui 的默认值 `deepseek-flash` 表示“由服务端挑默认模型”），
  回退到模型库的默认 provider，不会以“绑定模型已失效”报错；助手消息记录实际使用的模型 id；
- 上游失败时发 `event: error`，客户端按 ApiError 展示，不会伪造回复；
- 响应带 `Access-Control-Allow-Origin: *`，浏览器可跨源直连（`OPTIONS` 预检放行
  `Authorization` 等自定义头）；
- 附件落在 guest 的 `/tmp/anthropic-files/`，重启后丢失（只保证会话内可用）；
- 请求带 `chat_session_id` 时会话落进旧 C/S 的 `chat_session` / `chat_message`：
  会话不存在就按该 id 建行（标题取首个提问、`model_type='webui'`），用户消息在
  调上游前写入、助手消息在生成成功后写入；`payload` 存 webui 自己的消息对象，
  前端通过 `/api/v0/chat_session/fetch_page` 和 `/api/v0/chat/history_messages`
  读写，不需要新的会话接口；
- 生成中途会以同一个 message id 反复写 `status:"WIP"` 的助手消息（思考 / 工具卡 /
  速度采样实时带上），客户端刷新或断线时这一轮仍会跑完并覆盖成最终内容；webui
  载入时若发现最后一条回复是 WIP，会轮询历史继续跟进，直到结束（10 分钟无进展
  按“已停止”收尾）。进程重启时遗留的 WIP 会在启动时收成 `INCOMPLETE`；
- 这一轮会注册进活动流表，刷新后用 `/api/v0/chat/stop_stream`
  （`chat_session_id` + `message_id`）可以停掉服务端仍在跑的生成：工具进程被杀、
  消息收成 `INCOMPLETE`，不会补发错误文案；
- `parentId` / `selectedChildId` 同步落库，刷新后仍可用 1/N 切换历史版本；
  跨设备/刷新默认落在最新分支，页面内手动切换只对当前视图有效；附件原件仍在浏览器
  IndexedDB，换设备打开只显示文件名；
- 导入的历史只存在本地（没有写消息接口），导出走服务端；「清空全部」会同时删除
  服务端会话。

`webui/rspack.config.ts` 里 `apiOrigin` 默认指向 `http://127.0.0.1:8899`，
也可以用环境变量 `CHAT_API_ORIGIN` 覆盖。

---

## 8. Agent loop

### 8.1 启用条件

代码编译条件是：

```c
#if defined(HAVE_AGENT) && !defined(_WIN32)
```

`agent_env_init()` 只解析 `AGENT_MAX_TOOL_CALLS`（默认 2200），并把 `g_agent_enabled` 设为 1。  
如果 provider 解析失败或 endpoint 拼不出来，`agent_run()` 返回 NULL；`run_stream()` 只回一条 FAILED 错误。真模型调用失败（HTTP/传输/空回复）同样落 FAILED，不生成模拟正文。

### 8.2 请求链路

```text
POST /api/v0/chat/completion
  -> h_completion()
      -> 校验 session.current_model
      -> 落 USER 消息
      -> 建 WIP ASSISTANT 消息 + seed(model=current_model)
      -> start_stream()
          -> run_stream()
              -> ready
              -> update_session
              -> agent_run() 或 plan_build()
              -> update_session
              -> title?
              -> close
```

`seed` 会记录：

```text
prompt
thinking
search
variant
model
agent（agent 跑完后物化）
```

`continue / regenerate / edit_message` 都依赖 seed 重放或续写。

### 8.3 思考/工具/正文流式输出

模型调用本身走真流式（`curl -N` + adam SSE 解析），正文和思考按 token 增量下发；
工具执行期间会边跑边推：

- 思考块 `THINK`（真流式下同时以 `thinking_delta` 实时下发）
- 工具调用卡片 `shell`
- 命令输出 `APPEND` / `shell_output_delta`
- 正文片段 `RESPONSE` / `text_delta`
- 工具结束后补 `result / status / exit_code`

`ready.model_type` 现在优先回显 `seed.model`，没有值时用 `DEFAULT_MODEL`。

### 8.4 shell 命令执行

命令执行在 `agent.c`：

- `fork + execlp("sh", "sh", "-c", cmd)`
- stdout/stderr 合并进 pipe
- worker 线程 poll 输出
- 主 agent 线程每 50ms 把新输出推到 SSE
- 超过 `AGENT_CMD_TIMEOUT_S=30s` 转后台，返回 `task_id`、`pid` 和 `output_path`
- 用户点停止会 kill 进程组
- 回喂模型最多 `AGENT_FEED_LIMIT=6000` 字符；完整输出在文件里
- 输出先净化成合法 UTF-8（非法字节/控制符 → `U+FFFD`）再进卡片与模型，
  `output.txt` 保留原始字节
- 速度采样单一来源：worker 按 `step` 秒窗口写 `speed.txt` + 内存采样表并清零计数，
  主线程只转发新采样点
- 后台任务可用 `GET /api/v0/chat/task_status?task_id=…` 读取最新输出/速度/终态

注意：

- 对 agent loop 来说工具调用是同步的；
- 对 SSE 来说命令输出是增量的；
- agent 回合通过 `g_agent_lock` 全局串行。

### 8.5 已知限制

- 单轮上限是**工具调用次数**（`AGENT_MAX_TOOL_CALLS`，默认 2200）；
  单次模型调用另有 `curl --max-time 180` 与“120s 无字节”看门狗。
- Anthropic 格式的 provider 暂未开启真流式（保持阻塞路径），OpenAI 兼容格式已开启。
- 流式响应里上游若不返回 usage，落库的 token 数为 0（不影响正文）。
- 后台任务在回合结束后的继续更新依赖前端轮询 `task_status`；任务文件在
  `/tmp/agent-tasks`，guest 重启后清理。

---

## 9. SSE 协议要点

事件序列：

```text
ready -> update_session -> delta... -> update_session -> title? -> close
```

关键规则：

- `ready` 必须发，否则前端挂不上消息；
- 第一条 delta 是整条 response 的 SET；
- delta 不能带 `event:` 行，只能 `data: {"p":...,"o":...,"v":...}`；
- `close` 必须发，否则前端会自动 resume；
- 没有 `finish` 事件；
- SSE 用 `Connection: close`，流结束后关连接；
- 停止时先补尾巴再 `close`，否则前端会认为意外断流并继续生成。

`stop_stream` 只打标记，不产出正文；尾巴写在被中断的那条流里。

---

## 10. 存储

SQLite 表：

| 表 | 用途 |
| --- | --- |
| `chat_session` | 会话元数据，含 `current_model` 绑定 |
| `chat_message` | 消息 payload、cursor、plan/seed |
| `meta` | schema 版本 |
| `models` | `/v1/models` 模型 JSON |

模型失效错误码：

```text
CODE_MODEL_INVALID = 12
```

入口校验失败时返回 `biz_msg="model invalid"`，不开流、不落消息。

重要点：

- 消息 body 是 JSON，字段随前端版本变化；
- `cursor` 用于断点续写；
- `plan` 保存 seed，保证 `continue / regenerate / edit_message` 可复现；
- `current_model` 保存会话绑定的模型 ID，老会话启动时自动回填；
- 模型库和会话库共用同一个 `--db` 文件；
- 用户可见的模型连接/HTTP 错误会带完整 `url=<完整请求地址>`，避免只看到 `127.0.0.1` 却不知道端口和路径。

---

## 11. 验证清单

### 11.1 健康检查

```powershell
Invoke-RestMethod http://127.0.0.1:8899/v1/models
```

### 11.2 看 provider 来源

```powershell
python cagent/vmrun.py --logs --no-follow --tail 80
```

正常看到：

```text
[provider] source=db id=local-8080 model=Qwen3.5 url=http://127.0.0.1:8080/
```

如果看到 `source=env-test`，说明误开了 `AGENT_USE_ENV` / `AGENT_TEST_ENV`。

### 11.3 触发一次 completion

```powershell
$create=Invoke-RestMethod -Uri 'http://127.0.0.1:8899/api/v0/chat_session/create' `
  -Method Post -ContentType 'application/json' -Body '{"title":""}'
$sid=$create.data.biz_data.chat_session.id
$body=@{chat_session_id=$sid;prompt='ping';model_type='deepseek_chat';thinking_enabled=$false;search_enabled=$false} | ConvertTo-Json -Compress
Invoke-WebRequest -UseBasicParsing -Uri 'http://127.0.0.1:8899/api/v0/chat/completion' `
  -Method Post -ContentType 'application/json' -Body $body -TimeoutSec 30
```

然后看日志确认请求打到了 DB 里配置的 URL。

---

## 12. 常见问题

### 12.1 supervisor 401

多个 release 树时，`us.py` 默认 token 可能挑错。  
`vmrun.py` 会自动逐个试 `release.*/runtime/supervisor/token`。

手工排查时当前可用 token 来自：

```text
H:\github_repos\RVVM\release.test.windows.x86_64\runtime\supervisor\token
```

### 12.2 模型请求打到了旧线上地址

检查：

```text
/persist/run.sh 是否有 AGENT_USE_ENV=1
/v1/models 里默认模型是不是本地模型
日志 provider source 是 db 还是 env-test
```

当前应为 `source=db`。

### 12.3 8080 连接失败

先确认本机模型服务是否监听：

```powershell
Test-NetConnection 127.0.0.1 -Port 8080
```

或者直接改 `/v1/models/local-8080` 的 `url`。

旧的 `local-8000` 记录保留在模型库里；默认模型是 `local-8080`。

### 12.4 WebUI 改了但线上没变

默认发布会部署 webui。确认运行的是：

```powershell
python cagent/vmrun.py
```

跳过前端构建/部署时用的是：

```powershell
python cagent/vmrun.py --no-www
```

域名资源应出现在：

```text
%LOCALAPPDATA%\rvvm-supervisor\volumes\cagent-589bc40c\_upstream_cache
```

### 12.5 不要在 cagent 里随手 regen

虽然 `Makefile` 有 `regen`，当前代码已经在 `cagent/` 里直接维护。  
重新 split 会覆盖 provider DB 模式、webui 发布、seed.model 等改动。

---

## 13. 开发建议

- 新增 provider 能力：优先改 `/v1/models` 模型文档和 `provider_resolve()`，不要回退 env 硬编码。
- 新增前端模型：让 completion 请求携带 `model_type`，并确保模型库里有对应 `id/name/model`，或设置默认模型。
- 改 SSE：先读 `sse.c`，严格保留 `ready`、首条 SET、`close`。
- 改命令执行：看 `agent.c` 的 `agent_cmd_worker()` 和 `agent_run_command()`。
- 改发布：只改 `cagent/vmrun.py`，不要写散命令。
- 改 WebUI：直接改 `E:\deepseek-webui\webui`，发布脚本默认会带上去。
