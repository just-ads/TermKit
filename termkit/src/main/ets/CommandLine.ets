import { FrameCallback } from '@kit.ArkUI';

const LINE_HEIGHT = 20;
const PROMPT = 'TermKit > ';

class CaretFrame extends FrameCallback {
  private readonly reveal: () => void;

  constructor(reveal: () => void) {
    super();
    this.reveal = reveal;
  }

  onIdle(): void {
    this.reveal();
  }
}

@Component
export struct CommandLine {
  @Prop @Watch('followCaret') history: string;
  @Prop @Watch('followCaret') maxHeight: number;
  @Prop @Watch('followCaret') input: string;
  @Prop @Watch('followCaret') cursor: number;
  private scroll: Scroller = new Scroller();
  private text: TextController = new TextController();
  private historyHeight: number = 0;
  private viewportHeight: number = 0;
  private mounted: boolean = false;
  private pending: boolean = false;

  private followCaret(): void {
    if (!this.mounted || this.pending) return;
    this.pending = true;
    this.getUIContext().postFrameCallback(new CaretFrame(() => {
      this.pending = false;
      if (this.mounted) this.revealCaret();
    }));
  }

  private revealCaret(): void {
    if (this.viewportHeight <= 0) return;
    if (this.cursor === this.input.length) {
      this.scroll.scrollEdge(Edge.Bottom);
      return;
    }
    // Use the rendered spans' line breaks, not character counts: CJK and emoji vary in width.
    const layout = this.text.getLayoutManager();
    const caret = PROMPT.length + this.cursor;
    let first = 0;
    let last = layout.getLineCount() - 1;
    while (first < last) {
      const mid = Math.ceil((first + last) / 2);
      if (layout.getLineMetrics(mid).startIndex <= caret) first = mid;
      else last = mid - 1;
    }
    const top = (this.history.length > 0 ? this.historyHeight : 0) + first * LINE_HEIGHT;
    const offset = this.scroll.currentOffset().yOffset;
    const target = Math.min(top, Math.max(offset, top + LINE_HEIGHT - this.viewportHeight));
    if (target !== offset) this.scroll.scrollTo({ xOffset: 0, yOffset: target });
  }

  build() {
    Scroll(this.scroll) {
      Column() {
        if (this.history.length > 0) {
          Text(this.history)
            .width('100%')
            .fontFamily('monospace').fontSize(13).fontColor('#D3DEEA')
            .lineHeight(LINE_HEIGHT).wordBreak(WordBreak.BREAK_ALL)
            .onSizeChange((_, size) => {
              this.historyHeight = Number(size.height);
              this.followCaret();
            })
        }
        Text(undefined, { controller: this.text }) {
          Span(PROMPT).fontColor('#65E8BE')
          Span(this.input.slice(0, this.cursor))
          Span('▏').fontColor('#65E8BE')
          Span(this.input.slice(this.cursor))
        }
        .width('100%')
        .fontFamily('monospace').fontSize(14).fontColor('#F1F5F9')
        .lineHeight(LINE_HEIGHT)
        .wordBreak(WordBreak.BREAK_ALL)
        .onSizeChange(() => this.followCaret())
      }
      .width('100%')
    }
    .width('100%')
    .constraintSize({ maxHeight: this.maxHeight })
    .edgeEffect(EdgeEffect.None)
    .onSizeChange((_, size) => {
      this.viewportHeight = Number(size.height);
      this.followCaret();
    })
    .onAppear(() => {
      this.mounted = true;
      this.followCaret();
    })
    .onDisAppear(() => { this.mounted = false; })
  }
}
