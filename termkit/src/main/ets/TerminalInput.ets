import { inputMethod } from '@kit.IMEKit';
import { BusinessError } from '@kit.BasicServicesKit';

const IME_CLIENT_DETACHED = 12800009;

// The system IME has a single controller shared by terminal views, so native
// attach/show/detach calls are serialized and ownership is handed over explicitly.
let imeQueue: Promise<void> = Promise.resolve();
let currentOwner: TerminalInput | null = null;
let attachedOwner: TerminalInput | null = null;

function enqueueIme(task: () => Promise<void>): Promise<void> {
  // Report the error to this caller without blocking the next owner.
  imeQueue = imeQueue.then(task, task);
  return imeQueue;
}

// The host owns the line discipline. The IME only supplies committed text and keys.
export class TerminalInput {
  private controller: inputMethod.InputMethodController = inputMethod.getController();
  private opening: boolean = false;
  private disposed: boolean = false;

  private write: (data: string) => void;

  constructor(write: (data: string) => void) {
    this.write = write;
  }

  private isActive(): boolean {
    return !this.disposed && currentOwner === this && attachedOwner === this;
  }

  private insert = (text: string): void => {
    if (!this.isActive()) return;
    if (text.length > 0) this.write(text.replace(/\r\n|\n/g, '\r'));
  };

  private backspace = (count: number): void => {
    if (!this.isActive()) return;
    if (count > 0) this.write('\x7f'.repeat(count));
  };

  private enter = (): void => {
    if (!this.isActive()) return;
    this.write('\r');
  };

  async show(): Promise<void> {
    if (this.opening || this.disposed) return;
    this.opening = true;
    currentOwner = this;
    try {
      await enqueueIme(async (): Promise<void> => {
        if (this.disposed || currentOwner !== this) return;
        if (attachedOwner !== null && attachedOwner !== this) {
          const previous = attachedOwner;
          previous.unbindListeners();
          await this.controller.detach();
          if (this.disposed || currentOwner !== this) return;
        }
        if (attachedOwner === this) {
          try {
            await this.controller.showTextInput();
            return;
          } catch (error) {
            if ((error as BusinessError).code !== IME_CLIENT_DETACHED) throw error as Error;
            if (this.disposed || currentOwner !== this) return;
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
        if (this.disposed || currentOwner !== this) {
          await this.controller.detach();
          return;
        }
        attachedOwner = this;
        this.controller.on('insertText', this.insert);
        this.controller.on('deleteLeft', this.backspace);
        this.controller.on('sendFunctionKey', this.enter);
      });
    } finally {
      this.opening = false;
    }
  }

  private unbindListeners(): void {
    this.controller.off('insertText', this.insert);
    this.controller.off('deleteLeft', this.backspace);
    this.controller.off('sendFunctionKey', this.enter);
    attachedOwner = null;
  }

  async dispose(): Promise<void> {
    this.disposed = true;
    if (currentOwner === this) currentOwner = null;
    await enqueueIme(async (): Promise<void> => {
      if (attachedOwner !== this) return;
      this.unbindListeners();
      await this.controller.detach();
    });
  }
}
