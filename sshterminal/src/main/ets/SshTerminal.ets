import { common } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { SshConnection } from '@just-ads/sshkit';
import { LocalCommandResult, TerminalSession, TerminalView, TransferReporter } from '@just-ads/termkit';
import { attachSsh } from 'libsession.so';
import { FileCommands } from './FileCommands';

export interface SshConnectOptions {
  host: string;
  port?: number;
  username: string;
  password: string;
}

interface MountedSession {
  session: SshConnection;
  main: window.Window;
}

// Keep binding private to this module. Each controller owns at most one mounted view.
const bindings = new WeakMap<SshController, MountedSession>();

export class SshController {
  /** 在 SshTerminal.onAppear 或之后调用。替换当前连接；true 仅表示已开始连接，并非认证成功。 */
  connect(options: SshConnectOptions): boolean {
    const binding = bindings.get(this);
    if (!binding) return false;
    const session = binding.session;
    if (session.busy || session.saving || session.blocked) return false;
    if (session.phase !== 'idle') session.stop('');
    if (session.blocked) return false;
    session.host = options.host;
    session.portText = String(options.port ?? 22);
    session.user = options.username;
    session.password = options.password;
    session.foreground();
    session.submit();
    // Invalid input does not start an attempt or consume the password.
    session.password = '';
    // onAppear can precede the first WINDOW_SHOWN event.
    if (!binding.main.isWindowShowing()) session.background();
    return session.phase === 'connecting';
  }

  /** true 表示输入已入队；未挂载、未就绪或队列已满时返回 false。 */
  write(data: string): boolean {
    const session = bindings.get(this)?.session;
    if (!session) return false;
    try {
      return session.write(data);
    } catch {
      session.stop('SSH 写入失败');
      return false;
    }
  }

  /** 取消连接或断开当前会话；可重复调用，无返回值。 */
  disconnect(): void {
    bindings.get(this)?.session.stop('');
  }
}

@Component
export struct SshTerminal {
  @Require controller: SshController;
  @Prop showShortcuts: boolean = true;
  @Prop enableFileTransfer: boolean = false;
  @State private keyboard: boolean = false;
  @State private session: SshConnection = new SshConnection(
    () => this.getUIContext().getHostContext() as common.UIAbilityContext,
    () => this.releaseTerminal(),
    (message: string) => this.getUIContext().getPromptAction().showToast({ message: message }));
  private main?: window.Window;
  private terminalSession?: TerminalSession;
  private attached: boolean = false;
  private showKeyboard?: () => void;
  private files?: FileCommands;

  private keyboardChanged = (height: number): void => {
    this.keyboard = height > 0;
  };

  private windowChanged = (event: window.WindowEventType): void => {
    if (event === window.WindowEventType.WINDOW_HIDDEN) this.session.background();
    else if (event === window.WindowEventType.WINDOW_SHOWN) this.session.foreground();
  };

  aboutToAppear(): void {
    if (bindings.has(this.controller)) {
      this.session.dispose();
      throw new Error('同一个 SshController 不能同时绑定多个 SshTerminal');
    }
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    const main = context.windowStage.getMainWindowSync();
    this.main = main;
    this.keyboardChanged(main.getWindowAvoidArea(window.AvoidAreaType.TYPE_KEYBOARD).bottomRect.height);
    main.on('keyboardHeightChange', this.keyboardChanged);
    main.on('windowEvent', this.windowChanged);
    if (main.isWindowShowing()) this.session.foreground();
    bindings.set(this.controller, { session: this.session, main: main });
  }

  aboutToDisappear(): void {
    const main = this.main;
    this.main = undefined;
    if (bindings.get(this.controller)?.session === this.session) bindings.delete(this.controller);
    try {
      main?.off('keyboardHeightChange', this.keyboardChanged);
      main?.off('windowEvent', this.windowChanged);
    } finally {
      this.session.dispose();
    }
  }

  private releaseTerminal(): void {
    const terminal = this.terminalSession;
    this.terminalSession = undefined;
    this.attached = false;
    this.showKeyboard = undefined;
    this.files = undefined;
    terminal?.dispose();
  }

  private readyTerminal(): TerminalSession {
    if (!this.terminalSession) this.terminalSession = new TerminalSession();
    return this.terminalSession;
  }

  private current(id: number, terminal: TerminalSession): boolean {
    return !!this.main && terminal === this.terminalSession &&
      id === this.session.generation && this.session.phase === 'ready';
  }

  private commands(id: number, terminal: TerminalSession): FileCommands | undefined {
    if (!this.enableFileTransfer || !this.current(id, terminal)) return undefined;
    if (!this.files) {
      this.files = new FileCommands(this.session, this.getUIContext(),
        () => this.current(id, terminal) && !!this.main?.isWindowShowing());
    }
    return this.files;
  }

  @Builder
  private terminal(id: number, terminal: TerminalSession) {
    Stack() {
      TerminalView({
        session: terminal,
        showShortcuts: this.showShortcuts,
        keyboardVisible: this.keyboard,
        onReady: (context: Object, show: () => void) => {
          if (!this.current(id, terminal)) return;
          try {
            if (!this.attached) {
              attachSsh(context, this.session.port());
              this.attached = true;
            }
            this.showKeyboard = show;
          } catch {
            this.session.stop('无法绑定 SSH 终端，请重新连接');
          }
        },
        onSessionError: () => {
          if (this.current(id, terminal)) this.session.stop('终端挂载失败，请重新连接');
        },
        onInput: (data: string) => {
          if (!this.current(id, terminal)) return;
          if (!this.controller.write(data) && this.current(id, terminal)) {
            this.getUIContext().getPromptAction().showToast({ message: '终端正忙，输入未发送' });
          }
        },
        onFileCommand: async (command: string, reporter: TransferReporter): Promise<LocalCommandResult> => {
          const files = this.commands(id, terminal);
          if (!files) return { message: '文件传输未启用或 SSH 已断开。' };
          return files.execute(command, reporter);
        },
        onPathComplete: async (command: string, current: () => boolean): Promise<LocalCommandResult> => {
          const files = this.commands(id, terminal);
          if (!files) return { message: '文件传输未启用或 SSH 已断开。' };
          return files.complete(command, current);
        }
      })
    }.width('100%').layoutWeight(1).clip(true)
    if (!this.keyboard) {
      Row() {
        Button('键盘').focusable(false).accessibilityText('唤起终端键盘').onClick(() => {
          if (this.current(id, terminal)) this.showKeyboard?.();
        })
        Blank()
        Button('断开').onClick(() => {
          if (this.current(id, terminal)) this.controller.disconnect();
        })
      }.width('100%').padding(8).backgroundColor(Color.Black)
    }
  }

  @Builder
  private verify(id: number) {
    Scroll() {
      Column({ space: 16 }) {
        Text('首次连接：核对主机指纹').fontSize(20).fontWeight(FontWeight.Bold)
        Text(`主机：${this.session.host}  端口：${this.session.portText}\n请通过可信渠道核对以下 SHA256 指纹，仅在完全一致时确认。`)
        Text(this.session.fingerprint).wordBreak(WordBreak.BREAK_ALL).copyOption(CopyOptions.LocalDevice)
        Button('指纹一致，保存并连接').onClick(() => { this.session.trust(id); })
        Button('取消').onClick(() => {
          if (id === this.session.generation && this.session.phase === 'verify') this.session.stop('');
        })
      }.padding(24)
    }.constraintSize({ maxWidth: 440, maxHeight: '100%' })
  }

  build() {
    Column({ space: 8 }) {
      // Capture the displayed generation, even if reconnects coalesce into one UI update.
      ForEach([this.session.generation], (id: number) => {
        if (this.session.phase === 'ready') {
          this.terminal(id, this.readyTerminal())
        } else if (this.session.phase === 'verify') {
          this.verify(id)
        } else if (this.session.phase === 'connecting') {
          Text(this.session.saving ? '正在保存主机指纹…' : '正在连接…')
          Button('取消').onClick(() => {
            if (id === this.session.generation && this.session.phase === 'connecting') this.session.stop('');
          })
        } else {
          Text(this.session.message || 'SSH 未连接')
        }
      }, (id: number) => String(id))
    }.width('100%').height('100%').justifyContent(FlexAlign.Center)
  }
}
