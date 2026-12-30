import { inputMethod } from '@kit.IMEKit';
import { BusinessError } from '@kit.BasicServicesKit';

const IME_CLIENT_DETACHED = 12800009;

// The host owns the line discipline. The IME only supplies committed text and keys.
export class TerminalInput {
  private controller: inputMethod.InputMethodController = inputMethod.getController();
  private attached: boolean = false;
  private opening: boolean = false;
  private disposed: boolean = false;

  private write: (data: string) => void;

  constructor(write: (data: string) => void) {
    this.write = write;
  }

  private insert = (text: string): void => {
    if (text.length > 0) this.write(text.replace(/\r\n|\n/g, '\r'));
  };

  private backspace = (count: number): void => {
    if (count > 0) this.write('\x7f'.repeat(count));
  };

  private enter = (): void => { this.write('\r'); };

  async show(): Promise<void> {
    if (this.opening || this.disposed) return;
    this.opening = true;
    try {
      if (this.attached) {
        try {
          await this.controller.showTextInput();
          return;
        } catch (error) {
          if ((error as BusinessError).code !== IME_CLIENT_DETACHED) throw error as Error;
          if (this.disposed) return;
          // A system picker can detach the IME while the terminal view stays mounted.
          this.unbindListeners();
        }
      }
      await this.controller.attach(true, {
        inputAttribute: {
          textInputType: inputMethod.TextInputType.URL,
          enterKeyType: inputMethod.EnterKeyType.NEWLINE
        }
      });
      if (this.disposed) {
        await this.controller.detach();
        return;
      }
      this.attached = true;
      this.controller.on('insertText', this.insert);
      this.controller.on('deleteLeft', this.backspace);
      this.controller.on('sendFunctionKey', this.enter);
    } finally {
      this.opening = false;
    }
  }

  private unbindListeners(): void {
    this.controller.off('insertText', this.insert);
    this.controller.off('deleteLeft', this.backspace);
    this.controller.off('sendFunctionKey', this.enter);
    this.attached = false;
  }

  async dispose(): Promise<void> {
    this.disposed = true;
    if (!this.attached) return;
    this.unbindListeners();
    await this.controller.detach();
  }
}
