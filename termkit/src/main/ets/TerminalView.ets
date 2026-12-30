import { TerminalInput } from './TerminalInput';
import { CommandLine } from './CommandLine';
import { FileCommandHandler, LocalConsole, PathCompleter } from './LocalConsole';
import { SelectionOverlay } from './SelectionOverlay';
import { pasteboard } from '@kit.BasicServicesKit';

interface ViewportControls {
  setViewportHeight(px: number): void;
  followLatest(): void;
  scrollTo(topPx: number): void;
  observeViewport(listener?: (following: boolean, extentPx: number, topPx: number, rowPx: number, request: number) => void): void;
  freezeSelection(request: number): void;
  selectAt(handle: number, x: number, y: number): number[] | undefined;
  selectedText(): string | undefined;
  encodePaste(text: string): string | undefined;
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
  onReady?: (context: Object, showKeyboard: () => void) => void;
  onInput?: (data: string) => void;
  onFileCommand?: FileCommandHandler;
  onPathComplete?: PathCompleter;
  @Prop @Watch('modeChanged') vimMode: boolean = false;
  @Prop @Watch('visibilityChanged') showShortcuts: boolean = false;
  @Prop @Watch('visibilityChanged') keyboardVisible: boolean = true;
  @State private manualSwitch: boolean = false;
  @State private ctrl: boolean = false;
  @State private localMode: boolean = false;
  @State private local: LocalConsole = new LocalConsole();
  private ime?: TerminalInput;
  private readingPaste: boolean = false;
  private pendingPaste: string = '';
  private pasteDialog: CustomDialogController = new CustomDialogController({
    builder: PastePreview({ text: this.pendingPaste, finish: (confirmed: boolean) => this.finishPaste(confirmed) }),
    customStyle: true,
    cancel: () => { this.pendingPaste = ''; }
  });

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
    if (!this.localMode) this.local.enter();
    else this.local.invalidateCompletion();
    this.localMode = !this.localMode;
  }

  private localInput(data: string): void {
    if (data === '\r') {
      if (this.local.submit(this.onFileCommand)) this.switchConsole();
    } else {
      this.local.key(data, this.onPathComplete);
    }
  }

  private send(data: string): void {
    if (this.pendingPaste) return;
    this.clearSelection();
    if (this.localMode) {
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
    if (!this.following) this.controls?.followLatest();
    this.onInput?.(data);
  }

  private openKeyboard(): void {
    this.clearSelection();
    if (!this.onInput) return;
    if (!this.ime) {
      this.ime = new TerminalInput((data: string) => {
        // An IME can commit a whole clipboard entry without using the selection menu.
        if (!this.localMode && data.length > 1 && data.includes('\r')) this.preparePaste(data);
        else this.send(data);
      });
    }
    this.ime.show().catch((error: Error) => {
      console.error(`Terminal input attach failed: ${error.message}`);
    });
  }
  @State private following: boolean = true;
  private controls?: ViewportControls;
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
    this.controls?.freezeSelection(0);
  }

  private selectAt(handle: number, x: number, y: number): void {
    if (!this.request) return;
    const ui = this.getUIContext();
    const next = this.controls?.selectAt(handle, Math.round(ui.vp2px(x)), Math.round(ui.vp2px(y)));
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
    this.edgeTimer = setInterval(() => {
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
      this.controls?.scrollTo(Math.round(ui.vp2px(next)));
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
      const text = this.controls?.selectedText();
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
    if (this.localMode || !confirmed || !text || !this.controls || !this.onInput) return;
    const encoded = this.controls.encodePaste(text);
    if (!encoded) {
      this.copyNotice('无法粘贴，请检查文本内容和长度');
      return;
    }
    this.ctrl = false;
    this.clearSelection();
    this.controls.followLatest();
    this.onInput(encoded);
  }

  private preparePaste(text: string): void {
    if (this.pendingPaste || !this.controls || !this.onInput) return;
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
    try {
      this.pasteDialog.open();
    } catch {
      this.pendingPaste = '';
      this.copyNotice('无法显示粘贴预览，未发送文本');
    }
  }

  private async paste(granted: boolean): Promise<void> {
    if (!granted) {
      this.copyNotice('未获剪贴板读取授权，请重试');
      return;
    }
    const request = this.request;
    if (!request || this.readingPaste || this.pendingPaste || !this.onInput) return;
    this.readingPaste = true;
    try {
      const data = await pasteboard.getSystemPasteboard().getData();
      if (request !== this.request) return;
      const text = data.getPrimaryText();
      if (!text) {
        this.copyNotice('剪贴板中没有可粘贴的文本');
        return;
      }
      this.preparePaste(text);
    } catch {
      if (request === this.request) this.copyNotice('粘贴失败，请重试');
    } finally {
      this.readingPaste = false;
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
    this.local.dispose();
    if (this.pendingPaste) {
      this.pendingPaste = '';
      this.pasteDialog.close();
    }
    this.clearSelection();
    this.ime?.dispose().catch((error: Error) => {
      console.error(`Terminal input detach failed: ${error.message}`);
    });
    this.ime = undefined;
    this.controls?.observeViewport();
    this.controls = undefined;
  }

  @Builder
  private terminal() {
    Stack({ alignContent: Alignment.BottomEnd }) {
      XComponent({
        id: 'termkit',
        type: XComponentType.SURFACE,
        libraryname: 'termkit'
      })
        .width('100%')
        .height(this.surfaceHeight > 0 ? this.surfaceHeight : '100%')
        .position({ x: 0, y: 0 })
        .onLoad((context?: Object) => {
          if (!context) return;
          this.controls = context as ViewportControls;
          if (this.viewportHeight > 0) {
            this.controls.setViewportHeight(Math.round(this.getUIContext().vp2px(this.viewportHeight)));
          }
          this.controls.observeViewport((following: boolean, extentPx: number, topPx: number, rowPx: number, request: number) => {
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
          this.onReady?.(context, () => this.openKeyboard());
        })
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
          this.surfaceHeight = Math.max(this.surfaceHeight, this.viewportHeight);
          this.controls?.setViewportHeight(Math.round(this.getUIContext().vp2px(this.viewportHeight)));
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
        if (!this.controls || this.scrolling || this.interruptingScroll || !this.touching || !event.fingerList.length) return;
        this.held = true;
        this.clearSelection();
        this.pressX = event.fingerList[0].localX;
        this.pressY = event.fingerList[0].localY;
        this.request = ++this.sequence;
        this.controls.freezeSelection(this.request);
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
        this.controls?.scrollTo(Math.round(this.getUIContext().vp2px(this.scrollTopVp)));
      })
      if (this.bounds.length > 0) {
        SelectionOverlay({
          bounds: this.bounds,
          viewportWidth: this.viewportWidth,
          viewportHeight: this.viewportHeight,
          onMove: (handle: number, x: number, y: number) => this.moveHandle(handle, x, y),
          onRelease: () => { this.stopHandle(); this.snapToRow(); },
          onCopy: () => { this.copySelection(); },
          onPaste: this.onInput && !this.localMode ? (granted: boolean) => { this.paste(granted); } : undefined
        })
      } else if (!this.following) {
        Button('最新')
          .accessibilityText('回到最新输出')
          .margin(12)
          .onClick(() => {
            this.clearSelection();
            this.scroller.scrollTo({ xOffset: 0, yOffset: this.extent, animation: false });
            this.controls?.followLatest();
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
        sequence === 'console' ? (this.localMode ? '返回 SSH 输入' : '进入 TermKit 本地命令模式') : label)
      .onClick(() => {
        if (sequence === 'console') {
          this.switchConsole();
        } else if (sequence === 'command') {
          if (!this.localMode) return;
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
      if (this.localMode) {
        this.consoleArea()
      }
      if (this.showShortcuts && this.onInput) {
        Row({ space: 3 }) {
          if (this.localMode) {
            this.shortcut('SSH', 'console')
            if (this.local.transferTitle) {
              Button(this.local.cancelStatus || '取消', { type: ButtonType.Normal })
                .layoutWeight(2).height(42).borderRadius(7).padding(0).fontSize(14)
                .backgroundColor('#253447').fontColor('#F1F5F9').focusable(false)
                .enabled(!this.local.cancelStatus).accessibilityText('取消文件传输')
                .onClick(() => this.local.cancelTransfer())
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
  }
}
