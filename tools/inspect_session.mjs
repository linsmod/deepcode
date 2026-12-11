const BASE = 'http://127.0.0.1:8899'
const sid = process.argv[2]
const h = await (await fetch(
  BASE + '/api/v0/chat/history_messages?chat_session_id=' + encodeURIComponent(sid)
)).json()
const d = h?.data?.biz_data
if (!d) {
  console.log('session not found / empty')
  process.exit(0)
}
const s = d.chat_session ?? {}
console.log('title =', s.title, '| current =', s.current_message_id, '| updated =', s.updated_at, '| inserted =', s.inserted_at)
const msgs = d.chat_messages ?? []
console.log('messages =', msgs.length)
for (const m of msgs) {
  const t = new Date((m.createdAt ?? (m.inserted_at ?? 0) * 1000)).toISOString()
  if (m.role === 'user') {
    console.log(`USER  ${m.message_id} parent=${m.parent_id ?? '-'} at=${t}\n      "${(m.content ?? '').slice(0, 80)}"`)
    continue
  }
  const blocks = m.blocks ?? []
  console.log(`ASST  ${m.message_id} status=${m.status} parent=${m.parent_id ?? '-'} at=${t} blocks=${blocks.length}`)
  for (const b of blocks) {
    if (b.type === 'text') console.log(`   text(${(b.text ?? '').length}): ${(b.text ?? '').slice(0, 60)}`)
    else if (b.type === 'thinking') console.log(`   thinking(${(b.thinking ?? '').length}): ${(b.thinking ?? '').slice(0, 40)}`)
    else if (b.type === 'server_tool_use') console.log(`   tool: ${b.input?.command}`)
    else if (b.type === 'shell_tool_result') {
      const c = b.content ?? {}
      console.log(`   result: ${c.status} exit=${c.exit_code} task=${c.task_id} out=${(c.output ?? '').length} speed=${(c.tco_speed ?? []).length} elapsed=${c.elapsed_secs}`)
      if (c.output) console.log('     out tail:', JSON.stringify((c.output ?? '').slice(-100)))
    }
  }
}
