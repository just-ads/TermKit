import { systemDateTime } from '@kit.BasicServicesKit'
import { TransferMeter } from './TransferMeter'

export interface LocalCommandResult {
  message: string;
  input?: string;
}

export interface TransferReporter {
  start: (upload: boolean, name: string, cancel: () => boolean) => void
  progress: (done: number, total: number) => void
}

export type FileCommandHandler = (command: string, reporter: TransferReporter) => Promise<LocalCommandResult>

export type PathCompleter = (command: string, current: () => boolean) => Promise<LocalCommandResult>

@Observed
export class LocalConsole {
  localMode: boolean = false
  input: string = ''
  lines: string[] = []
  cursor: number = 0
  transferTitle: string = ''
  transferDetail: string = ''
  transferPercent: number = -1
  cancelStatus: string = ''
  private cancelTask?: () => boolean

  private readonly commands: string[] = ['help', 'clear', 'exit', 'push', 'pull']
  private history: string[] = []
  private position: number = 0
  private draft: string = ''
  private draftCursor: number = 0
  private entered: boolean = false
  private busy: boolean = false
  private completing: boolean = false
  private completionEpoch: number = 0
  private edit: number = 0
  private request: number = 0
  private disposed: boolean = false

  enter(): void {
    if (this.entered) return
    this.entered = true
    this.lines = [
      '本地命令区，输入不会发给 SSH。',
      'help 查看帮助，clear 清屏，exit 退出。'
    ]
    this.resetInput()
  }

  dispose(): void {
    this.disposed = true
    this.cancelTask = undefined
    this.request += 1
    this.busy = false
  }

  private resetInput(): void {
    this.input = ''
    this.cursor = 0
    this.position = this.history.length
    this.draft = ''
    this.draftCursor = 0
  }

  private describe(command: string): string {
    switch (command) {
      case 'help':
        return 'help [命令名]：查看命令列表或指定命令的帮助。'
      case 'clear':
        return 'clear：清屏，保留命令历史。'
      case 'exit':
        return 'exit：退出本地命令区。'
      case 'push':
        return 'push：回车选文件后追加远端绝对路径，Tab 补全；以 / 结尾表示目录，含空格无需引号。同名时询问，push -f 或 push --force 直接覆盖普通文件。'
      case 'pull':
        return 'pull /远端文件：Tab 补全路径，回车选择保存位置；含空格无需引号。'
      default:
        return `未知命令：${command}。输入 help 查看帮助。`
    }
  }

  private finishCommand(id: number, result: LocalCommandResult): void {
    if (this.disposed || id !== this.request) return
    this.busy = false
    this.cancelTask = undefined
    this.transferTitle = ''
    this.cancelStatus = ''
    const output = result.message.length > 0 ? result.message.split(/\r?\n/) : []
    this.lines = this.lines.concat(output).slice(-100)
    const input = result.input
    if (input !== undefined && input.length > 0) {
      if (this.input.length > 0) {
        this.lines = this.lines.concat([input]).slice(-100)
        return
      }
      this.input = input
      this.cursor = this.input.length
      this.position = this.history.length
      this.draft = ''
      this.draftCursor = 0
    }
  }

  cancelTransfer(): void {
    if (!this.cancelTask) return
    const accepted = this.cancelTask()
    this.cancelTask = undefined
    this.cancelStatus = accepted ? '正在取消' : '正在结束'
  }

  submit(onFileCommand?: FileCommandHandler): boolean {
    if (this.busy) {
      if (this.input.trim() === 'exit') {
        this.resetInput()
        return true
      }
      return false
    }
    const raw = this.input
    const command = raw.trim()
    if (this.completing && /^(push|pull)(\s|$)/.test(command)) {
      this.lines = this.lines.concat(['正在查询目录，请稍后再提交。']).slice(-100)
      return false
    }
    this.edit++
    if (command.length > 0) {
      this.history.push(raw)
      if (this.history.length > 50) {
        this.history.shift()
      }
    }
    this.resetInput()
    if (command === 'clear') {
      this.lines = []
      return false
    }

    const output: string[] = [`TermKit > ${raw}`]
    const parts = command.split(/\s+/)
    if (command === 'help') {
      for (const name of this.commands) {
        output.push(this.describe(name))
      }
    } else if (parts[0] === 'help') {
      output.push(this.describe(parts.slice(1).join(' ')))
    } else if ((parts[0] === 'push' || parts[0] === 'pull') && onFileCommand) {
      this.lines = this.lines.concat(output).slice(-100)
      const id = ++this.request
      this.busy = true
      this.runCommand(id, raw, onFileCommand)
      return false
    } else if (parts[0] === 'push' || parts[0] === 'pull') {
      output.push(this.describe(parts[0]))
    } else if (command !== '' && command !== 'exit') {
      output.push(this.describe(command))
    }
    this.lines = this.lines.concat(output).slice(-100)
    return command === 'exit'
  }

  private async runCommand(id: number, raw: string, handler: FileCommandHandler): Promise<void> {
    let meter: TransferMeter
    const current = (): boolean => !this.disposed && this.busy && id === this.request
    const progress = (done: number, total: number): void => {
      if (!current()) return
      this.transferDetail = meter.update(done, total, systemDateTime.getUptime(systemDateTime.TimeType.STARTUP, false))
      this.transferPercent = total > 0 ? Math.min(100, Math.floor(done * 100 / total)) : -1
    }
    let result: LocalCommandResult
    try {
      result = await handler(raw, {
        start: (upload: boolean, name: string, cancel: () => boolean): void => {
          if (!current()) return
          meter = new TransferMeter()
          this.cancelStatus = ''
          this.cancelTask = cancel
          this.transferTitle = `${upload ? '↑' : '↓'} ${name}`
          progress(0, -1)
        },
        progress: progress
      })
    } catch {
      result = { message: '文件命令执行失败，请重试。' }
    }
    this.finishCommand(id, result)
  }

  private recall(direction: number): void {
    const next = this.position + direction
    if (next < 0 || next > this.history.length) {
      return
    }
    if (this.position === this.history.length) {
      this.draft = this.input
      this.draftCursor = this.cursor
    }
    this.position = next
    if (next === this.history.length) {
      this.input = this.draft
      this.cursor = this.draftCursor
    } else {
      this.input = this.history[next]
      this.cursor = this.input.length
    }
  }

  invalidateCompletion(): void {
    this.edit++
    this.completionEpoch++
    this.completing = false
  }

  private async completeRemote(handler: PathCompleter): Promise<void> {
    const epoch = this.completionEpoch
    const version = this.edit
    const current = (): boolean => !this.disposed && version === this.edit
    this.completing = true
    try {
      const result = await handler(this.input, current)
      if (!current()) return
      if (result.message) this.lines = this.lines.concat([result.message]).slice(-100)
      if (result.input !== undefined) {
        this.input = result.input
        this.cursor = this.input.length
      }
    } catch {
      if (current()) this.lines = this.lines.concat(['远端路径补全失败，请重试。']).slice(-100)
    } finally {
      if (epoch === this.completionEpoch) this.completing = false
    }
  }

  private complete(handler?: PathCompleter): void {
    const prefix = this.input.slice(0, this.cursor)
    if (!prefix || this.cursor !== this.input.length) {
      return
    }
    if (handler && /^\s*(push|pull)\s/.test(prefix)) {
      if (!this.busy && !this.completing) this.completeRemote(handler)
      return
    }
    const matches = this.commands.filter((name: string) => name.startsWith(prefix))
    if (matches.length === 1) {
      this.input = matches[0]
      this.cursor = this.input.length
    } else if (matches.length > 1) {
      this.lines = this.lines.concat([matches.join('  ')]).slice(-100)
    }
  }

  private previous(): number {
    const last = this.input.charCodeAt(this.cursor - 1)
    const first = this.input.charCodeAt(this.cursor - 2)
    const pair = first >= 0xD800 && first <= 0xDBFF && last >= 0xDC00 && last <= 0xDFFF
    return Math.max(0, this.cursor - (pair ? 2 : 1))
  }

  key(data: string, handler?: PathCompleter): void {
    if (data !== '\t') this.edit++
    switch (data) {
      case '\x1b[A':
        this.recall(-1)
        return
      case '\x1b[B':
        this.recall(1)
        return
      case '\x1b[D':
        this.cursor = this.previous()
        return
      case '\x1b[C':
        if (this.cursor < this.input.length) {
          const code = this.input.codePointAt(this.cursor)
          this.cursor += code !== undefined && code > 0xFFFF ? 2 : 1
        }
        return
      case '\t':
        this.complete(handler)
        return
    }
    if (/^\x7f+$/.test(data)) {
      const end = this.cursor
      for (let i = 0; i < data.length && this.cursor > 0; i++) {
        this.cursor = this.previous()
      }
      this.input = this.input.slice(0, this.cursor) + this.input.slice(end)
      return
    }
    if (/[\x00-\x1f\x7f-\x9f\u2028\u2029]/.test(data)) {
      this.lines = this.lines.concat(['本地命令仅支持单行文本。']).slice(-100)
      return
    }
    if (this.input.length + data.length > 4096) {
      this.lines = this.lines.concat(['命令过长，请分段输入。']).slice(-100)
      return
    }
    this.input = this.input.slice(0, this.cursor) + data + this.input.slice(this.cursor)
    this.cursor += data.length
  }
}
