// Only geometry crosses the native boundary during a drag. Text is requested on Copy.
@Component
export struct SelectionOverlay {
  @Prop bounds: number[] = [];
  @Prop viewportWidth: number = 0;
  @Prop viewportHeight: number = 0;
  onMove: (handle: number, x: number, y: number) => void = () => {};
  onRelease: () => void = () => {};
  onCopy: () => void = () => {};
  onPaste?: (granted: boolean) => void;
  @State private dragging: number = 0;
  private originX: number = 0;
  private originY: number = 0;

  private unit(): number {
    return this.getUIContext().px2vp(this.bounds[4]);
  }

  private left(first: boolean): number {
    return (this.bounds[first ? 0 : 1] % this.bounds[2] + (first ? 1 : 2)) * this.unit();
  }

  private top(first: boolean): number {
    const row = Math.floor(this.bounds[first ? 0 : 1] / this.bounds[2]);
    return this.getUIContext().px2vp((2 * row + 1) * this.bounds[4] + this.bounds[5]);
  }

  private visible(first: boolean): boolean {
    return this.top(first) + this.unit() > 0 && this.top(first) < (2 * this.bounds[3] + 1) * this.unit();
  }

  private menuTop(): number {
    if (this.top(true) >= 58) return Math.min(this.viewportHeight - 42, this.top(true) - 58);
    const below = this.top(false) + 2 * this.unit() + 22;
    if (below + 40 < this.viewportHeight) return Math.max(6, below);
    return this.visible(true) || this.visible(false) ? this.viewportHeight / 2 - 18 : 6;
  }

  private menuLeft(): number {
    const width = this.onPaste ? 158 : 76;
    return Math.max(4, Math.min(this.viewportWidth - width - 4, (this.left(true) + this.left(false) - width) / 2));
  }

  private release(): void {
    this.dragging = 0;
    this.onRelease();
  }

  @Builder
  private highlight(first: boolean, last: boolean) {
    // Read reactive bounds here: primitive geometry passed to a builder stays at its initial value.
    Column() {}
      .width((last ? this.left(false) : (this.bounds[2] + 1) * this.unit()) -
        (first ? this.left(true) : this.unit()))
      .height(first || last ? 2 * this.unit() : this.top(false) - this.top(true) - 2 * this.unit())
      .backgroundColor('#5565E8BE')
      .position({ x: first ? this.left(true) : this.unit(),
        y: (first ? this.top(true) : (last ? this.top(false) : this.top(true) + 2 * this.unit())) - this.unit() })
      .hitTestBehavior(HitTestMode.None)
  }

  @Builder
  private handle(first: boolean) {
    Column() {
      Column() {}
        .width(13).height(13).borderRadius(7)
        .backgroundColor('#65E8BE')
    }
    .width(34).height(34)
    .justifyContent(FlexAlign.Center)
    // Keep the grip outside the system's left/right edge gesture area.
    .position({ x: Math.max(5, Math.min(this.viewportWidth - 39, this.left(first) - 17)),
      y: Math.max(-10, Math.min(this.viewportHeight - 24,
      this.top(first) + (first ? -23 : 2 * this.unit() - 11))) })
    .accessibilityText(first ? '调整选区起点' : '调整选区终点')
    .hitTestBehavior(HitTestMode.Block)
    .gesture(PanGesture({ distance: 1 })
      .onActionStart(() => {
        this.dragging = first ? 1 : 2;
        this.originX = this.left(first) + (first ? 0.5 : -0.5) * this.unit();
        this.originY = this.top(first) + this.unit();
      })
      .onActionUpdate((event: GestureEvent) => {
        this.onMove(first ? 1 : 2, this.originX + event.offsetX, this.originY + event.offsetY);
      })
      .onActionEnd(() => this.release())
      .onActionCancel(() => this.release()))
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      Stack({ alignContent: Alignment.TopStart }) {
        if (this.top(true) === this.top(false)) {
          this.highlight(true, true)
        } else {
          this.highlight(true, false)
          if (Math.floor(this.bounds[1] / this.bounds[2]) - Math.floor(this.bounds[0] / this.bounds[2]) > 1) {
            this.highlight(false, false)
          }
          this.highlight(false, true)
        }
      }
      .width('100%').height(2 * this.bounds[3] * this.unit())
      .position({ x: 0, y: this.unit() }).clip(true).hitTestBehavior(HitTestMode.None)
      if (this.visible(true) || this.dragging === 1) {
        this.handle(true)
      }
      if (this.visible(false) || this.dragging === 2) {
        this.handle(false)
      }
      if (!this.dragging) {
        Row({ space: 6 }) {
          Button('复制')
            .width(76).height(36).fontSize(15)
            .fontColor('#101923').backgroundColor('#65E8BE')
            .focusable(false)
            .onClick(() => this.onCopy())
          if (this.onPaste) {
            PasteButton({ text: PasteDescription.PASTE, buttonType: ButtonType.Capsule })
              .width(76).height(36).fontSize(15)
              .fontColor('#101923').backgroundColor('#65E8BE')
              .onClick((_event: ClickEvent, result: PasteButtonOnClickResult) => {
                this.onPaste?.(result === PasteButtonOnClickResult.SUCCESS);
              })
          }
        }
        .position({ x: this.menuLeft(), y: this.menuTop() })
      }
    }
    .width('100%').height('100%')
    .hitTestBehavior(HitTestMode.Transparent)
  }
}
