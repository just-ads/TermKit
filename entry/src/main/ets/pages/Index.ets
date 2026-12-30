import { KeyboardAvoidMode, window } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { inputMethod } from '@kit.IMEKit';
import { picker } from '@kit.CoreFileKit';
import { LocalCommandResult, TerminalView, TransferReporter } from 'termkit';
import { FileCommands } from '../FileCommands';
import { SshConnection, write, port } from 'sshkit';
import { attachSsh } from 'libsession.so';
@Entry
@Component
struct Index {
  @State private session: SshConnection = new SshConnection(
    () => this.getUIContext().getHostContext() as common.UIAbilityContext,
    () => { this.showTerminalKeyboard = undefined; this.fileCommands = undefined; },
    (message: string) => this.getUIContext().getPromptAction().showToast({ message: message })
  );
  @State private keyboard: boolean = false;
  private main?: window.Window;
  private showTerminalKeyboard?: () => void;
  private fileCommands?: FileCommands;

  private keepScreenOn(enabled: boolean): void {
    this.main?.setWindowKeepScreenOn(enabled).catch((error: Error) => {
      console.error(`TermKit keep screen on (${enabled}) failed: ${error.message}`);
    });
  }

  onPageShow(): void {
    this.keepScreenOn(true);
    this.session.foreground();
  }

  onPageHide(): void {
    this.keepScreenOn(false);
    this.session.background();
  }

  private keyboardChanged = (height: number): void => {
    this.keyboard = height > 0;
  };
  private previousAvoidMode: KeyboardAvoidMode = KeyboardAvoidMode.OFFSET;

  aboutToAppear(): void {
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    this.main = context.windowStage.getMainWindowSync();
    this.main.on('keyboardHeightChange', this.keyboardChanged);
    this.previousAvoidMode = this.getUIContext().getKeyboardAvoidMode();
    this.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
  }

  aboutToDisappear(): void {
    this.session.dispose();
    this.main?.off('keyboardHeightChange', this.keyboardChanged);
    this.getUIContext().setKeyboardAvoidMode(this.previousAvoidMode);
  }

  onBackPress(): boolean {
    if (!this.keyboard) {
      if (this.session.phase === 'idle') return false;
      this.session.stop('');
      return true;
    }
    inputMethod.getController().hideTextInput().catch((error: Error) => {
      console.error(`Terminal keyboard hide failed: ${error.message}`);
    });
    return true;
  }

  private showUnavailable(): void {
    this.getUIContext().getPromptAction().showToast({ message: '终端未就绪或正忙，请稍后重试' });
  }

  private commandsFor(id: number): FileCommands | undefined {
    if (id !== this.session.generation || this.session.phase !== 'ready') return undefined;
    if (!this.fileCommands) this.fileCommands = new FileCommands(this.session, this.getUIContext());
    return this.fileCommands;
  }

  @Builder
  private terminal(id: number) {
    Column() {
      Stack() {
        TerminalView({
          showShortcuts: true,
          keyboardVisible: this.keyboard,
          onFileCommand: async (command: string, reporter: TransferReporter): Promise<LocalCommandResult> => {
            const files = this.commandsFor(id);
            if (!files) return { message: 'SSH 连接已断开。' };
            return files.execute(command, reporter);
          },
          onPathComplete: async (command: string, current: () => boolean): Promise<LocalCommandResult> => {
            const files = this.commandsFor(id);
            if (!files) return { message: 'SSH 连接已断开。' };
            return files.complete(command, current);
          },
          onReady: (context: Object, showKeyboard: () => void) => {
            if (id !== this.session.generation || this.session.phase !== 'ready') return;
            try {
              attachSsh(context, port());
              this.showTerminalKeyboard = showKeyboard;
            } catch {
              this.session.stop('终端绑定失败');
            }
          },
          onInput: (data: string) => {
            if (id !== this.session.generation || this.session.phase !== 'ready') return;
            try {
              if (!write(data)) this.showUnavailable();
            } catch {
              this.session.stop('SSH 写入失败');
            }
          }
        })
      }
      .width('100%')
      .layoutWeight(1)
      .clip(true)

      if (!this.keyboard) {
        Row({ space: 8 }) {
          Button('键盘')
            .focusable(false)
            .accessibilityText('唤起终端键盘')
            .onClick(() => this.showTerminalKeyboard?.())
          Blank()
          Button('断开').onClick(() => this.session.stop(''))
        }
        .width('100%')
        .padding(8)
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Color.Black)
  }

  @Builder
  private verifyDialog(id: number) {
    Stack() {
      Scroll() {
        Column({ space: 16 }) {
          Text('首次连接：核对主机指纹').fontSize(20).fontWeight(FontWeight.Bold)
          Text(`主机：${this.session.host}  端口：${this.session.portText}\n请通过可信渠道核对以下 SHA256 指纹，仅在完全一致时确认。`)
          Text(this.session.fingerprint).wordBreak(WordBreak.BREAK_ALL).copyOption(CopyOptions.LocalDevice)
          Button('指纹一致，保存并连接').onClick(() => { this.session.trust(id); })
          Button('取消').onClick(() => { if (id === this.session.generation) this.session.stop(''); })
        }.padding(24).backgroundColor($r('sys.color.ohos_id_color_background')).borderRadius(20)
      }.constraintSize({ maxWidth: 440, maxHeight: '90%' })
    }.width('100%').height('100%').padding(20).backgroundColor('#66000000')
  }

  private async pickPrivateKey(): Promise<void> {
    this.session.edited = true;
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const options = new picker.DocumentSelectOptions();
      options.maxSelectNumber = 1;
      const uris = await new picker.DocumentViewPicker(context).select(options);
      if (uris.length === 0) return;
      await this.session.importPrivateKey(uris[0]);
    } catch {
      this.getUIContext().getPromptAction().showToast({ message: '无法选择私钥，请重试' });
    }
  }

  build() {
    Stack() {
      if (this.session.phase === 'ready') {
        this.terminal(this.session.generation)
      } else {
        Scroll() {
          Column({ space: 16 }) {
            Text('SSH 连接').fontSize(24).fontWeight(FontWeight.Bold)
            TextInput({ placeholder: '主机名或 IP', text: this.session.host })
              .onChange((value: string) => {
                if (value === this.session.host) return;
                this.session.edited = true;
                this.session.host = value;
              })
            TextInput({ placeholder: '端口', text: this.session.portText }).type(InputType.Number)
              .onChange((value: string) => {
                if (value === this.session.portText) return;
                this.session.edited = true;
                this.session.portText = value;
              })
            TextInput({ placeholder: '用户名', text: this.session.user })
              .onChange((value: string) => {
                if (value === this.session.user) return;
                this.session.edited = true;
                this.session.user = value;
              })
            Row({ space: 12 }) {
              Button('密码').layoutWeight(1).buttonStyle(this.session.useKey ? ButtonStyleMode.NORMAL : ButtonStyleMode.EMPHASIZED)
                .onClick(() => this.session.selectAuth(false))
              Button('私钥').layoutWeight(1).buttonStyle(this.session.useKey ? ButtonStyleMode.EMPHASIZED : ButtonStyleMode.NORMAL)
                .onClick(() => this.session.selectAuth(true))
            }.width('100%')
            if (this.session.useKey) {
              Button(this.session.keySelected ? '已选择新私钥，重新选择' :
                (this.session.hasSavedKey ? '更换已保存的私钥' : '选择私钥文件'))
                .width('100%').onClick(() => { this.pickPrivateKey(); })
              TextInput({ placeholder: '私钥口令（可选）', text: this.session.passphrase }).type(InputType.Password)
                .showPasswordIcon(false).enableAutoFill(false).onChange((value: string) => {
                  if (value === this.session.passphrase) return;
                  this.session.edited = true;
                  this.session.passphrase = value;
                })
              if (this.session.keyRejected) {
                Text('请输入新口令或更换私钥。留空将尝试无口令登录。').fontSize(13)
              } else if (this.session.canUseSaved) {
                Text('口令留空时使用已保存的口令。').fontSize(13)
              }
              Text('登录成功后在本机安全保存最近一次连接、私钥和口令，启动和回到前台时自动连接。').fontSize(13)
            } else {
              TextInput({ placeholder: '密码', text: this.session.password }).type(InputType.Password)
                .showPasswordIcon(false).enableAutoFill(false).onChange((value: string) => {
                  if (value === this.session.password) return;
                  this.session.edited = true;
                  this.session.password = value;
                })
              Text('登录成功后在本机安全保存最近一次连接，启动和回到前台时自动连接。').fontSize(13)
            }
            if (this.session.message) {
              Text(this.session.message).wordBreak(WordBreak.BREAK_ALL)
            }
            Button(this.session.canUseSaved ? (this.session.useKey ? '使用已保存的私钥连接' : '使用已保存的密码连接') : '连接')
              .width('100%').enabled(!this.session.blocked)
              .onClick(() => {
                this.session.submit();
              })
            if (this.session.hasLogin) {
              Button('忘记连接').onClick(() => this.session.forget())
            }
          }.padding(24).constraintSize({ maxWidth: 480 })
        }.enabled(this.session.phase === 'idle' && !this.session.saving && !this.session.busy)
        if (this.session.phase === 'verify') {
          this.verifyDialog(this.session.generation)
        } else if (this.session.phase === 'connecting' || this.session.saving) {
          Column({ space: 16 }) {
            Text(this.session.saving ? '正在保存主机指纹…' : '正在连接…').fontColor(Color.White)
            if (this.session.phase === 'connecting') {
              Button('取消').onClick(() => this.session.stop(''))
            }
          }.width('100%').height('100%').justifyContent(FlexAlign.Center).backgroundColor('#CC000000')
        }
      }
    }.width('100%').height('100%')
  }
}
