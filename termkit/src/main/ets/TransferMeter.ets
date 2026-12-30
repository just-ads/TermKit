const WINDOW_MS: number = 2000

interface MeterSample {
  t: number
  d: number
}

const SIZE_UNITS: string[] = ['B', 'KB', 'MB', 'GB', 'TB']

function formatNumber(value: number): string {
  if (value < 10) {
    const r = Math.round(value * 10) / 10
    return Math.floor(r) === r ? `${r}` : r.toFixed(1)
  }
  return `${Math.round(value)}`
}

function formatSize(bytes: number): string {
  if (!(bytes > 0)) {
    return '0 B'
  }
  let value = bytes
  let idx = 0
  while (value >= 1024 && idx < SIZE_UNITS.length - 1) {
    value /= 1024
    idx++
  }
  return `${formatNumber(value)} ${SIZE_UNITS[idx]}`
}

function formatDuration(sec: number): string {
  const s = Math.max(1, Math.round(sec))
  if (s < 60) {
    return `${s}s`
  }
  if (s < 3600) {
    const m = Math.floor(s / 60)
    const r = s % 60
    return r === 0 ? `${m}m` : `${m}m${r}s`
  }
  const h = Math.floor(s / 3600)
  if (h >= 100) {
    return '>99h'
  }
  const m = Math.floor((s % 3600) / 60)
  return m === 0 ? `${h}h` : `${h}h${m}m`
}

/**
 * 单任务传输进度详情计算器（纯计算，无 UI / 定时器）。
 * 每任务一个实例；按近 2s 样本平滑速度并估算剩余时间。
 */
export class TransferMeter {
  private samples: MeterSample[] = []

  /**
   * @param done 已传输字节数
   * @param total 总字节数，-1 表示未知
   * @param nowMs 单调毫秒时间戳
   */
  update(done: number, total: number, nowMs: number): string {
    const safeDone = done > 0 ? done : 0
    const n = this.samples.length
    if (n === 0 || nowMs > this.samples[n - 1].t) {
      this.samples.push({ t: nowMs, d: safeDone })
      const cutoff = nowMs - WINDOW_MS
      while (this.samples.length > 2 && this.samples[0].t < cutoff) {
        this.samples.shift()
      }
    }

    const parts: string[] = []
    if (total > 0) {
      parts.push(`${formatSize(safeDone > total ? total : safeDone)} / ${formatSize(total)}`)
    } else {
      parts.push(formatSize(safeDone))
    }

    const speed = this.currentSpeed()
    if (speed !== undefined) {
      parts.push(`${formatSize(speed)}/s`)
      if (speed > 0 && total > 0 && safeDone < total) {
        parts.push(`剩余 ${formatDuration((total - safeDone) / speed)}`)
      }
    }
    return parts.join(' · ')
  }

  private currentSpeed(): number | undefined {
    const n = this.samples.length
    if (n < 2) {
      return undefined
    }
    const first = this.samples[0]
    const last = this.samples[n - 1]
    const dt = last.t - first.t
    if (dt <= 0) {
      return undefined
    }
    const dd = last.d - first.d
    return dd > 0 ? dd / (dt / 1000) : 0
  }
}
