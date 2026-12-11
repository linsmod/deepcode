import clsx from 'clsx'
import { memo, useCallback, useEffect, useLayoutEffect, useMemo, useRef, useState, type KeyboardEvent as ReactKeyboardEvent } from 'react'
import {
  IconGlobeLanguageOutline14,
  IconPaperclipOutline16,
  IconSendOutline16,
  IconStopFill16,
  IconThinkOutline14,
} from '../base/icons.js'
import { setModel, setSearch, setThinking, useSettings, DEFAULT_MODEL } from '../../services/settings.js'
import { listModels, type ModelSummary } from '../../services/api/client.js'
import { useIsMobile } from '../../app/viewport.js'
import { sendMessage, stopReply, useChatStore } from '../../services/chat/store.js'
import {
  addDraftFiles,
  EMPTY_DRAFT,
  getDraft,
  prepareDraftMessage,
  removeDraftAttachment,
  retryDraftAttachment,
  setDraftText,
  useDrafts,
} from '../../services/chat/drafts.js'
import { stopReadAloud } from '../../services/speech/readAloud.js'
import { IconButton } from '../base/IconButton.js'
import { Select } from '../base/Select.js'
import { Tooltip } from '../base/Tooltip.js'
import { ensureApiKey } from '../settings/settingsDialogState.js'
import { DragMask, useFileDrop } from './DragMask.js'
import { showToast } from '../base/toastState.js'
import { ACCEPT, useUploads } from '../../services/attachments.js'
import { DraftAttachments } from './DraftAttachments.js'
import { useVoiceInput } from './useVoiceInput.js'
import { VoiceButton } from './VoiceButton.js'
import { Spectrum } from './Spectrum.js'
import { useTranslate } from '../../i18n/index.js'
import styles from './ChatInput.module.css'

/** 输入框：自适应高度的文本框 + 文件 + 深度思考与智能搜索开关 + 语音输入 + 发送 / 停止 */
export const ChatInput = memo(function ChatInput({ sessionId }: { sessionId: string | null }) {
  // 切换目标时释放录音、转写和 DOM 状态；文字与附件由草稿服务保留。
  return <Input key={sessionId === null ? 'new' : `session:${sessionId}`} sessionId={sessionId} />
})

/** 输入历史：最多保留最近 30 条，存浏览器本地（跨会话共享） */
const INPUT_HISTORY_KEY = 'chat-demo:input-history'
const INPUT_HISTORY_LIMIT = 30

const readInputHistory = (): string[] => {
  try {
    const raw = localStorage.getItem(INPUT_HISTORY_KEY)
    const list: unknown = raw ? JSON.parse(raw) : []
    return Array.isArray(list) ? list.filter((item): item is string => typeof item === 'string') : []
  } catch {
    return []
  }
}

const recordInputHistory = (value: string): string[] => {
  const text = value.trim()
  if (!text) {
    return readInputHistory()
  }
  const list = readInputHistory()
  if (list.at(-1) !== text) {
    list.push(text)
  }
  const next = list.slice(-INPUT_HISTORY_LIMIT)
  try {
    localStorage.setItem(INPUT_HISTORY_KEY, JSON.stringify(next))
  } catch {
    /* 隐私模式下可能写不进去，忽略即可 */
  }
  return next
}

const Input = ({ sessionId }: { sessionId: string | null }) => {  const t = useTranslate()
  const draft = useDrafts((state) => state.drafts.get(sessionId) ?? EMPTY_DRAFT)
  const { text, attachments } = draft
  const setText = (value: string) => setDraftText(sessionId, value)
  const draftReady = useUploads((state) => prepareDraftMessage(draft, state.tasks) !== null)
  const streaming = useChatStore(
    (state) =>
      sessionId !== null &&
      (Object.hasOwn(state.streaming, sessionId) || Object.hasOwn(state.resuming, sessionId))
  )
  const historyUnavailable = useChatStore(
    (state) => sessionId !== null && state.sessionCache[sessionId]?.historyUnavailable === true
  )
  const thinking = useSettings((state) => state.thinking)
  const importingHistory = useChatStore((state) => state.importingHistory)
  const isMobile = useIsMobile()
  const search = useSettings((state) => state.search)
  const model = useSettings((state) => state.model)
  const apiKey = useSettings((state) => state.apiKey)
  const [models, setModels] = useState<ModelSummary[]>([])
  const fileInputRef = useRef<HTMLInputElement>(null)
  const textareaRef = useRef<HTMLTextAreaElement>(null)
  const togglesRef = useRef<HTMLDivElement>(null)
  const [inputHistory, setInputHistory] = useState<string[]>(readInputHistory)
  /** 当前浏览到第几条历史；null 表示在编辑自己的草稿 */
  const [historyIndex, setHistoryIndex] = useState<number | null>(null)
  const historyDraftRef = useRef('')

  // 切换会话时退出历史浏览，避免把上一条历史带进新会话
  useEffect(() => {
    setHistoryIndex(null)
  }, [sessionId])

  useLayoutEffect(() => {
    const toggles = togglesRef.current
    if (!toggles) {
      return
    }

    const updateLabels = () => {
      toggles.classList.remove(styles.collapsedToggles)
      toggles.classList.toggle(styles.collapsedToggles, toggles.scrollWidth > toggles.clientWidth)
    }

    updateLabels()
    const observer = new ResizeObserver(updateLabels)
    observer.observe(toggles)
    return () => observer.disconnect()
  }, [t])

  // API Key 变化后拉一次服务端模型列表；同一 Key 共用请求，切换会话不会重复请求
  useEffect(() => {
    if (!apiKey) {
      setModels([])
      return
    }
    let active = true
    listModels(apiKey)
      .then((list) => {
        if (active) {
          setModels(list)
        }
      })
      .catch(() => {
        if (active) {
          setModels([])
        }
      })
    return () => {
      active = false
    }
  }, [apiKey])

  const modelOptions = useMemo(() => {
    const options = [{ value: DEFAULT_MODEL, label: t('defaultModel') }]
    for (const item of models) {
      if (item.id === DEFAULT_MODEL) {
        continue
      }
      // 优先显示上游真实模型名（如 Qwen3.5），再退回展示名 / id
      const label =
        item.model && item.model !== item.id
          ? `${item.model}（${item.id}）`
          : item.name && item.name !== item.id
            ? `${item.name}（${item.id}）`
            : item.id
      options.push({ value: item.id, label })
    }
    // 已保存但已从服务端删除的模型仍然显示出来，避免选择器空白
    if (!options.some((option) => option.value === model)) {
      options.push({ value: model, label: model })
    }
    return options
  }, [model, models, t])

  const acceptFiles = (files: File[]) => {
    if (files.length === 0 || useChatStore.getState().importingHistory || !ensureApiKey()) {
      return
    }
    const error = addDraftFiles(sessionId, files, useSettings.getState().apiKey ?? '')
    if (error) {
      showToast(error)
    }
  }
  const retryFile = useCallback(
    (id: string) => {
      if (!useChatStore.getState().importingHistory && ensureApiKey()) {
        retryDraftAttachment(sessionId, id, useSettings.getState().apiKey ?? '')
      }
    },
    [sessionId]
  )
  const removeFile = useCallback(
    (id: string) => {
      if (!useChatStore.getState().importingHistory) {
        removeDraftAttachment(sessionId, id)
      }
    },
    [sessionId]
  )
  const dragging = useFileDrop(acceptFiles)

  /** 转写结果插入到光标处，并把光标移到插入内容之后 */
  const voice = useVoiceInput((transcript) => {
    const textarea = textareaRef.current
    const current = getDraft(sessionId).text
    const start = textarea?.selectionStart ?? current.length
    const end = textarea?.selectionEnd ?? current.length
    setText(current.slice(0, start) + transcript + current.slice(end))
    requestAnimationFrame(() => {
      textarea?.focus({ preventScroll: true })
      textarea?.setSelectionRange(start + transcript.length, start + transcript.length)
    })
  })

  // 欢迎页导入后会话 ID 不变，不能依赖卸载取消语音；订阅开始事件也覆盖快速完成的导入。
  const cancelVoice = voice.cancel
  useEffect(
    () =>
      useChatStore.subscribe((state, previous) => {
        if (state.importingHistory && !previous.importingHistory) {
          cancelVoice()
        }
      }),
    [cancelVoice]
  )

  // 移动端录音时用频谱替代输入框内容
  const recording = voice.status === 'recording'

  // 排队、上传中或上传失败的附件都留在输入框，全部上传成功后才能发送
  const canSend = !importingHistory && !streaming && voice.status === 'idle' && draftReady

  /** 上下键翻输入历史：只在光标位于首行（上）/末行（下）且未选中文本时接管 */
  const navigateHistory = (event: ReactKeyboardEvent<HTMLTextAreaElement>, delta: -1 | 1) => {
    if (inputHistory.length === 0) {
      return false
    }
    const el = event.currentTarget
    const { selectionStart, selectionEnd, value } = el
    if (selectionStart !== selectionEnd) {
      return false
    }
    if (delta === -1) {
      // 首行以上还有内容时，交给光标正常移动
      if (value.lastIndexOf('\n', selectionStart - 1) !== -1) {
        return false
      }
    } else if (value.indexOf('\n', selectionStart) !== -1) {
      return false
    }
    if (delta === 1 && historyIndex === null) {
      return false
    }
    event.preventDefault()
    let nextIndex: number
    if (delta === -1) {
      if (historyIndex === null) {
        historyDraftRef.current = value
        nextIndex = inputHistory.length - 1
      } else {
        nextIndex = Math.max(0, historyIndex - 1)
      }
    } else {
      nextIndex = (historyIndex ?? 0) + 1
    }
    if (nextIndex >= inputHistory.length) {
      setHistoryIndex(null)
      setText(historyDraftRef.current)
    } else {
      setHistoryIndex(nextIndex)
      setText(inputHistory[nextIndex])
    }
    requestAnimationFrame(() => {
      const textarea = textareaRef.current
      if (textarea) {
        textarea.setSelectionRange(textarea.value.length, textarea.value.length)
      }
    })
    return true
  }

  const send = () => {
    if (historyUnavailable) {
      showToast({ key: 'sendBlockedHistoryUnavailable', type: 'error' })
      return
    }
    if (
      useChatStore.getState().importingHistory ||
      voice.status !== 'idle' ||
      !prepareDraftMessage(getDraft(sessionId), useUploads.getState().tasks)
    ) {
      return
    }
    // 文本与上传完成态由提交动作读取最新快照，不使用上一次渲染的草稿。
    const sentText = getDraft(sessionId).text
    if (!ensureApiKey() || !sendMessage(sessionId)) {
      return
    }
    setInputHistory(recordInputHistory(sentText))
    setHistoryIndex(null)
    stopReadAloud()
    if (isMobile) {
      textareaRef.current?.blur()
    } else {
      textareaRef.current?.focus()
    }
  }

  return (
    <div
      className={clsx(styles.wrapper, sessionId === null ? styles.home : styles.session)}
      onClick={(event) => {
        if (event.target === event.currentTarget) {
          textareaRef.current?.focus({ preventScroll: true })
        }
      }}
    >
      <DraftAttachments items={attachments} onRetry={retryFile} onRemove={removeFile} />
      <div className={styles.textareaWrapper}>
        <textarea
          ref={textareaRef}
          className={clsx(styles.textarea, recording && isMobile && styles.textareaHidden)}
          placeholder={t('chatInputPlaceholderChat')}
          rows={2}
          // 移动端不自动聚焦，避免一打开就弹出键盘
          autoFocus={!isMobile}
          disabled={importingHistory}
          value={text}
          onChange={(event) => {
            setHistoryIndex(null)
            setText(event.target.value)
          }}
          onMouseDown={(event) => {
            // 首次点击时手动聚焦，避免 Safari 把整个页面滚到输入框位置。
            if (isMobile && event.button === 0 && document.activeElement !== event.currentTarget) {
              event.preventDefault()
              event.currentTarget.focus({ preventScroll: true })
            }
          }}
          onKeyDown={(event) => {
            if (event.nativeEvent.isComposing) {
              return
            }
            if (
              (event.key === 'ArrowUp' || event.key === 'ArrowDown') &&
              !event.shiftKey &&
              !event.altKey &&
              !event.ctrlKey &&
              !event.metaKey &&
              navigateHistory(event, event.key === 'ArrowUp' ? -1 : 1)
            ) {
              return
            }
            if (event.key === 'Enter' && !event.shiftKey) {
              event.preventDefault()
              send()
            }
          }}
          onPaste={(event) => {
            const files = Array.from(event.clipboardData.files)
            if (files.length > 0) {
              event.preventDefault()
              acceptFiles(files)
            }
          }}
        />
        {recording && isMobile ? <Spectrum getAnalyser={voice.getAnalyser} /> : null}
        <div className={styles.mirror} aria-hidden>
          {`${text}\n`}
        </div>
      </div>
      <div className={styles.functionRow}>
        {/* 深度思考 / 智能搜索开关，tooltip 在按钮上方 */}
        <div ref={togglesRef} className={styles.toggles}>
          <Tooltip content={t('deactivatedThinkTooltip')}>
            <button
              type="button"
              className={clsx(styles.toggle, thinking && styles.selected)}
              aria-label={t('thinkingSwitch')}
              aria-pressed={thinking}
              onClick={() => setThinking(!thinking)}
            >
              <IconThinkOutline14 />
              <span className={styles.toggleLabel}>{t('thinkingSwitch')}</span>
            </button>
          </Tooltip>
          <Tooltip content={t('deactivatedSearchTooltip')}>
            <button
              type="button"
              className={clsx(styles.toggle, search && styles.selected)}
              aria-label={t('search')}
              aria-pressed={search}
              onClick={() => setSearch(!search)}
            >
              <IconGlobeLanguageOutline14 />
              <span className={styles.toggleLabel}>{t('search')}</span>
            </button>
          </Tooltip>
          <Select
            className={styles.modelSelect}
            value={model}
            options={modelOptions}
            onChange={setModel}
            ariaLabel={t('modelSwitch')}
          />
        </div>
        <div className={styles.right}>
          <VoiceButton
            status={voice.status}
            disabled={!voice.available}
            seconds={voice.seconds}
            onClick={() => {
              if (
                voice.status !== 'idle' ||
                (!useChatStore.getState().importingHistory && ensureApiKey())
              ) {
                void voice.toggle()
              }
            }}
          />
          <IconButton
            size="m"
            tone="primary"
            icon={<IconPaperclipOutline16 />}
            tooltip={t('uploadFile')}
            disabled={importingHistory}
            onClick={() => ensureApiKey() && fileInputRef.current?.click()}
          />
          <input
            ref={fileInputRef}
            type="file"
            multiple
            hidden
            accept={ACCEPT}
            onChange={(event) => {
              acceptFiles(Array.from(event.target.files ?? []))
              event.target.value = ''
            }}
          />
          {streaming && sessionId ? (
            <button
              type="button"
              className={styles.sendButton}
              aria-label={t('chatInputStopButtonTooltip')}
              onClick={() => {
                stopReadAloud()
                stopReply(sessionId)
              }}
            >
              <IconStopFill16 />
            </button>
          ) : (
            <button
              type="button"
              className={clsx(styles.sendButton, !canSend && styles.disabled)}
              aria-label={t('send')}
              aria-disabled={!canSend}
              onClick={send}
            >
              <IconSendOutline16 />
            </button>
          )}
        </div>
      </div>
      {dragging ? <DragMask /> : null}
    </div>
  )
}
