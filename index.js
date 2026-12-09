// dsh-donsole —— 把 donsole 的用法注册成 DSH 技能。
//
// 插件只做一件事：让每个会话的 agent 自动拿到 donsole 的操作手册
// （跑命令、看屏幕、读输出流、进度/任务上报、ssh 里注入）。
// 终端本身是 bin/donsole（守护进程 + 客户端）和 src/ 里的 Qt 窗口。
import { readFileSync } from 'node:fs'
import { fileURLToPath } from 'node:url'

const packageDir = fileURLToPath(new URL('.', import.meta.url))
const skillContent = readFileSync(new URL('./SKILL.md', import.meta.url), 'utf8')

export const name = 'donsole'

// 依赖技能注册表；没有挂载 skills 服务时插件保持未激活，不影响其它功能。
export const inject = ['skills']

export function apply(ctx) {
  const dispose = ctx.skills.register({
    name: 'donsole',
    description:
      'Shared terminal between the user and the agent: run commands in the same pty the user is watching, read the screen and the output stream, and inject input into foreground programs such as ssh or vim.',
    whenToUse:
      'Use whenever output, progress, or a result should be shown to the user in their own terminal; before privileged or destructive commands (sudo, installing packages, deleting data, touching $HOME or credentials); and for multi-step tasks longer than about a minute.',
    content: skillContent,
    resourceBase: { kind: 'directory', path: packageDir },
  })
  return dispose
}
