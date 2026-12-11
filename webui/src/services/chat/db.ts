import { openDB, type DBSchema, type IDBPDatabase } from 'idb'
import { API_ORIGIN } from '../api/client.js'
import {
  toSessionSummary,
  type AssistantMessage,
  type Message,
  type Session,
  type SessionSummary,
  type UserMessage,
} from './types.js'

/** IndexedDB 存储结构版本；新增或调整存储、索引时递增。 */
const DB_VERSION = 12

/** 文件原件按附件的本地 id 存储，所有引用同一 id 的消息共用一份；用于缩略图、打开查看，以及没有 serverId 时补传。 */
export type StoredFile = {
  id: string
  blob: Blob
}

/** 文件引用留在摘要中，删除会话时通过索引判断原件是否仍被引用。 */
type StoredSessionSummary = SessionSummary & { fileIds: string[] }

interface ChatDB extends DBSchema {
  /** 仅本地导入的会话；服务端会话不写这里 */
  sessions: { key: string; value: Session }
  /** 本地导入会话的摘要 */
  sessionSummaries: {
    key: string
    value: StoredSessionSummary
    indexes: { fileIds: string }
  }
  /** 服务端会话的附件引用，删除会话时判断原件是否仍被使用 */
  fileRefs: { key: string; value: { id: string; fileIds: string[] } }
  /** 当前使用的文件原件 */
  files: { key: string; value: StoredFile }
  /**
   * 历史导入的暂存：导入过程中会话与原件只写入这两个存储，`sessions` / `files` 保持不变；
   * 全部校验通过后在一个事务中替换正式数据并清空暂存，失败时只清空暂存。
   */
  sessionsStaging: { key: string; value: Session }
  filesStaging: { key: string; value: StoredFile }
}

let dbPromise: Promise<IDBPDatabase<ChatDB>> | null = null

/** 旧标签页占用升级时 openDB 会一直挂起；本地存储只服务于附件/导入，失败就降级 */
const withTimeout = <T>(promise: Promise<T>, ms: number): Promise<T> =>
  new Promise<T>((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('本地附件存储不可用')), ms)
    promise.then(
      (value) => {
        clearTimeout(timer)
        resolve(value)
      },
      (error: unknown) => {
        clearTimeout(timer)
        reject(error)
      }
    )
  })

const storedSummary = (session: Session): StoredSessionSummary => ({
  ...toSessionSummary(session),
  fileIds: [
    ...new Set(
      session.messages.flatMap((message) =>
        message.role === 'user' ? message.files.map((file) => file.id) : []
      )
    ),
  ],
})

const abortTransaction = (tx: { abort(): void }) => {
  try {
    tx.abort()
  } catch {
    // 事务已因请求失败中止。
  }
}

// 每个操作拿到连接后立即创建事务；IndexedDB 按创建顺序执行范围重叠的事务，读取总能看到之前发起的写入。
const openDBOnce = () =>
  (dbPromise ??= openDB<ChatDB>('chat-demo', DB_VERSION, {
    upgrade(db, _oldVersion, _newVersion, tx) {
      // 初始化当前格式需要的存储与索引，不迁移旧消息。
      for (const name of [
        'sessions',
        'files',
        'sessionsStaging',
        'filesStaging',
      ] as const) {
        if (!db.objectStoreNames.contains(name)) {
          db.createObjectStore(name, { keyPath: 'id' })
        }
      }
      if (!db.objectStoreNames.contains('fileRefs')) {
        db.createObjectStore('fileRefs', { keyPath: 'id' })
      }
      const summaries = db.objectStoreNames.contains('sessionSummaries')
        ? tx.objectStore('sessionSummaries')
        : db.createObjectStore('sessionSummaries', { keyPath: 'id' })
      if (!summaries.indexNames.contains('fileIds')) {
        summaries.createIndex('fileIds', 'fileIds', { multiEntry: true })
      }
    },
  }).catch((error: unknown) => {
    // 打开失败后允许界面重试，避免一直复用已拒绝的 Promise。
    dbPromise = null
    throw error
  }))

const getDB = () => withTimeout(openDBOnce(), 2000)

/** 本地存储不可用（被旧标签页阻塞等）时静默降级，不影响服务端会话 */
const local = async <T>(run: (db: IDBPDatabase<ChatDB>) => Promise<T>, fallback: T): Promise<T> => {
  try {
    return await run(await getDB())
  } catch (error) {
    reportStorageError('local storage')(error)
    return fallback
  }
}

/* ---------------------------------------------------------------------------
 * 服务端会话接口（沿用旧 C/S 的 /api/v0/chat_session/*，会话与消息都在服务端）
 * ------------------------------------------------------------------------- */

type Envelope = {
  data?: { biz_code?: number; biz_msg?: string; biz_data?: unknown }
}

const api = async (path: string, init?: RequestInit): Promise<unknown> => {
  const response = await fetch(`${API_ORIGIN}${path}`, init)
  if (!response.ok) {
    throw new Error(`会话接口 HTTP ${response.status}: ${path}`)
  }
  const body = (await response.json().catch(() => null)) as Envelope | null
  const data = body?.data
  if (!data || data.biz_code !== 0) {
    throw new Error(data?.biz_msg || `会话接口返回错误: ${path}`)
  }
  return data.biz_data
}

const postJson = (path: string, value: unknown) =>
  api(path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(value),
  })

/** 通知服务端中断正在生成的回复（刷新后接管的流没有本地 AbortController） */
export const stopStream = (sessionId: string, messageId: string) =>
  postJson('/api/v0/chat/stop_stream', {
    chat_session_id: sessionId,
    message_id: messageId,
    reason: 'button',
  })

/** 后台任务的实时状态：卡片据此轮询最新输出/速度（任务结束后也能拿到最终结果） */
export type TaskStatus = {
  status: 'running' | 'done' | 'failed' | 'stopped' | 'unknown'
  output: string
  tco_speed: number[]
  tco_speed_step: number
  elapsed_secs: number
  exit_code: number
}

export const fetchTaskStatus = async (taskId: string): Promise<TaskStatus | null> => {
  try {
    const data = (await api(
      `/api/v0/chat/task_status?task_id=${encodeURIComponent(taskId)}`
    )) as TaskStatus | null
    return data && typeof data === 'object' ? data : null
  } catch {
    return null
  }
}

/** 服务端时间戳是秒（浮点），前端统一用毫秒 */
const secondsToMs = (value: unknown): number =>
  typeof value === 'number' && Number.isFinite(value) && value > 0
    ? Math.round(value * 1000)
    : Date.now()

const asString = (value: unknown): string | undefined =>
  typeof value === 'string' && value ? value : undefined

/** 服务端消息状态 -> 本地回复状态：WIP 表示后端还在生成（刷新后继续跟） */
const asReplyStatus = (value: unknown): AssistantMessage['status'] => {
  switch (value) {
    case 'WIP':
      return 'streaming'
    case 'FAILED':
      return 'error'
    case 'INCOMPLETE':
      return 'stopped'
    default:
      return 'done'
  }
}

/** 服务端的 payload 是 webui 自己的消息对象；旧 C/S 的 DeepSeek 格式在这里跳过 */
const asStoredMessage = (raw: unknown): Message | null => {
  if (typeof raw !== 'object' || raw === null) {
    return null
  }
  const value = raw as Record<string, unknown>
  const id = asString(value.id) ?? asString(value.message_id)
  const parentId =
    asString(value.parentId) ??
    asString(value.parent_id) ??
    null
  const selectedChildId = asString(value.selectedChildId)
  const createdAt =
    typeof value.createdAt === 'number' ? value.createdAt : secondsToMs(value.inserted_at)

  if (value.role === 'user') {
    const user: UserMessage = {
      id: id ?? `user-${createdAt}`,
      role: 'user',
      content: typeof value.content === 'string' ? value.content : '',
      files: Array.isArray(value.files) ? (value.files as UserMessage['files']) : [],
      createdAt,
      parentId,
      ...(selectedChildId ? { selectedChildId } : {}),
    }
    return user
  }
  if (value.role === 'assistant' && Array.isArray(value.blocks)) {
    const reply: AssistantMessage = {
      id: id ?? `reply-${createdAt}`,
      role: 'assistant',
      createdAt,
      model: typeof value.model === 'string' ? value.model : null,
      thinking: value.thinking === true,
      search: value.search === true,
      prefix: true,
      status: asReplyStatus(value.status),
      blocks: value.blocks as AssistantMessage['blocks'],
      stopReason: 'end_turn',
      ...(typeof value.usage === 'object' && value.usage !== null
        ? { usage: value.usage as AssistantMessage['usage'] }
        : {}),
      parentId,
      ...(selectedChildId ? { selectedChildId } : {}),
    }
    return reply
  }
  return null
}

/** 当前已知的服务端会话 id：它们的消息以服务端为准，不能拿本地旧快照顶替 */
const remoteSessionIds = new Set<string>()

/** 服务端会话 + 本地导入会话合并；服务端同名 id 优先 */
export const loadSessionSummaries = async (): Promise<SessionSummary[]> => {
  const data = (await api('/api/v0/chat_session/fetch_page')) as
    | { chat_sessions?: unknown }
    | null
  const list = Array.isArray(data?.chat_sessions) ? data.chat_sessions : []
  remoteSessionIds.clear()
  const remote = list.flatMap((item): SessionSummary[] => {
    if (typeof item !== 'object' || item === null) {
      return []
    }
    const session = item as Record<string, unknown>
    if (typeof session.id !== 'string' || session.model_type !== 'webui') {
      return []
    }
    remoteSessionIds.add(session.id)
    return [
      {
        id: session.id,
        title: typeof session.title === 'string' ? session.title : '',
        createdAt: secondsToMs(session.inserted_at ?? session.updated_at),
        updatedAt: secondsToMs(session.updated_at),
      },
    ]
  })
  const imported = await local(
    async (db) => (await db.getAll('sessionSummaries')).map(toSessionSummary),
    []
  )
  const seen = new Set(remote.map((session) => session.id))
  return [...remote, ...imported.filter((session) => !seen.has(session.id))]
}

export const loadSession = async (id: string): Promise<Session | undefined> => {
  try {
    const data = (await api(
      `/api/v0/chat/history_messages?chat_session_id=${encodeURIComponent(id)}`
    )) as { chat_session?: unknown; chat_messages?: unknown } | null
    const raw = Array.isArray(data?.chat_messages) ? data.chat_messages : []
    const messages = raw.flatMap((item) => {
      const message = asStoredMessage(item)
      return message ? [message] : []
    })
    if (messages.length) {
      const session =
        typeof data?.chat_session === 'object' && data.chat_session !== null
          ? (data.chat_session as Record<string, unknown>)
          : {}
      const byId = new Map(messages.map((message) => [message.id, message]))
      // 数据自愈：只修补“父节点已不存在”的悬空链接（内存吃紧时读不到历史、或旧版本
      // 前后端消息 id 对不上会留下这种断链）。parentId 为 null 的消息是首条问题的
      // 不同版本，保持不动，交给版本翻页展示；已有父节点的分支结构一律不改。
      const dangling = messages.filter(
        (message) => message.parentId && !byId.has(message.parentId)
      )
      if (dangling.length > 0) {
        const ordered = [...messages].sort((a, b) => a.createdAt - b.createdAt)
        let previous: Message | undefined
        for (const message of ordered) {
          if (message.parentId && !byId.has(message.parentId)) {
            message.parentId = previous ? previous.id : null
          }
          previous = message
        }
      }
      // 当前分支 = 最新一条消息的祖先链；刷新后默认显示最新分叉。
      // 沿路径强制覆盖 selectedChildId，避免祖先节点上残留的旧选择把分支带偏。
      const path: Message[] = []
      let cursor: Message | undefined = messages[messages.length - 1]
      while (cursor && !path.includes(cursor)) {
        path.push(cursor)
        cursor = cursor.parentId ? byId.get(cursor.parentId) : undefined
      }
      for (let i = path.length - 1; i > 0; i--) {
        path[i].selectedChildId = path[i - 1].id
      }
      const rootId = path[path.length - 1]?.id ?? messages[0].id
      return {
        id,
        title: typeof session.title === 'string' ? session.title : '',
        createdAt: secondsToMs(session.inserted_at ?? session.updated_at),
        updatedAt: secondsToMs(session.updated_at),
        messages,
        rootMessageId: rootId,
      }
    }
  } catch {
    // 读取失败按“历史不可用”处理；只有本地导入的会话才允许回退旧快照
  }
  const fallback = await local(async (db) => db.get('sessions', id), undefined)
  if (remoteSessionIds.has(id)) {
    // 服务端会话没读到内容：展示旧快照也要标记不可发送，避免在残缺上下文里继续聊
    return fallback ? { ...fallback, historyUnavailable: true } : undefined
  }
  return fallback
}

/** 会话与消息由服务端在聊天时落库，这里只保留附件原件和文件引用 */
export const saveSession = async (session: Session, files: StoredFile[] = []): Promise<void> => {
  const summary = storedSummary(session)
  await local(async (db) => {
    const tx = db.transaction(['fileRefs', 'files'], 'readwrite')
    await Promise.all([
      (async () => {
        try {
          for (const file of files) {
            await tx.objectStore('files').put(file)
          }
          await tx.objectStore('fileRefs').put({ id: session.id, fileIds: summary.fileIds })
        } catch (error) {
          abortTransaction(tx)
          throw error
        }
      })(),
      tx.done,
    ])
  }, undefined)
}

/** 未打开的会话也可重命名；标题以服务端为准，本地导入的会话同步更新 */
export const renameSession = async (id: string, title: string): Promise<void> => {
  await postJson('/api/v0/chat_session/update_title', { chat_session_id: id, title })
  await local(async (db) => {
    const session = await db.get('sessions', id)
    if (session) {
      session.title = title
      await db.put('sessions', session)
    }
  }, undefined)
}

/** 删除会话：服务端级联删消息，本地只清理导入副本和已无引用的原件 */
export const deleteSession = async (sessionId: string): Promise<void> => {
  await postJson('/api/v0/chat_session/delete', { chat_session_ids: [sessionId] })
  await local(async (db) => {
    const tx = db.transaction(['sessions', 'sessionSummaries', 'fileRefs', 'files'], 'readwrite')
    await Promise.all([
      (async () => {
        try {
          const refs = await tx.objectStore('fileRefs').getAll()
          const own = await tx.objectStore('fileRefs').get(sessionId)
          await tx.objectStore('sessions').delete(sessionId)
          await tx.objectStore('sessionSummaries').delete(sessionId)
          await tx.objectStore('fileRefs').delete(sessionId)
          const stillUsed = new Set(
            refs.filter((ref) => ref.id !== sessionId).flatMap((ref) => ref.fileIds)
          )
          for (const id of own?.fileIds ?? []) {
            if (!stillUsed.has(id)) {
              await tx.objectStore('files').delete(id)
            }
          }
        } catch (error) {
          abortTransaction(tx)
          throw error
        }
      })(),
      tx.done,
    ])
  }, undefined)
}

/** 清空全部历史：服务端会话与本地导入副本一起删除 */
export const deleteAllSessions = async (): Promise<void> => {
  await postJson('/api/v0/chat_session/delete_all', {})
  await local(async (db) => {
    const tx = db.transaction(['sessions', 'sessionSummaries', 'fileRefs', 'files'], 'readwrite')
    await Promise.all([
      tx.objectStore('sessions').clear(),
      tx.objectStore('sessionSummaries').clear(),
      tx.objectStore('fileRefs').clear(),
      tx.objectStore('files').clear(),
      tx.done,
    ])
  }, undefined)
}

const putFiles = async (store: 'files' | 'filesStaging', files: StoredFile[]) => {  if (!files.length) {
    return
  }
  const tx = (await getDB()).transaction(store, 'readwrite')
  await Promise.all([...files.map((file) => tx.store.put(file)), tx.done])
}

export const saveFiles = (files: StoredFile[]): Promise<void> => putFiles('files', files)

export const loadFile = async (id: string): Promise<Blob | undefined> =>
  (await (await getDB()).get('files', id))?.blob

/** 清空导入暂存：开始导入前清除上次中断（如关闭页面）遗留的数据，导入失败后清除本次写入。 */
export const clearStaging = async (): Promise<void> => {
  const tx = (await getDB()).transaction(['sessionsStaging', 'filesStaging'], 'readwrite')
  await Promise.all([
    tx.objectStore('sessionsStaging').clear(),
    tx.objectStore('filesStaging').clear(),
    tx.done,
  ])
}

export const addStagingSessions = async (sessions: Session[]): Promise<void> => {
  if (!sessions.length) {
    return
  }
  const tx = (await getDB()).transaction('sessionsStaging', 'readwrite')
  await Promise.all([...sessions.map((session) => tx.store.add(session)), tx.done])
}

export const saveStagingFiles = (files: StoredFile[]): Promise<void> =>
  putFiles('filesStaging', files)

/** 回填 MIME，保留归档中的 isImage 标识。 */
export const updateStagingFileTypes = async (
  types: ReadonlyMap<string, string>,
  sessionIds: ReadonlySet<string>
): Promise<void> => {
  if (sessionIds.size === 0) {
    return
  }
  const tx = (await getDB()).transaction('sessionsStaging', 'readwrite')
  await Promise.all([
    (async () => {
      try {
        for (const id of sessionIds) {
          const session = await tx.store.get(id)
          if (!session) {
            continue
          }
          let changed = false
          for (const message of session.messages) {
            if (message.role !== 'user') {
              continue
            }
            for (const file of message.files) {
              const type = types.get(file.id) ?? ''
              if (file.mimeType !== type) {
                file.mimeType = type
                changed = true
              }
            }
          }
          if (changed) {
            await tx.store.put(session)
          }
        }
      } catch (error) {
        abortTransaction(tx)
        throw error
      }
    })(),
    tx.done,
  ])
}

/**
 * 导入完成后用暂存替换本地导入数据：同一事务中替换会话、摘要和原件，并清空暂存。
 * 服务端会话不受影响；导入的会话只在当前浏览器可见。
 * 逐条游标复制，同一时间只读取一条记录；事务失败时整体回滚，正式数据不变。
 */
export const commitStaging = async (): Promise<SessionSummary[]> => {
  const summaries: SessionSummary[] = []
  const tx = (await getDB()).transaction(
    ['sessions', 'sessionSummaries', 'fileRefs', 'files', 'sessionsStaging', 'filesStaging'],
    'readwrite'
  )
  const move = async (from: 'sessionsStaging' | 'filesStaging', to: 'sessions' | 'files') => {
    try {
      const target = tx.objectStore(to)
      await target.clear()
      if (to === 'sessions') {
        await tx.objectStore('sessionSummaries').clear()
        await tx.objectStore('fileRefs').clear()
      }
      for (
        let cursor = await tx.objectStore(from).openCursor();
        cursor;
        cursor = await cursor.continue()
      ) {
        await target.put(cursor.value)
        if (to === 'sessions') {
          const summary = storedSummary(cursor.value as Session)
          await tx.objectStore('sessionSummaries').put(summary)
          await tx.objectStore('fileRefs').put({ id: summary.id, fileIds: summary.fileIds })
          summaries.push(toSessionSummary(summary))
        }
      }
      await tx.objectStore(from).clear()
    } catch (error) {
      // 同步抛出的错误不会让事务自动回滚，需显式中止，避免只提交清空和部分移入。
      abortTransaction(tx)
      throw error
    }
  }
  await Promise.all([move('sessionsStaging', 'sessions'), move('filesStaging', 'files'), tx.done])
  // 直接返回本次提交的列表，调用方无需在替换成功后再发起可能失败的读取。
  return summaries
}

/** 本地存储失败不打断对话，只在控制台留痕 */
export const reportStorageError = (action: string) => (error: unknown) => {
  // eslint-disable-next-line no-console
  console.error(`[storage] ${action} failed`, error)
}
