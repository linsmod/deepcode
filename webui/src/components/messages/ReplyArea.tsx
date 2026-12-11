import { useTranslate } from '../../i18n/index.js'
import clsx from 'clsx'
import { memo, useEffect, useState, type ReactNode } from 'react'
import { copyText } from '../../utils/clipboard.js'
import {
  IconBrowseOutline16,
  IconBrowseWarningOutline16,
  IconChevronDownOutline14,
  IconChevronRightOutline14,
  IconCheckedOutline14,
  IconCloseFill14,
  IconCopyOutline16,
  IconLinkOutline16,
  IconPaperclipOutline16,
  IconRightUpOutline14,
  IconSearchOutline16,
  IconSearchWarningOutline16,
  IconThinkOutline16,
} from '../base/icons.js'
import type { AssistantMessage } from '../../services/chat/types.js'
import { fetchTaskStatus } from '../../services/chat/db.js'
import { applyTaskStatus } from '../../services/chat/store.js'
import {
  getAreaTitle,
  isDeepSearchKind,
  isImageSearchKind,
  type FindStep,
  type OpenStep,
  type PageItem,
  type ReadLinkStep,
  type ReplyView,
  type SearchStep,
  type ShellStep,
  type Source,
  type Step,
} from '../../services/chat/view.js'
import { Tooltip } from '../base/Tooltip.js'
import { Markdown } from '../markdown/Markdown.js'
import { SiteThumbnails } from '../search/SiteLogo.js'
import { toggleSearchPanel, useSearchPanel } from '../search/searchPanelState.js'
import styles from './ReplyArea.module.css'
import './thinking.markdown.css'

/** 进行中时每秒刷新，用于思考用时与搜索词轮播 */
const useTicker = (active: boolean, interval: number) => {
  const [tick, setTick] = useState(0)
  useEffect(() => {
    if (!active) {
      return
    }
    const timer = setInterval(() => setTick((value) => value + 1), interval)
    return () => clearInterval(timer)
  }, [active, interval])
  return tick
}

/**
 * 思考与工具步骤的时间线：
 * 开启深度思考时带可折叠的标题（正在思考 / 正在搜索 / 正在浏览网页 / 已思考（用时 N 秒））；
 * 未开启时只有工具步骤（如普通搜索的「已阅读 N 个网页」）。
 */
export const ReplyArea = memo(function ReplyArea({
  sessionId,
  message,
  view,
  streaming,
  hasResponse,
}: {
  sessionId: string
  message: AssistantMessage
  view: ReplyView
  streaming: boolean
  hasResponse: boolean
}) {
  useTranslate()
  const [open, setOpen] = useState(true)
  const titleActive = streaming && !hasResponse
  useTicker(titleActive, 1000)
  if (view.steps.length === 0 && !(message.thinking && streaming)) {
    return null
  }
  // 未记录请求开关时，按是否有思考内容显示标题。
  const thinking = message.thinking ?? view.steps.some((step) => step.type === 'thinking')
  const title = thinking ? getAreaTitle(view, streaming, Date.now(), hasResponse) : null
  const stopped = !streaming && !hasResponse
  return (
    <div className={styles.area}>
      {title ? (
        <div className={styles.title} onClick={() => setOpen((value) => !value)}>
          <span className={clsx(styles.titleIcon, stopped && styles.stoppedIcon)}>
            <IconThinkOutline16 />
          </span>
          <span className={clsx(styles.titleText, titleActive && styles.shimmer)}>{title}</span>
          {open ? <IconChevronDownOutline14 /> : <IconChevronRightOutline14 />}
        </div>
      ) : null}
      {open || !title ? (
        <div className={styles.steps}>
          {view.steps.map((step, index) => (
            <StepItem
              key={stepKey(step, index)}
              sessionId={sessionId}
              step={step}
              message={message}
              sources={view.sources}
              streaming={streaming}
              isLast={index === view.steps.length - 1}
            />
          ))}
        </div>
      ) : null}
    </div>
  )
})

const stepKey = (step: Step, index: number) =>
  step.type === 'thinking' || step.type === 'text' || step.type === 'search' || step.type === 'shell'
    ? step.key
    : `${step.type}-${index}`

const StepItem = ({
  sessionId,
  step,
  message,
  sources,
  streaming,
  isLast,
}: {
  sessionId: string
  step: Step
  message: AssistantMessage
  sources: Source[]
  streaming: boolean
  isLast: boolean
}) => {
  switch (step.type) {
    case 'thinking': {
      const lastBlock = step.blocks.at(-1)
      const thinking =
        streaming && lastBlock?.startedAt !== undefined && lastBlock.endedAt === undefined
      return (
        <ContentItem isLast={isLast} active={thinking}>
          <Markdown
            content={step.blocks.map((block) => block.thinking).join('')}
            loading={thinking}
            cacheKey={`${message.id}-${step.key}`}
            disableLink
          />
        </ContentItem>
      )
    }
    case 'text':
      return (
        <ContentItem isLast={isLast} active={false}>
          <Markdown
            content={step.markdown}
            loading={streaming && isLast}
            cacheKey={`${message.id}-${step.key}`}
            disableLink={false}
            sources={sources}
          />
        </ContentItem>
      )
    case 'search':
      return <SearchRow step={step} message={message} streaming={streaming} isLast={isLast} />
    case 'open':
      return <OpenRow step={step} sources={sources} isLast={isLast} />
    case 'find':
      return <FindRow step={step} isLast={isLast} />
    case 'read_link':
      return <ReadLinkRow step={step} isLast={isLast} />
    case 'shell':
      return <ShellRow sessionId={sessionId} step={step} isLast={isLast} />
    default:
      return null
  }
}

/** 思考或过程性文字：左侧圆点 + 竖线，小号 markdown */
const ContentItem = ({
  children,
  active,
  isLast,
}: {
  children: ReactNode
  active: boolean
  isLast: boolean
}) => (
  <div className={clsx(styles.content, 'ds-think-content', isLast && styles.lastItem)}>
    <span className={styles.dot}>
      <span className={clsx(styles.dotInner, !active && styles.inactive)} />
    </span>
    {children}
  </div>
)

/** 搜索：普通搜索为「已阅读 N 个网页」，边想边搜为「搜索到 N 个网页」，点击打开搜索结果 */
const SearchRow = ({
  step,
  message,
  streaming,
  isLast,
}: {
  step: SearchStep
  message: AssistantMessage
  streaming: boolean
  isLast: boolean
}) => {
  const t = useTranslate()
  const entry = useSearchPanel((state) => state.entry)
  const wip = step.status === 'wip'
  const tick = useTicker(wip && step.queries.length > 1, 2000)
  const count = step.results.length
  const clickable = !wip && count > 0
  const panelEntry = `${message.id}-search-${step.key}`
  const failed = step.status === 'failed'
  const interrupted = failed && !streaming && message.status === 'stopped'

  let body: ReactNode
  if (wip) {
    body =
      step.queries.length > 0 ? (
        <>
          <span className={styles.prefix}>{t('toolSearchIntro')}</span>
          <span className={styles.query} key={tick}>
            {step.queries[tick % step.queries.length]}
          </span>
        </>
      ) : (
        <span>{t(isImageSearchKind(step.kind) ? 'imageSearching' : 'messageSearching')}</span>
      )
  } else if (interrupted) {
    body = <span>{t('searchStopped')}</span>
  } else if (failed) {
    body = <span>{t('toolSearchFail')}</span>
  } else if (count === 0) {
    body = (
      <span>{t(isDeepSearchKind(step.kind) ? 'toolSearchNoResult' : 'messageSearchNoResult')}</span>
    )
  } else {
    const text = t(
      isDeepSearchKind(step.kind)
        ? count === 1
          ? 'toolSearch1Result'
          : 'toolSearchResults'
        : count === 1
          ? 'messageSearchResult'
          : 'messageSearchResults',
      { count }
    )
    body = (
      <>
        <span className={styles.summary}>{text}</span>
        <SiteThumbnails sources={step.results} />
      </>
    )
  }
  return (
    <div
      className={clsx(
        styles.row,
        !isLast && styles.withLine,
        clickable && styles.clickable,
        entry === panelEntry && styles.active
      )}
      onClick={clickable ? () => toggleSearchPanel(panelEntry, step.results) : undefined}
    >
      <span className={styles.rowIcon}>
        {failed ? <IconSearchWarningOutline16 /> : <IconSearchOutline16 />}
      </span>
      {body}
    </div>
  )
}

/** 后端 agent loop 执行的 shell：可折叠的「命令 / 输出」卡片，默认展开 */
const ShellRow = ({
  sessionId,
  step,
  isLast,
}: {
  sessionId: string
  step: ShellStep
  isLast: boolean
}) => {
  const t = useTranslate()
  const [open, setOpen] = useState(true)
  const [copied, setCopied] = useState<'command' | 'file' | null>(null)
  const wip = step.status === 'wip'
  // 后台任务：轮询服务端拿最新输出/速度，卡片才不会停在“转后台那一刻”
  useEffect(() => {
    const taskId = step.taskId
    if (!taskId || !step.background) {
      return
    }
    let cancelled = false
    let timer = 0
    const poll = async () => {
      const task = await fetchTaskStatus(taskId)
      if (cancelled || !task) {
        return
      }
      applyTaskStatus(sessionId, step.key, task)
      if (task.status === 'running') {
        timer = window.setTimeout(poll, 2000)
      }
    }
    timer = window.setTimeout(poll, 1500)
    return () => {
      cancelled = true
      window.clearTimeout(timer)
    }
  }, [sessionId, step.key, step.taskId, step.background])
  const output = step.output.trim()
  const fileName = step.outputPath ? step.outputPath.split('/').pop() : ''
  const statusLabel = wip
    ? step.background
      ? t('shellBackground')
      : t('shellRunning')
    : step.status === 'failed'
      ? t('shellFailed')
      : step.status === 'stopped'
        ? t('shellStopped')
        : step.background
          ? t('shellBackground')
          : t('shellDone')
  const elapsed = step.elapsedSecs ?? 0
  const hasTiming = step.startedAt !== undefined
  const copy = (kind: 'command' | 'file', text: string | undefined) => {
    if (!text) {
      return
    }
    // 局域网 HTTP 下 navigator.clipboard 不可用，copyText 里有 textarea 兜底
    void copyText(text).then((ok) => {
      if (!ok) {
        return
      }
      setCopied(kind)
      window.setTimeout(() => setCopied(null), 1200)
    })
  }
  return (
    <div className={clsx(styles.shellCard, !isLast && styles.shellCardSpaced)}>
      <div className={styles.shellHead}>
        <span className={styles.shellIcon}>
          <IconTerminalOutline16 />
        </span>
        <code className={styles.shellCommand}>{step.command}</code>
        <button
          type="button"
          className={styles.shellIconButton}
          onClick={() => copy('command', step.command)}
          title={t('shellCopyCommand')}
          aria-label={t('shellCopyCommand')}
        >
          {copied === 'command' ? <IconCheckedOutline14 /> : <IconCopyOutline16 />}
        </button>
        {!wip ? (
          <span
            className={clsx(
              styles.shellDot,
              step.status === 'failed'
                ? styles.shellDotFail
                : step.status === 'stopped'
                  ? styles.shellDotStopped
                  : step.exitCode !== undefined && step.exitCode !== 0
                    ? styles.shellDotFail
                    : styles.shellDotOk
            )}
          />
        ) : null}
        <span className={clsx(styles.shellStatus, wip && styles.shimmer)}>
          {statusLabel}
          {step.exitCode !== undefined && step.exitCode !== 0 ? ` (exit ${step.exitCode})` : null}
        </span>
        <button
          type="button"
          className={styles.shellIconButton}
          onClick={() => setOpen((value) => !value)}
          aria-expanded={open}
          aria-label={t('shellToggle')}
        >
          {open ? <IconChevronDownOutline14 /> : <IconChevronRightOutline14 />}
        </button>
      </div>
      {open && output ? <pre className={styles.shellOutput}>{output}</pre> : null}
      {open && step.hasSpeed ? <ShellSpeed step={step} /> : null}
      {open && (fileName || hasTiming) ? (
        <div className={styles.shellFooter}>
          {fileName ? (
            <button
              type="button"
              className={styles.shellFile}
              onClick={() => copy('file', step.outputPath)}
              title={step.outputPath}
            >
              <IconPaperclipOutline16 />
              <span className={styles.shellFileName}>{fileName}</span>
            </button>
          ) : null}
          {copied === 'file' ? (
            <span className={styles.shellCopied}>{t('shellCopied')}</span>
          ) : null}
          {step.startedAt !== undefined ? (
            <span className={styles.shellMeta}>
              <span>{statusLabel}</span>
              <span className={styles.shellMetaSep}>|</span>
              <span>{formatClock(step.startedAt)}</span>
              {wip ? null : (
                <>
                  <span className={styles.shellMetaSep}>|</span>
                  <span title={`${elapsed.toFixed(2)}s`}>{friendlyDuration(elapsed)}</span>
                  <span className={styles.shellMetaSep}>|</span>
                  <span>{formatClock(step.startedAt + elapsed)}</span>
                  {step.memKb === undefined ? null : (
                    <>
                      <span className={styles.shellMetaSep}>|</span>
                      <span>
                        {t('shellMemory')} {formatMemory(step.memKb)}
                      </span>
                    </>
                  )}
                  {step.cpuSecs === undefined ? null : (
                    <>
                      <span className={styles.shellMetaSep}>|</span>
                      <span>
                        {t('shellCpu')} {step.cpuSecs.toFixed(2)}s
                      </span>
                    </>
                  )}
                </>
              )}
            </span>
          ) : null}
        </div>
      ) : null}
    </div>
  )
}

/** 耗时：5s / 1m20s */
const formatElapsed = (seconds: number) => {
  const total = Math.round(seconds)
  if (total < 60) {
    return `${total}s`
  }
  const minutes = Math.floor(total / 60)
  const rest = total % 60
  return rest ? `${minutes}m${rest}s` : `${minutes}m`
}

/** 耗时：1.2s / 12s / 1m20s；hover 时展示精确值 */
const friendlyDuration = (seconds: number) => {
  if (seconds < 10) {
    return `${seconds.toFixed(1)}s`
  }
  const total = Math.round(seconds)
  if (total < 60) {
    return `${total}s`
  }
  const minutes = Math.floor(total / 60)
  const rest = total % 60
  return rest ? `${minutes}m${rest}s` : `${minutes}m`
}

/** 峰值内存：KB -> 12.3MB / 1.20GB */
const formatMemory = (kb: number) => {
  const mb = kb / 1024
  return mb >= 1024 ? `${(mb / 1024).toFixed(2)}GB` : `${mb.toFixed(1)}MB`
}

/** 时刻：14:26:33 */
const formatClock = (epochSecs: number) =>
  new Date(epochSecs * 1000).toLocaleTimeString('zh-CN', { hour12: false })

/** 速度行：每秒输出字符数的折线，hover 显示「耗时 | 输出 | 时刻」 */
const ShellSpeed = ({ step }: { step: ShellStep }) => {
  const t = useTranslate()
  const { speed, speedStep } = step
  const [hover, setHover] = useState<number | null>(null)
  const peak = Math.max(0, ...speed)
  // 0 值贴底（y=23），峰值到顶部（y=4）；全是 0 时就贴着底边走
  const yOf = (value: number) =>
    23 - (peak > 0 ? (Math.max(0, Math.min(value, 255)) / peak) * 19 : 0)
  // 横轴最少铺 1 分钟：短命令只占左侧一段，不会被拉伸成“全宽波形”
  const span = Math.max((speed.length > 1 ? speed.length - 1 : 1) * speedStep, 60)
  const xOf = (index: number) => ((index * speedStep) / span) * 100
  const points =
    speed.length === 1
      ? `${xOf(0)},${yOf(speed[0])} ${xOf(0) + 0.6},${yOf(speed[0])}`
      : speed
          .map((value, index) => `${xOf(index).toFixed(2)},${yOf(value).toFixed(2)}`)
          .join(' ')
  const pick = (clientX: number, el: HTMLElement) => {
    if (speed.length === 0) {
      return null
    }
    const rect = el.getBoundingClientRect()
    const ratio = rect.width > 0 ? (clientX - rect.left) / rect.width : 0
    const index = Math.round((ratio * span) / speedStep)
    return Math.max(0, Math.min(index, speed.length - 1))
  }
  let tip: string | null = null
  if (hover !== null) {
    const elapsed = hover * speedStep
    const parts = [formatElapsed(elapsed), `${speed[hover]} 字/秒`]
    if (step.startedAt) {
      parts.push(formatClock(step.startedAt + elapsed))
    }
    tip = parts.join(' | ')
  }
  return (
    <div className={styles.shellSpeed}>
      <span>{t('shellSpeed')}</span>
      {speed.length > 0 ? (
        <div
          className={styles.shellSparkWrap}
          onMouseMove={(event) => setHover(pick(event.clientX, event.currentTarget))}
          onMouseLeave={() => setHover(null)}
        >
          <svg
            className={styles.shellSpark}
            viewBox="0 0 100 24"
            preserveAspectRatio="none"
            aria-hidden="true"
          >
            {hover !== null ? (
              <line
                className={styles.shellSparkGuide}
                x1={xOf(hover)}
                y1="0"
                x2={xOf(hover)}
                y2="24"
              />
            ) : null}
            <polygon
              className={styles.shellSparkArea}
              points={`${xOf(0)},24 ${points} ${xOf(Math.max(speed.length - 1, 0))},24`}
            />
            <polyline
              points={points}
              fill="none"
              stroke="currentColor"
              strokeWidth="1"
              vectorEffect="non-scaling-stroke"
            />
          </svg>
          {tip !== null ? (
            <span
              className={styles.shellTip}
              style={{ left: `${Math.min(88, Math.max(12, xOf(hover ?? 0)))}%` }}
            >
              {tip}
            </span>
          ) : null}
        </div>
      ) : (
        <span className={styles.shellSpeedEmpty}>{t('shellSpeedEmpty')}</span>
      )}
      {speed.length > 0 ? <span className={styles.shellSpeedPeak}>{peak}/s</span> : null}
    </div>
  )
}

const IconTerminalOutline16 = () => (
  <svg width="16" height="16" viewBox="0 0 16 16" fill="none" aria-hidden="true">
    <rect x="1.75" y="2.75" width="12.5" height="10.5" rx="2" stroke="currentColor" />
    <path
      d="M4.2 6.1 6 7.9 4.2 9.7M8 9.9h3.2"
      stroke="currentColor"
      strokeLinecap="round"
      strokeLinejoin="round"
    />
  </svg>
)

/** 工具行外壳：左侧图标，右侧可换行的内容 */
const ToolRow = ({
  icon,
  children,
  isLast,
}: {
  icon: ReactNode
  children: ReactNode
  isLast: boolean
}) => (
  <div className={clsx(styles.tool, !isLast && styles.withLine)}>
    <span className={clsx(styles.rowIcon, styles.toolIcon)}>{icon}</span>
    <div className={styles.toolBody}>{children}</div>
  </div>
)

const PageLink = ({ page, failedTip }: { page: PageItem; failedTip?: string }) => (
  <span
    className={clsx(
      styles.page,
      page.status === 'failed' || !page.url ? styles.pageFailed : styles.pageDone
    )}
  >
    {page.status === 'failed' ? (
      <Tooltip content={failedTip}>
        <span className={styles.pageText}>{page.title}</span>
      </Tooltip>
    ) : (
      <a className={styles.pageText} href={page.url} target="_blank" rel="noreferrer">
        {page.title}
      </a>
    )}
    <span className={styles.pageIcon}>
      <IconRightUpOutline14 />
    </span>
  </span>
)

/** 边想边搜打开的网页：「浏览 N 个页面」+ 最多 5 个页面 */
const OpenRow = ({
  step,
  sources,
  isLast,
}: {
  step: OpenStep
  sources: Source[]
  isLast: boolean
}) => {
  const t = useTranslate()
  const allFailed = step.pages.every((page) => page.status === 'failed')
  const count = step.pages.length
  const intro = t(count === 1 ? 'toolOpenOneIntro' : 'toolOpensIntro', { count })
  const panelEntry = `open-${step.pages[0]?.id}`
  return (
    <ToolRow
      icon={allFailed ? <IconBrowseWarningOutline16 /> : <IconBrowseOutline16 />}
      isLast={isLast}
    >
      {allFailed ? (
        t('toolOpenFail')
      ) : (
        <>
          <span className={styles.intro}>{intro}</span>
          {step.pages.slice(0, 5).map((page) => (
            <PageLink key={page.id} page={page} failedTip={t('toolOpenFailTooltip')} />
          ))}
          {count > 5 ? (
            <span
              className={styles.chip}
              onClick={() =>
                toggleSearchPanel(
                  panelEntry,
                  sources.filter((source) => step.pages.some((page) => page.url === source.url))
                )
              }
            >
              {t('toolOpenViewAll')}
            </span>
          ) : null}
        </>
      )}
    </ToolRow>
  )
}

/** 边想边搜的页内查找：「查找关键词」+ 关键词标签 */
const FindRow = ({ step, isLast }: { step: FindStep; isLast: boolean }) => {
  const t = useTranslate()
  const allFailed = step.patterns.every((item) => item.status === 'failed')
  return (
    <ToolRow
      icon={allFailed ? <IconBrowseWarningOutline16 /> : <IconBrowseOutline16 />}
      isLast={isLast}
    >
      {allFailed ? (
        t('toolFindFail')
      ) : (
        <>
          <span className={styles.intro}>{t('toolFindIntro')}</span>
          {step.patterns.map((item) => (
            <Tooltip
              key={item.id}
              content={item.status === 'failed' ? t('toolFindFailTooltip') : null}
            >
              <span className={clsx(styles.chip, item.status === 'failed' && styles.chipFailed)}>
                {item.status === 'wip' ? null : (
                  <span className={styles.chipIcon}>
                    {item.status === 'failed' ? <IconCloseFill14 /> : <IconCheckedOutline14 />}
                  </span>
                )}
                <span className={styles.chipText}>{item.pattern}</span>
              </span>
            </Tooltip>
          ))}
        </>
      )}
    </ToolRow>
  )
}

/** 阅读用户消息中的链接：视图只保留仍在读取的链接。 */
const ReadLinkRow = ({ step, isLast }: { step: ReadLinkStep; isLast: boolean }) => {
  const t = useTranslate()
  return (
    <ToolRow icon={<IconLinkOutline16 />} isLast={isLast}>
      <span className={clsx(styles.intro, styles.shimmer)}>{t('readingLink')}</span>
      {step.links.map((link) => (
        <PageLink key={link.id} page={link} />
      ))}
    </ToolRow>
  )
}
