import { TerminalSession } from './TerminalSession';
import { TerminalSurfaceController } from './TerminalView';

export class TerminalViewController {
  readonly surface: TerminalSurfaceController = new TerminalSurfaceController(() => this.activeSession);
  private list: TerminalSession[] = [];
  private current?: TerminalSession;
  private onChange?: () => void;
  private disposed: boolean = false;

  constructor(onChange?: () => void) {
    this.onChange = onChange;
  }

  get sessions(): TerminalSession[] {
    return this.list.slice();
  }

  get activeSession(): TerminalSession | undefined {
    return this.current;
  }

  addSession(session: TerminalSession): void {
    if (this.disposed) throw new Error('终端视图控制器已释放，不能添加会话');
    session.joinGroup(this.surface, () => {
      this.removeSession(session);
    });
    this.list.push(session);
    if (this.list.length === 1) {
      this.current = session;
      this.surface.prepare(this.current);
    }
    this.onChange?.();
  }

  activate(session: TerminalSession): void {
    if (this.disposed) throw new Error('终端视图控制器已释放，不能切换会话');
    if (this.list.indexOf(session) < 0) throw new Error('终端会话不属于当前视图');
    if (this.current === session) return;
    this.current = session;
    this.surface.prepare(this.current);
    this.onChange?.();
  }

  focus(): void {
    if (this.disposed) throw new Error('终端视图控制器已释放，不能聚焦终端');
    if (this.list.length === 0) throw new Error('终端视图没有会话，不能聚焦终端');
    this.surface.focus();
  }

  get hasFocus(): boolean {
    return this.surface.hasFocus;
  }

  moveSession(session: TerminalSession, target: TerminalViewController): void {
    if (this.disposed) throw new Error('终端视图控制器已释放，不能移动会话');
    if (target.disposed) throw new Error('目标终端视图控制器已释放，不能接收会话');
    if (target === this) throw new Error('不能将终端会话移动到当前视图');
    const index = this.list.indexOf(session);
    if (index < 0) throw new Error('终端会话不属于当前视图');
    if (target.list.indexOf(session) >= 0) throw new Error('终端会话已属于目标视图');
    session.transferGroup(this.surface, target.surface, () => {
      target.removeSession(session);
    });
    target.list.push(session);
    target.current = session;
    // Revoke the source binding before the target can prepare this same VT.
    this.removeAt(index);
    target.surface.prepare(session);
    target.focus();
    try {
      this.onChange?.();
    } finally {
      target.onChange?.();
    }
  }

  private removeAt(index: number): void {
    const wasActive = this.current === this.list[index];
    this.list.splice(index, 1);
    if (!wasActive) return;
    this.current = this.list.length === 0 ? undefined : this.list[Math.min(index, this.list.length - 1)];
    this.surface.prepare(this.current);
  }

  removeSession(session: TerminalSession): boolean {
    if (this.disposed) return false;
    const index = this.list.indexOf(session);
    if (index < 0) return false;
    session.leaveGroup(this.surface);
    this.removeAt(index);
    this.onChange?.();
    return true;
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    const removed = this.list;
    this.list = [];
    const notify = this.onChange;
    this.onChange = undefined;
    this.current = undefined;
    for (const session of removed) session.leaveGroup(this.surface);
    if (removed.length === 0) return;
    this.surface.prepare(undefined);
    notify?.();
  }
}
