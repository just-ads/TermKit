import { TerminalInput } from './TerminalInput';
import { CommandLine } from './CommandLine';
import { FileCommandHandler, LocalConsole, PathCompleter } from './LocalConsole';
import { SelectionOverlay } from './SelectionOverlay';
import { pasteboard } from '@kit.BasicServicesKit';
import { util } from '@kit.ArkTS';
import { NativeSession, SessionFactory, TerminalSession } from './TerminalSession';

type ViewportListener = (following: boolean, extent: number, top: number, row: number, request: number) => void;

interface ViewportControls extends SessionFactory {
  setViewportHeight(px: number): void;
  followLatest(): void;
  scrollTo(topPx: number): void;
  observeViewport(listener: ViewportListener): void;
  freezeSelection(request: number): void;
  selectAt(handle: number, x: number, y: number): number[] | undefined;
  selectedText(): string | undefined;
  encodePaste(text: string): string | undefined;
  bindSession(session: NativeSession): void;
  unbindSession(): void;
}

// Rendering can start at tab selection, before ArkUI has built the input layer.
// Keep only the latest viewport notification until that layer takes ownership.
class SurfaceBinding {
  readonly session: TerminalSession;
  readonly controls: ViewportControls;
  readonly native: NativeSession;
  private listener?: ViewportListener;
  private pending?: (listener: ViewportListener) => void;

  constructor(session: TerminalSession, controls: ViewportControls, heightPx: number, surface?: TerminalSurfaceController) {
    this.session = session;
    this.controls = controls;
    this.native = session.attach(this, controls, surface);
    let bound = false;
    try {
      controls.bindSession(this.native);
      bound = true;
      if (heightPx > 0) controls.setViewportHeight(heightPx);
      controls.observeViewport((follow: boolean, extent: number, top: number, row: number, request: number) => {
        if (this.listener) this.listener(follow, extent, top, row, request);
        else this.pending = (listener: ViewportListener) => listener(follow, extent, top, row, request);
      });
    } catch (error) {
      if (bound) this.close();
      else session.detach(this);
      throw error instanceof Error ? error : new Error(String(error));
    }
  }

  listen(listener: ViewportListener): void {
    this.listener = listener;
    this.pending?.(listener);
    this.pending = undefined;
  }

  close(): void {
    this.listener = undefined;
    this.pending = undefined;
    try {
      this.controls.unbindSession();
    } finally {
      this.session.detach(this);
    }
  }
}

interface SurfaceClient {
  bind: (context?: Object, prepared?: SurfaceBinding) => void;
  unbind: () => void;
  blur: () => void;
}

// Revoke input synchronously without waiting for the shared IME to detach or
// stopping the previous window's drawing and viewport notifications.
class InputFocus {
  private static current?: InputFocus;
  private readonly revoke: () => void;

  constructor(revoke: () => void) {
    this.revoke = revoke;
  }

  get active(): boolean { return InputFocus.current === this; }

  take(): void {
    if (this.active) return;
    const previous = InputFocus.current;
    InputFocus.current = this;
    previous?.revoke();
  }

  release(): void {
    if (!this.active) return;
    InputFocus.current = undefined;
    this.revoke();
  }
}

// A keyed view can appear before its predecessor disappears. Transfer the
// lease synchronously, never by the order of XComponent lifecycle callbacks.
export class TerminalSurfaceController {
  private client?: SurfaceClient;
  private displayed?: TerminalSession;
  private context?: Object;
  private measure?: (height: number) => void;
  private height: number = 0;
  private heightPx: number = 0;
  private prepared?: SurfaceBinding;
  private measured: WeakMap<TerminalSession, number> = new WeakMap<TerminalSession, number>();
  private readonly activeSession?: () => TerminalSession | undefined;
  private readonly inputFocus: InputFocus = new InputFocus(() => this.client?.blur());

  constructor(activeSession?: () => TerminalSession | undefined) {
    this.activeSession = activeSession;
  }

  private accepts(session?: TerminalSession): boolean {
    return !this.activeSession || this.activeSession() === session;
  }

  get hasFocus(): boolean { return this.inputFocus.active; }

  focus(): void {
    if (this.activeSession && !this.activeSession()) throw new Error('空窗口不能获取输入焦点');
    this.inputFocus.take();
  }

  requestKeyboard(client: SurfaceClient): boolean {
    if (this.client !== client || !this.accepts(this.displayed)) return false;
    // A delayed host callback must not steal focus from another managed window.
    if (!this.activeSession) this.focus();
    return this.hasFocus;
  }

  private discard(): void {
    this.prepared?.close();
    this.prepared = undefined;
  }

  prepare(session?: TerminalSession): void {
    if (!this.accepts(session)) throw new Error('只能准备当前窗口的活动会话');
    if (!session) this.inputFocus.release();
    this.discard();
    // A managed switch revokes the old view immediately, even if the new tab
    // has not been measured yet or ArkUI coalesces multiple updates.
    if (this.activeSession && this.displayed !== session) {
      this.client?.unbind();
      if (!session) this.measure?.(0);
    }
    // Rapid A -> B -> A can be coalesced by ArkUI without a new mount.
    if (session && session === this.displayed && !session.isDisposed && this.context) {
      if (this.activeSession) this.measure?.(this.height);
      this.client?.bind(this.context);
      return;
    }
    if (!session || !this.context || !this.client || session.isDisposed || session.isAttached ||
      this.measured.get(session) !== this.heightPx) return;
    if (!this.activeSession) this.client.unbind();
    try {
      this.prepared = new SurfaceBinding(session, this.context as ViewportControls, this.heightPx, this);
    } catch (error) {
      // The normal mount path retries and reports any persistent failure to the host.
      console.error(`Terminal preparation failed: ${error instanceof Error ? error.message : String(error)}`);
    }
  }

  mount(measure: (height: number) => void): void {
    if (this.measure) throw new Error('同一控制器不能挂载多个终端画布');
    this.measure = measure;
    if (this.height > 0) measure(this.height);
  }

  load(context?: Object): void {
    this.discard();
    this.context = context;
    if (this.height > 0 && this.accepts(this.displayed)) this.client?.bind(context);
  }

  unmount(): void {
    this.inputFocus.release();
    this.discard();
    this.measure = undefined;
    this.context = undefined;
    this.client?.unbind();
  }

  acquire(client: SurfaceClient, session: TerminalSession): void {
    if (!this.accepts(session)) return;
    this.client?.unbind();
    this.client = client;
    this.displayed = session;
    if (this.prepared && this.prepared.session === session) {
      const prepared = this.prepared;
      this.prepared = undefined;
      client.bind(prepared.controls, prepared);
    } else this.discard();
    this.height = 0;
  }

  resize(client: SurfaceClient, session: TerminalSession, height: number, heightPx: number): void {
    if (this.client !== client || this.prepared || !this.accepts(session)) return;
    this.height = height;
    this.heightPx = heightPx;
    this.measured.set(session, heightPx);
    this.measure?.(height);
    if (this.context) client.bind(this.context);
  }

  release(client: SurfaceClient): void {
    if (this.client !== client) return;
    if (!this.activeSession) this.inputFocus.release();
    // The outgoing view can disappear before its successor appears in the
    // same ArkUI update. The prepared binding belongs to the successor.
    const pending = this.prepared;
    this.client = undefined;
    this.displayed = undefined;
    client.unbind();
    if (pending) {
      setTimeout(() => {
        if (this.prepared !== pending || this.client) return;
        this.discard();
        this.height = 0;
        this.measure?.(0);
      }, 0);
    } else {
      this.height = 0;
      this.measure?.(0);
    }
  }
}

function createSurfaceId(): string {
  return `termkit_${util.generateRandomUUID(true).replace(/-/g, '')}`;
}

@Component
export struct TerminalSurface {
  @Require controller: TerminalSurfaceController;
  @State private heightVp: number = 0;
  @State private maxHeightVp: number = 0;
  private surfaceId: string = createSurfaceId();

  aboutToAppear(): void {
    this.controller.mount((height: number) => {
      this.heightVp = height;
      this.maxHeightVp = Math.max(this.maxHeightVp, height);
    });
  }

  aboutToDisappear(): void {
    this.controller.unmount();
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      XComponent({ id: this.surfaceId, type: XComponentType.SURFACE, libraryname: 'termkit' })
        .width('100%').height(this.maxHeightVp).position({ x: 0, y: 0 })
        .onLoad((context?: Object) => this.controller.load(context))
    }.width('100%').height(this.heightVp).clip(true).hitTestBehavior(HitTestMode.None)
  }
}

@CustomDialog
struct PastePreview {
  controller: CustomDialogController;
  text: string = '';
  finish: (confirmed: boolean) => void = () => {};

  build() {
    Column({ space: 12 }) {
      Text('确认粘贴多行文本？').fontSize(18).fontWeight(FontWeight.Medium).fontColor('#FFFFFF')
      Text(this.text.endsWith('\n') ? '末尾也有换行，粘贴可能立即执行全部命令。' : '换行可能让终端立即执行命令。')
        .fontSize(14).fontColor('#FFD28E').width('100%')
      Scroll() {
        Text(this.text).fontFamily('monospace').fontSize(14).fontColor('#C6D4E4')
          .width('100%').padding(10).wordBreak(WordBreak.BREAK_ALL)
      }
      .width('100%').constraintSize({ maxHeight: 200 }).backgroundColor('#101924').borderRadius(8)
      Row({ space: 12 }) {
        Button('取消').layoutWeight(1).backgroundColor('#344454').fontColor('#FFFFFF')
          .defaultFocus(true)
          .onClick(() => { this.controller.close(); this.finish(false); })
        Button('确认粘贴').layoutWeight(1).backgroundColor('#65E8BE').fontColor('#101923')
          .onClick(() => { this.controller.close(); this.finish(true); })
      }
      .width('100%')
    }
    .padding(20).backgroundColor('#1B2937').borderRadius(20).width('90%')
  }
}

@Component
export struct TerminalView {
  @Require session: TerminalSession;
  surface?: TerminalSurfaceController;
  onSessionError?: () => void;
  onReady?: (session: Object, showKeyboard: () => void) => void;
  onInput?: (data: string) => void;
  onFileCommand?: FileCommandHandler;
  onPathComplete?: PathCompleter;
  @Prop @Watch('modeChanged') vimMode: boolean = false;
  @Prop @Watch('visibilityChanged') showShortcuts: boolean = false;
  @Prop @Watch('visibilityChanged') keyboardVisible: boolean = true;
  @State private manualSwitch: boolean = false;
  @State private ctrl: boolean = false;
  @State private local: LocalConsole = new LocalConsole();
  private surfaceId: string = createSurfaceId();
  private ime?: TerminalInput;
  private readingPaste: boolean = false;
  private pendingPaste: string = '';
  private pasteDialog?: CustomDialogController;
  private inputEpoch: number = 0;
  private readonly standaloneFocus: InputFocus = new InputFocus(() => this.revokeInput());

  private active: boolean = false;
  private mount: number = 0;
  private client: SurfaceClient = {
    bind: (context?: Object, prepared?: SurfaceBinding) => this.bindView(context, prepared),
    unbind: () => this.unbindView(),
    blur: () => this.revokeInput()
  };

  aboutToAppear(): void {
    this.local = this.session.local;
    this.active = true;
    this.surface?.acquire(this.client, this.session);
  }

  private reportSessionError(message: string): void {
    console.error(`Terminal session error: ${message}`);
    this.onSessionError?.();
  }

  private modeChanged(): void {
    this.manualSwitch = false;
    this.ctrl = false;
  }

  private visibilityChanged(): void {
    if (!this.showShortcuts || !this.keyboardVisible) this.ctrl = false;
  }

  private switchConsole(): void {
    if (this.pendingPaste || this.readingPaste) return;
    this.clearSelection();
    this.ctrl = false;
    if (!this.local.localMode) this.local.enter();
    else this.local.invalidateCompletion();
    this.local.localMode = !this.local.localMode;
  }

  private localInput(data: string): void {
    if (data === '\r') {
      if (this.local.submit(this.onFileCommand)) this.switchConsole();
    } else {
      this.local.key(data, this.onPathComplete);
    }
  }

  private takeFocus(): void {
    if (!this.active || !this.binding || this.session.isDisposed) return;
    if (this.surface) this.surface.focus();
    else this.standaloneFocus.take();
  }

  private acceptsInput(): boolean {
    return this.active && !!this.binding && !this.session.isDisposed &&
      (this.surface ? this.surface.hasFocus : this.standaloneFocus.active);
  }

  private send(data: string): void {
    if (!this.acceptsInput() || this.pendingPaste) return;
    this.clearSelection();
    if (this.local.localMode) {
      this.localInput(data);
      return;
    }
    if (this.ctrl) {
      this.ctrl = false;
      if (/^[A-Za-z@\[\\\]\^_]$/.test(data)) {
        data = String.fromCharCode(data.charCodeAt(0) & 31);
      } else if (/^\x1b\[[ABCD]$/.test(data)) {
        data = '\x1b[1;5' + data.charAt(2);
      }
    }
    if (!this.following) this.binding?.controls.followLatest();
    this.onInput?.(data);
  }

  private openKeyboard(): void {
    if (!this.acceptsInput() || !this.onInput) return;
    this.clearSelection();
    if (!this.ime) {
      const epoch = this.inputEpoch;
      this.ime = new TerminalInput((data: string) => {
        if (epoch !== this.inputEpoch || !this.acceptsInput()) return;
        // An IME can commit a whole clipboard entry without using the selection menu.
        if (!this.local.localMode && data.length > 1 && data.includes('\r')) this.preparePaste(data);
        else this.send(data);
      });
    }
    this.ime.show().catch((error: Error) => {
      console.error(`Terminal input attach failed: ${error.message}`);
    });
  }
  @State private following: boolean = true;
  private binding?: SurfaceBinding;
  private scroller: Scroller = new Scroller();
  @State private viewportHeight: number = 0;
  @State private viewportWidth: number = 0;
  @State private bounds: number[] = [];
  private sequence: number = 0;
  private request: number = 0;
  private pressX: number = 0;
  private pressY: number = 0;
  private held: boolean = false;
  private handle: number = 0;
  private edgeTimer: number = -1;
  private dragX: number = 0;
  private dragY: number = 0;
  @State private surfaceHeight: number = 0;
  @State private extent: number = 0;
  private rowHeightPx: number = 0;
  private scrollTopVp: number = 0;
  private touching: boolean = false;
  private interruptingScroll: boolean = false;
  private scrolling: boolean = false;

  private clearSelection(): void {
    if (!this.request) return;
    this.stopHandle();
    this.request = 0;
    this.bounds = [];
    this.binding?.controls.freezeSelection(0);
  }

  private selectAt(handle: number, x: number, y: number): void {
    if (!this.request) return;
    const ui = this.getUIContext();
    const next = this.binding?.controls.selectAt(handle, Math.round(ui.vp2px(x)), Math.round(ui.vp2px(y)));
    if (!next) {
      this.clearSelection();
    } else if (this.bounds[0] !== next[0] || this.bounds[1] !== next[1] || this.bounds[5] !== next[5]) {
      this.bounds = next;
    }
  }

  private stopHandle(): void {
    if (this.edgeTimer !== -1) clearInterval(this.edgeTimer);
    this.edgeTimer = -1;
    this.handle = 0;
  }

  private moveHandle(handle: number, x: number, y: number): void {
    if (!this.request) return;
    this.handle = handle;
    this.dragX = x;
    this.dragY = y;
    this.selectAt(handle, x, y);
    if (!this.handle || this.edgeTimer !== -1 || !this.extent) return;
    const mount = this.mount;
    this.edgeTimer = setInterval(() => {
      if (this.mount !== mount || !this.acceptsInput()) return;
      const direction = this.dragY < 32 ? -1 : (this.dragY > this.viewportHeight - 32 ? 1 : 0);
      if (!direction || !this.bounds.length) return;
      const ui = this.getUIContext();
      // Bound outstanding movement to one row, even when the renderer is busy.
      const currentPx = Math.round(ui.vp2px(this.scrollTopVp));
      if (Math.abs(currentPx + this.bounds[5]) >= this.rowHeightPx) return;
      const next = Math.max(0, Math.min(this.extent, ui.px2vp(currentPx + direction * Math.round(this.rowHeightPx / 5))));
      if (Math.round(ui.vp2px(next)) === currentPx) return;
      this.scrollTopVp = next;
      this.scroller.scrollTo({ xOffset: 0, yOffset: next, animation: false });
      this.binding?.controls.scrollTo(Math.round(ui.vp2px(next)));
    }, 16);
  }

  private selectionFrame(request: number, topPx: number, extentPx: number): void {
    if (Math.abs(request) !== this.request) return;
    if (request < 0) {
      this.clearSelection();
      this.copyNotice('无法读取终端历史，请重试');
      return;
    }
    if (!this.bounds.length) {
      this.extent = this.getUIContext().px2vp(extentPx);
      this.selectAt(0, this.pressX, this.pressY);
    } else if (this.handle) {
      this.selectAt(this.handle, this.dragX, this.dragY);
    } else {
      // Browsing translates the overlay; only a handle drag changes the endpoints.
      this.bounds[5] = -Math.round(topPx);
    }
  }

  private copyNotice(message: string): void {
    try {
      this.getUIContext().getPromptAction().showToast({ message: message });
    } catch {
      console.warn('Terminal copy notification unavailable');
    }
  }

  private async copySelection(): Promise<void> {
    const request = this.request;
    try {
      const text = this.binding?.controls.selectedText();
      if (!text) {
        this.copyNotice('选区内没有文字');
        return;
      }
      const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
      const property = data.getProperty();
      property.shareOption = pasteboard.ShareOption.LOCALDEVICE;
      data.setProperty(property);
      await pasteboard.getSystemPasteboard().setData(data);
      if (this.request === request) {
        this.clearSelection();
        this.copyNotice('已复制');
      }
    } catch {
      if (this.request === request) this.copyNotice('复制失败，请重试');
    }
  }

  private finishPaste(confirmed: boolean): void {
    const text = this.pendingPaste;
    this.pendingPaste = '';
    if (!this.acceptsInput() || this.local.localMode || !confirmed || !text || !this.binding || !this.onInput) return;
    const encoded = this.binding.controls.encodePaste(text);
    if (!encoded) {
      this.copyNotice('无法粘贴，请检查文本内容和长度');
      return;
    }
    this.ctrl = false;
    this.clearSelection();
    this.binding.controls.followLatest();
    this.onInput(encoded);
  }

  private preparePaste(text: string): void {
    if (this.pendingPaste || !this.binding || !this.onInput) return;
    if (text.length > 1024 * 1024) {
      this.copyNotice('文本过长，请分段粘贴');
      return;
    }
    if (/[\x00-\x08\x0b\x0c\x0e-\x1f\x7f-\x9f]/.test(text)) {
      this.copyNotice('文本包含控制字符，已阻止粘贴');
      return;
    }
    this.pendingPaste = text.replace(/\r\n?/g, '\n');
    if (!this.pendingPaste.includes('\n')) {
      this.finishPaste(true);
      return;
    }
    const epoch = this.inputEpoch;
    try {
      const dialog: CustomDialogController = new CustomDialogController({
        builder: PastePreview({ text: this.pendingPaste, finish: (confirmed: boolean) => {
          if (epoch !== this.inputEpoch || this.pasteDialog !== dialog) return;
          this.pasteDialog = undefined;
          this.finishPaste(confirmed);
        } }),
        customStyle: true,
        cancel: () => {
          if (this.pasteDialog !== dialog) return;
          this.pasteDialog = undefined;
          this.pendingPaste = '';
        }
      });
      this.pasteDialog = dialog;
      dialog.open();
    } catch {
      this.pasteDialog = undefined;
      this.pendingPaste = '';
      this.copyNotice('无法显示粘贴预览，未发送文本');
    }
  }

  private async paste(granted: boolean): Promise<void> {
    if (!this.acceptsInput() || this.local.localMode) return;
    if (!granted) {
      this.copyNotice('未获剪贴板读取授权，请重试');
      return;
    }
    const request = this.request;
    if (!request || this.readingPaste || this.pendingPaste || !this.onInput) return;
    const epoch = this.inputEpoch;
    this.readingPaste = true;
    try {
      const data = await pasteboard.getSystemPasteboard().getData();
      if (epoch !== this.inputEpoch || request !== this.request || !this.acceptsInput()) return;
      const text = data.getPrimaryText();
      if (!text) {
        this.copyNotice('剪贴板中没有可粘贴的文本');
        return;
      }
      this.preparePaste(text);
    } catch {
      if (epoch === this.inputEpoch && request === this.request && this.acceptsInput()) this.copyNotice('粘贴失败，请重试');
    } finally {
      if (epoch === this.inputEpoch) this.readingPaste = false;
    }
  }

  private snapToRow(): void {
    if (this.handle || this.touching || this.rowHeightPx <= 0 || this.extent <= 0) return;
    const ui = this.getUIContext();
    const top = Math.round(ui.vp2px(this.scroller.currentOffset().yOffset));
    const target = Math.round(top / this.rowHeightPx) * this.rowHeightPx;
    if (top === target) return;
    this.scroller.scrollTo({ xOffset: 0, yOffset: ui.px2vp(target),
      animation: { duration: 100, curve: Curve.EaseOut } });
  }

  private syncPosition(): void {
    if (!this.touching && !this.scrolling && this.viewportHeight > 0) {
      this.scroller.scrollTo({ xOffset: 0, yOffset: this.scrollTopVp, animation: false });
    }
  }

  aboutToDisappear(): void {
    this.active = false;
    if (this.surface) this.surface.release(this.client);
    else this.unbindView();
  }

  private bindView(context?: Object, prepared?: SurfaceBinding): void {
    if (!this.active) return;
    if (!context) {
      this.reportSessionError('XComponent context unavailable');
      return;
    }
    const controls = context as ViewportControls;
    if (this.binding?.controls === controls) return;
    this.unbindView();
    const mount = ++this.mount;
    let binding: SurfaceBinding;
    try {
      binding = prepared ?? new SurfaceBinding(this.session, controls,
        Math.round(this.getUIContext().vp2px(this.viewportHeight)), this.surface);
      this.binding = binding;
      this.observeView(binding, mount);
    } catch (error) {
      this.unbindView();
      this.reportSessionError(error instanceof Error ? error.message : String(error));
      return;
    }
    this.onReady?.(binding.native, () => {
      if (this.mount !== mount || this.session.isDisposed || !this.active) return;
      if (this.surface) {
        if (!this.surface.requestKeyboard(this.client)) return;
      } else this.standaloneFocus.take();
      this.openKeyboard();
    });
  }

  private revokeInput(): void {
    ++this.inputEpoch;
    this.readingPaste = false;
    this.ctrl = false;
    this.stopHandle();
    this.pendingPaste = '';
    const dialog = this.pasteDialog;
    this.pasteDialog = undefined;
    this.ime?.dispose().catch((error: Error) => {
      console.error(`Terminal input detach failed: ${error.message}`);
    });
    this.ime = undefined;
    if (dialog) {
      try {
        dialog.close();
      } catch {
        console.warn('Terminal paste preview already unavailable');
      }
    }
  }

  private unbindView(): void {
    const binding = this.binding;
    if (!binding) return;
    ++this.mount;
    if (this.standaloneFocus.active) this.standaloneFocus.release();
    else this.revokeInput();
    this.clearSelection();
    this.binding = undefined;
    try {
      binding.close();
    } catch (error) {
      this.reportSessionError(error instanceof Error ? error.message : String(error));
    }
  }

  private observeView(binding: SurfaceBinding, mount: number): void {
    binding.listen((following: boolean, extentPx: number, topPx: number, rowPx: number, request: number) => {
      if (this.mount !== mount || this.binding !== binding || this.session.isDisposed) return;
      if (request) {
        this.selectionFrame(request, topPx, extentPx);
        return;
      }
      if (!rowPx) this.clearSelection();
      this.rowHeightPx = rowPx;
      this.following = following;
      const extent = this.getUIContext().px2vp(extentPx);
      const resized = this.extent !== extent;
      this.extent = extent;
      if (!this.touching && !this.scrolling) {
        this.scrollTopVp = this.getUIContext().px2vp(topPx);
        if (!resized) this.syncPosition();
      }
    });
  }

  @Builder
  private terminal() {
    Stack({ alignContent: Alignment.BottomEnd }) {
      if (!this.surface) {
        XComponent({ id: this.surfaceId, type: XComponentType.SURFACE, libraryname: 'termkit' })
          .width('100%')
          .height(this.surfaceHeight > 0 ? this.surfaceHeight : '100%')
          .position({ x: 0, y: 0 })
          .onLoad((context?: Object) => this.bindView(context))
      }
      // Only the transparent spacer scrolls. The terminal surface stays viewport-sized.
      Scroll(this.scroller) {
        Column() {}
          .width('100%')
          .height(this.viewportHeight + this.extent)
          .onSizeChange(() => this.syncPosition())
      }
      .width('100%')
      .height('100%')
      .onSizeChange((_old: SizeOptions, size: SizeOptions) => {
        this.clearSelection();
        this.viewportWidth = Number(size.width);
        this.viewportHeight = Number(size.height);
        // Clip the existing surface while the IME is open. Only the PTY/grid shrinks.
        if (this.viewportHeight > 0) {
          const px = Math.round(this.getUIContext().vp2px(this.viewportHeight));
          if (this.surface) this.surface.resize(this.client, this.session, this.viewportHeight, px);
          else this.surfaceHeight = Math.max(this.surfaceHeight, this.viewportHeight);
          this.binding?.controls.setViewportHeight(px);
        }
      })
      .scrollBar(BarState.Off)
      .onClick(() => {
        if (this.held || this.interruptingScroll) return;
        if (this.request) {
          this.clearSelection();
          return;
        }
        this.openKeyboard();
      })
      .parallelGesture(LongPressGesture({ duration: 480 }).onAction((event: GestureEvent) => {
        if (!this.binding || this.scrolling || this.interruptingScroll || !this.touching || !event.fingerList.length) return;
        this.held = true;
        this.clearSelection();
        this.pressX = event.fingerList[0].localX;
        this.pressY = event.fingerList[0].localY;
        this.request = ++this.sequence;
        this.binding.controls.freezeSelection(this.request);
      }))
      .edgeEffect(EdgeEffect.None)
      .onTouch((event: TouchEvent) => {
        if (event.type === TouchType.Down) {
          this.held = false;
          this.interruptingScroll = this.scrolling;
          this.touching = true;
        }
        if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
          this.touching = false;
          // A tap can stop inertia before lift without starting another scroll.
          if (!this.scrolling) this.snapToRow();
        }
      })
      .onScrollStart(() => { this.scrolling = true; })
      .onScrollStop(() => {
        this.scrolling = false;
        this.snapToRow();
      })
      .onDidScroll((_x: number, _y: number, state: ScrollState) => {
        if (state !== ScrollState.Scroll && state !== ScrollState.Fling) return;
        this.scrollTopVp = Math.max(0, this.scroller.currentOffset().yOffset);
        this.binding?.controls.scrollTo(Math.round(this.getUIContext().vp2px(this.scrollTopVp)));
      })
      if (this.bounds.length > 0) {
        SelectionOverlay({
          bounds: this.bounds,
          viewportWidth: this.viewportWidth,
          viewportHeight: this.viewportHeight,
          onMove: (handle: number, x: number, y: number) => this.moveHandle(handle, x, y),
          onRelease: () => { this.stopHandle(); this.snapToRow(); },
          onCopy: () => { this.copySelection(); },
          onPaste: this.onInput && !this.local.localMode ? (granted: boolean) => { this.paste(granted); } : undefined
        })
      } else if (!this.following) {
        Button('最新')
          .accessibilityText('回到最新输出')
          .margin(12)
          .onClick(() => {
            this.clearSelection();
            this.scroller.scrollTo({ xOffset: 0, yOffset: this.extent, animation: false });
            this.binding?.controls.followLatest();
          })
      }
    }
    .width('100%')
    .layoutWeight(1)
    .clip(true)
  }

  @Builder
  private transferProgress() {
    Column({ space: 5 }) {
      Row({ space: 8 }) {
        Text(this.local.transferTitle)
          .layoutWeight(1).maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          .fontFamily('monospace').fontSize(13).fontColor('#D3DEEA')
        if (this.local.transferPercent >= 0) {
          Text(`${this.local.transferPercent}%`).fontSize(13).fontColor('#65E8BE')
        }
      }.width('100%')
      Progress({ value: Math.max(0, this.local.transferPercent), total: 100, type: ProgressType.Linear })
        .width('100%').color('#65E8BE').backgroundColor('#253447')
      Text(this.local.transferDetail)
        .width('100%').maxLines(1).minFontSize(10).maxFontSize(13).fontColor('#D3DEEA')
    }.width('100%').height(60).justifyContent(FlexAlign.Center)
  }

  @Builder
  private consoleArea() {
    Column() {
      if (this.local.transferTitle) {
        this.transferProgress()
      }
      CommandLine({
        history: this.local.transferTitle ? '' : this.local.lines.join('\n'),
        maxHeight: this.local.transferTitle ? 60 : 120,
        input: this.local.input,
        cursor: this.local.cursor
      })
    }
    .width('100%')
    .onClick(() => this.openKeyboard())
    .padding({ left: 10, right: 10, top: 6, bottom: 2 })
    .backgroundColor('#101923')
    .border({ width: { top: 1 }, color: '#253447' })
  }

  @Builder
  private shortcut(label: string, sequence: string) {
    Button(label === 'help' ? '?' : label, { type: ButtonType.Normal })
      .layoutWeight(label === 'TermKit' ? 1.8 : 1)
      .height(42)
      .borderRadius(7)
      .fontSize(14)
      .padding(0)
      .backgroundColor(sequence === 'mode' || (sequence === 'ctrl' && this.ctrl) ? '#65E8BE' : '#253447')
      .fontColor(sequence === 'mode' || (sequence === 'ctrl' && this.ctrl) ? '#101923' : '#F1F5F9')
      .focusable(false)
      .accessibilityText(sequence === 'mode' ? `当前 ${label}，切换快捷键布局` :
        sequence === 'console' ? (this.local.localMode ? '返回 SSH 输入' : '进入 TermKit 本地命令模式') : label)
      .onClick(() => {
        if (!this.acceptsInput()) return;
        if (sequence === 'console') {
          this.switchConsole();
        } else if (sequence === 'command') {
          if (!this.local.localMode) return;
          const execute = this.local.input.length === 0 && label === 'help';
          this.local.key(label);
          if (execute) this.localInput('\r');
        } else if (sequence === 'mode') {
          this.manualSwitch = !this.manualSwitch;
          this.ctrl = false;
        } else if (sequence === 'ctrl') {
          this.ctrl = !this.ctrl;
        } else {
          this.send(sequence);
        }
      })
  }

  @Builder
  private arrow(label: string, name: string, sequence: string) {
    Button(label, { type: ButtonType.Normal })
      .layoutWeight(1)
      .height(42)
      .borderRadius(7)
      .padding(0)
      .fontSize(19)
      .backgroundColor('#253447')
      .fontColor('#F1F5F9')
      .focusable(false)
      .accessibilityText(name)
      .onClick(() => this.send(sequence))
      .gesture(LongPressGesture({ repeat: true, duration: 350 })
        .onAction(() => this.send(sequence)))
  }

  build() {
    Column() {
      this.terminal()
      if (this.local.localMode) {
        this.consoleArea()
      }
      if (this.showShortcuts && this.onInput) {
        Row({ space: 3 }) {
          if (this.local.localMode) {
            this.shortcut('SSH', 'console')
            if (this.local.transferTitle) {
              Button(this.local.cancelStatus || '取消', { type: ButtonType.Normal })
                .layoutWeight(2).height(42).borderRadius(7).padding(0).fontSize(14)
                .backgroundColor('#253447').fontColor('#F1F5F9').focusable(false)
                .enabled(!this.local.cancelStatus).accessibilityText('取消文件传输')
                .onClick(() => {
                  if (this.acceptsInput() && this.local.localMode) this.local.cancelTransfer();
                })
            } else {
              this.shortcut('push', 'command')
              this.shortcut('pull', 'command')
            }
            this.shortcut('help', 'command')
            this.shortcut('Tab', '\t')
          } else {
            this.shortcut('TermKit', 'console')
            if (this.vimMode !== this.manualSwitch) {
              this.shortcut('Vim', 'mode')
              this.shortcut('Esc', '\x1b')
              this.shortcut('i', 'i')
              this.shortcut(':', ':')
              this.shortcut('/', '/')
            } else {
              this.shortcut('CLI', 'mode')
              this.shortcut('Ctrl', 'ctrl')
              this.shortcut('Esc', '\x1b')
              this.shortcut('Tab', '\t')
            }
          }
          this.arrow('←', '左移', '\x1b[D')
          this.arrow('↑', '向上', '\x1b[A')
          this.arrow('↓', '向下', '\x1b[B')
          this.arrow('→', '右移', '\x1b[C')
        }
        .width('100%')
        .padding({ left: 4, right: 4, top: 6, bottom: 6 })
        .backgroundColor('#101923')
      }
    }
    .width('100%')
    .height('100%')
    .onTouch((event: TouchEvent) => {
      if (event.type === TouchType.Down) this.takeFocus();
    })
  }
}
