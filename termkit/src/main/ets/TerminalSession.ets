import { LocalConsole } from './LocalConsole';

export interface NativeSession {
  terminalPort: Object;
  dispose(): void;
}

export interface SessionFactory {
  createSession(): NativeSession;
}

export class TerminalSession {
  readonly local: LocalConsole = new LocalConsole();
  private native?: NativeSession;
  private owner?: Object;
  // Membership survives view teardown, even for a tab that has never rendered.
  private group?: Object;
  private onGroupDispose?: () => void;
  private disposed: boolean = false;

  get isDisposed(): boolean {
    return this.disposed;
  }

  get isAttached(): boolean {
    return this.owner !== undefined;
  }

  joinGroup(surface: Object, onDispose: () => void): void {
    if (this.disposed) throw new Error('终端会话已释放，不能加入窗口');
    if (this.group) throw new Error('终端会话已属于一个窗口，请先移出');
    if (this.owner) throw new Error('终端会话已挂载，请先卸载原视图');
    this.group = surface;
    this.onGroupDispose = onDispose;
  }

  leaveGroup(surface: Object): void {
    if (this.group !== surface) throw new Error('终端会话不属于当前窗口');
    this.group = undefined;
    this.onGroupDispose = undefined;
  }

  transferGroup(from: Object, to: Object, onDispose: () => void): void {
    if (this.disposed) throw new Error('终端会话已释放，不能移动');
    if (this.group !== from) throw new Error('终端会话不属于当前窗口');
    this.group = to;
    this.onGroupDispose = onDispose;
  }

  attach(owner: Object, context: SessionFactory, surface?: Object): NativeSession {
    if (this.disposed) throw new Error('终端会话已释放，不能再次挂载');
    if (this.group && this.group !== surface) throw new Error('终端会话只能挂载到所属窗口');
    if (this.owner !== undefined && this.owner !== owner) {
      throw new Error('终端会话已挂载到其他视图，不能同时挂载多个视图');
    }
    if (!this.native) this.native = context.createSession();
    this.owner = owner;
    return this.native;
  }

  detach(owner: Object): void {
    if (this.owner !== owner) return;
    this.local.invalidateCompletion();
    this.owner = undefined;
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    try {
      this.onGroupDispose?.();
    } finally {
      this.local.dispose();
      this.owner = undefined;
      const native = this.native;
      this.native = undefined;
      native?.dispose();
    }
  }
}
