import { KeyboardAvoidMode, window } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { SshWorkspace, SshWorkspaceController } from '@just-ads/ssh-terminal';

@Entry
@Component
struct Index {
  private readonly controller: SshWorkspaceController = new SshWorkspaceController();
  private main?: window.Window;
  private previousAvoidMode: KeyboardAvoidMode = KeyboardAvoidMode.OFFSET;

  aboutToAppear(): void {
    const ui = this.getUIContext();
    const context = ui.getHostContext() as common.UIAbilityContext;
    this.main = context.windowStage.getMainWindowSync();
    this.previousAvoidMode = ui.getKeyboardAvoidMode();
    ui.setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
  }

  aboutToDisappear(): void {
    this.main = undefined;
    this.getUIContext().setKeyboardAvoidMode(this.previousAvoidMode);
  }

  private keepScreenOn(enabled: boolean): void {
    this.main?.setWindowKeepScreenOn(enabled).catch((error: Error) => {
      console.error(`TermKit keep screen on (${enabled}) failed: ${error.message}`);
    });
  }

  onPageShow(): void {
    this.keepScreenOn(true);
    this.controller.foreground();
  }

  onPageHide(): void {
    this.keepScreenOn(false);
    this.controller.background();
  }

  onBackPress(): boolean {
    return this.controller.back();
  }

  build() {
    Column() {
      SshWorkspace({ controller: this.controller, persist: true })
    }.width('100%').height('100%')
  }
}
