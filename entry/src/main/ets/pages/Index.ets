import { FrameCallback, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { inputMethod } from '@kit.IMEKit';
import { SshConnection } from 'sshkit';
import { TerminalSurface } from 'termkit';
import { readLayout, SshTab, TabGroup, TabLayout } from '../SshTab';
import { ConnectionPane } from './ConnectionPane';

@Component
struct TabTitle {
  @ObjectLink session: SshConnection;
  @Prop selected: boolean;
  @Require numberLabel: number;

  build() {
    Row({ space: 6 }) {
      Row().width(7).height(7).borderRadius(4).backgroundColor(this.session.phase === 'ready' ? '#65E8BE' :
        (this.session.phase === 'idle' ? '#94A3B8' : '#FBBF24'))
      Text(`${this.numberLabel}  ${this.session.host || 'SSH'}`)
        .fontSize(14).fontColor(this.selected ? Color.White : '#CBD5E1')
        .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis }).constraintSize({ maxWidth: 134 })
    }
    .padding({ left: 12, right: 12 }).height(36).borderRadius(7)
    .backgroundColor(this.selected ? '#30455D' : Color.Transparent)
    .accessibilityText(`会话 ${this.numberLabel}，${this.session.phase === 'ready' ? '已连接' : '未连接'}`)
  }
}

class RevealTab extends FrameCallback {
  private group: TabGroup;
  private tab?: SshTab;

  constructor(group: TabGroup, tab?: SshTab) {
    super();
    this.group = group;
    this.tab = tab;
  }

  onIdle(): void {
    if (this.tab && this.tab === this.group.active && !this.tab.terminalSession.isDisposed) {
      this.group.strip.scrollToIndex(this.group.tabs.indexOf(this.tab), false, ScrollAlign.AUTO);
    }
  }
}

// Publish the list and selection together, after both sides of a move settle.
// TabGroup replaces its arrays; the live sessions and surface keep their identity.
@Observed
class PaneTabs {
  readonly tabs: SshTab[];
  readonly activeId?: string;

  constructor(group: TabGroup) {
    this.tabs = group.tabs;
    this.activeId = group.active?.id;
  }

  matches(group: TabGroup): boolean {
    return this.tabs === group.tabs && this.activeId === group.active?.id;
  }
}

@Component
struct WindowPane {
  @Require group: TabGroup;
  @ObjectLink pane: PaneTabs;
  @Prop split: boolean;
  @Prop focused: boolean;
  @Prop keyboard: boolean;
  @Require switchTab: (tab: SshTab) => void;
  @Require addTab: () => void;
  @Require closeTab: () => void;
  @Require moveTab: (tab: SshTab) => void;
  @Require mergeTabs: (tab: SshTab) => void;

  @Builder
  private options(tab: SshTab) {
    Menu() {
      MenuItem({ content: this.split ? '移到另一窗口' : '分屏' }).onClick(() => this.moveTab(tab))
      if (this.split) {
        MenuItem({ content: '合并窗口' }).onClick(() => this.mergeTabs(tab))
      }
    }
  }

  build() {
    Column() {
      Row() {
        List({ scroller: this.group.strip, initialIndex: this.pane.tabs.findIndex((tab: SshTab) => tab.id === this.pane.activeId) }) {
          ForEach(this.pane.tabs, (tab: SshTab, index: number) => {
            ListItem() {
              TabTitle({ session: tab.session, selected: this.pane.activeId === tab.id, numberLabel: index + 1 })
            }
            .onClick(() => this.switchTab(tab))
            .bindContextMenu(() => { this.options(tab); }, ResponseType.LongPress)
          }, (tab: SshTab, index: number) => `${tab.id}:${index}`)
        }.listDirection(Axis.Horizontal).layoutWeight(1).height(44).scrollBar(BarState.Off)
        Button('+', { type: ButtonType.Normal }).width(44).height(44).fontSize(23).padding(0)
          .backgroundColor(Color.Transparent).fontColor(Color.White).focusable(false)
          .accessibilityText('新建 SSH 标签').onClick(() => this.addTab())
        Button('×', { type: ButtonType.Normal }).width(44).height(44).fontSize(23).padding(0)
          .backgroundColor(Color.Transparent).fontColor(Color.White).focusable(false)
          .accessibilityText('关闭当前 SSH 标签').onClick(() => this.closeTab())
      }.width('100%').backgroundColor('#101923').padding({ left: 6 })
      .border({ width: { bottom: this.split ? 2 : 0 }, color: this.focused ? '#65E8BE' : '#30455D' })
      Stack({ alignContent: Alignment.TopStart }) {
        TerminalSurface({ controller: this.group.controller.surface })
        ForEach(this.pane.tabs.filter((tab: SshTab) => tab.id === this.pane.activeId), (tab: SshTab) => {
          ConnectionPane({ tab, session: tab.session, keyboard: this.keyboard, surface: this.group.controller.surface,
            compact: this.split && this.keyboard && !this.focused })
        }, (tab: SshTab) => tab.id)
      }.width('100%').layoutWeight(1).clip(true)
    }.width('100%').height('100%').clip(true)
  }
}

@Entry
@Component
struct Index {
  private readonly first: TabGroup = new TabGroup();
  private readonly second: TabGroup = new TabGroup();
  @State private firstPane: PaneTabs = new PaneTabs(this.first);
  @State private secondPane: PaneTabs = new PaneTabs(this.second);
  @State private secondFocused: boolean = false;
  @State private horizontal: boolean = false;
  @State private ratio: number = 0.5;
  @State private widthVp: number = 0;
  @State private heightVp: number = 0;
  private dragStart: number = 0;
  @State private keyboard: boolean = false;
  @State private closing: boolean = false;
  @State private loadFailed: boolean = false;
  private main?: window.Window;
  private store?: preferences.Preferences;
  private visible: boolean = false;
  private previousAvoidMode: KeyboardAvoidMode = KeyboardAvoidMode.OFFSET;

  private active(): SshTab | undefined {
    return this.secondFocused ? this.second.active : this.first.active;
  }

  private tabs(): SshTab[] {
    return this.first.tabs.concat(this.second.tabs);
  }

  private focus(group: TabGroup): void {
    if (!group.active) return;
    const changed = this.secondFocused !== (group === this.second);
    this.secondFocused = group === this.second;
    group.controller.focus();
    if (changed) this.save();
  }

  private async restore(): Promise<void> {
    const tabs: SshTab[] = [];
    this.loadFailed = false;
    try {
      const ui = this.getUIContext();
      const context = ui.getHostContext() as common.UIAbilityContext;
      const store = await preferences.getPreferences(context, { name: 'terminal_tabs' });
      if (!this.main) return;
      const value = store.getSync('layout', '');
      if (typeof value !== 'string') throw new Error('无效的会话标签记录');
      // A first launch after upgrade must reuse the existing single-login alias.
      const layout: TabLayout = store.hasSync('layout') ? readLayout(value) : { ids: ['default'], selected: 'default' };
      for (const id of layout.ids) tabs.push(new SshTab(ui, this.first.controller, id));
      this.store = store;
      this.first.tabs = tabs;
      this.first.select(tabs[layout.ids.indexOf(layout.selected)]);
      this.first.controller.focus();
      if (this.visible) tabs.forEach((tab: SshTab) => tab.session.foreground());
    } catch {
      tabs.forEach((tab: SshTab) => tab.dispose());
      if (!this.main) return;
      this.first.tabs = [];
      this.first.active = undefined;
      this.loadFailed = true;
    }
    this.publishTabs();
  }

  private notice(message: string): void {
    if (this.main) this.getUIContext().getPromptAction().showToast({ message });
  }

  private async save(): Promise<void> {
    const store = this.store;
    const active = this.active();
    if (!store || !active) return;
    const layout: TabLayout = { ids: this.tabs().map((tab: SshTab) => tab.id), selected: active.id };
    try {
      store.putSync('layout', JSON.stringify(layout));
      await store.flush();
    } catch {
      this.notice('未能保存标签列表，重启后可能无法恢复本次更改');
    }
  }

  private publishTabs(): void {
    if (!this.firstPane.matches(this.first)) this.firstPane = new PaneTabs(this.first);
    if (!this.secondPane.matches(this.second)) this.secondPane = new PaneTabs(this.second);
  }

  private reveal(group: TabGroup): void {
    this.publishTabs();
    this.secondFocused = group === this.second;
    group.controller.focus();
    this.save();
    const active = group.active;
    this.getUIContext().postFrameCallback(new RevealTab(group, active));
  }

  private switchTo(group: TabGroup, tab: SshTab): void {
    if (this.closing || !group.tabs.includes(tab)) return;
    group.select(tab);
    this.reveal(group);
  }

  private createTab(group: TabGroup): void {
    const tab = new SshTab(this.getUIContext(), group.controller);
    if (this.visible) tab.session.foreground();
    group.tabs = group.tabs.concat([tab]);
    group.select(tab);
  }

  private add(group: TabGroup): void {
    if (this.closing || !this.main) return;
    this.createTab(group);
    this.reveal(group);
  }

  private move(group: TabGroup, tab: SshTab): void {
    if (this.closing || !this.main || !group.tabs.includes(tab)) return;
    const target = group === this.first ? this.second : this.first;
    group.move(tab, target);
    if (!group.tabs.length) this.createTab(group);
    this.reveal(target);
  }

  private merge(tab: SshTab): void {
    if (this.closing || !this.main || !this.second.active || !this.tabs().includes(tab)) return;
    this.first.mergeFrom(this.second, tab);
    this.reveal(this.first);
  }

  private confirmClose(group: TabGroup): void {
    const tab = group.active;
    if (!tab || this.closing) return;
    this.getUIContext().showAlertDialog({
      title: `关闭会话 ${group.tabs.indexOf(tab) + 1}？`,
      message: '将断开此标签的连接、中止传输并删除此标签保存的登录信息。其他标签和主机指纹不受影响。',
      primaryButton: { value: '取消', defaultFocus: true, action: () => {} },
      secondaryButton: { value: '关闭并删除', action: () => { this.close(group, tab); } }
    });
  }

  private async close(group: TabGroup, tab: SshTab): Promise<void> {
    if (!this.main || this.closing || tab !== group.active) return;
    if (tab.session.busy) {
      this.notice('正在处理登录信息，请稍后再关闭');
      return;
    }
    this.closing = true;
    tab.session.stop('');
    const removed = await tab.session.forget();
    if (!this.main) return;
    this.closing = false;
    if (!removed) {
      this.notice('无法删除登录信息，已保留标签，请解锁后重试');
      return;
    }
    group.close(tab);
    if (!group.tabs.length) this.createTab(group);
    this.reveal(group);
  }

  private keepScreenOn(enabled: boolean): void {
    this.main?.setWindowKeepScreenOn(enabled).catch((error: Error) => {
      console.error(`TermKit keep screen on (${enabled}) failed: ${error.message}`);
    });
  }

  onPageShow(): void {
    this.visible = true;
    this.keepScreenOn(true);
    this.tabs().forEach((tab: SshTab) => tab.session.foreground());
  }

  onPageHide(): void {
    this.visible = false;
    this.keepScreenOn(false);
    this.tabs().forEach((tab: SshTab) => tab.session.background());
  }

  private keyboardChanged = (height: number): void => {
    this.keyboard = height > 0;
  };

  private windowChanged = (size: window.Size): void => {
    this.horizontal = size.width > size.height;
  };

  aboutToAppear(): void {
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    this.main = context.windowStage.getMainWindowSync();
    this.windowChanged(this.main.getWindowProperties().windowRect);
    this.main.on('windowSizeChange', this.windowChanged);
    this.main.on('keyboardHeightChange', this.keyboardChanged);
    this.previousAvoidMode = this.getUIContext().getKeyboardAvoidMode();
    this.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
    this.restore();
  }

  aboutToDisappear(): void {
    this.main?.off('windowSizeChange', this.windowChanged);
    this.main?.off('keyboardHeightChange', this.keyboardChanged);
    this.main = undefined;
    this.first.controller.dispose();
    this.second.controller.dispose();
    this.tabs().forEach((tab: SshTab) => tab.dispose());
    this.getUIContext().setKeyboardAvoidMode(this.previousAvoidMode);
  }

  onBackPress(): boolean {
    if (this.closing) return true;
    if (!this.keyboard) {
      const tab = this.active();
      if (!tab || tab.session.phase === 'idle') return false;
      tab.session.stop('');
      return true;
    }
    inputMethod.getController().hideTextInput().catch((error: Error) => {
      console.error(`Terminal keyboard hide failed: ${error.message}`);
    });
    return true;
  }

  private span(): number {
    return Math.max(1, (this.horizontal ? this.widthVp : this.heightVp) - 16);
  }

  private portion(ratio: number): number {
    const minimum = Math.min(0.5, (this.horizontal ? 280 : 180) / this.span());
    return Math.max(minimum, Math.min(1 - minimum, ratio));
  }

  @Builder
  private divider() {
    Stack() {
      Row().width(this.horizontal ? 4 : 38).height(this.horizontal ? 38 : 4).borderRadius(2)
        .backgroundColor('#94A3B8')
    }
    .width(this.horizontal ? 16 : '100%').height(this.horizontal ? '100%' : 16)
    .flexShrink(0).backgroundColor('#1C2B3E').accessibilityText('拖动调整两个窗口的大小')
    .responseRegion({ x: this.horizontal ? -8 : 0, y: this.horizontal ? 0 : -8,
      width: this.horizontal ? 32 : '100%', height: this.horizontal ? '100%' : 32 })
    .gesture(PanGesture({ distance: 3 })
      .onActionStart(() => { this.dragStart = this.portion(this.ratio); })
      .onActionUpdate((event: GestureEvent) => {
        const offset = this.horizontal ? event.offsetX : event.offsetY;
        this.ratio = this.portion(this.dragStart + offset / this.span());
      }))
  }

  build() {
    Column() {
      if (this.loadFailed) {
        Text('无法读取会话标签，已停止自动连接。')
        Button('重试').onClick(() => { this.restore(); })
      } else if (this.firstPane.tabs.length === 0) {
        LoadingProgress().width(32).height(32)
      } else {
        Flex({ direction: this.horizontal ? FlexDirection.Row : FlexDirection.Column, alignItems: ItemAlign.Stretch }) {
          WindowPane({ group: this.first, pane: this.firstPane, split: this.secondPane.tabs.length > 0, focused: !this.secondFocused,
            keyboard: this.keyboard, switchTab: (tab: SshTab) => this.switchTo(this.first, tab),
            addTab: () => this.add(this.first), closeTab: () => this.confirmClose(this.first),
            moveTab: (tab: SshTab) => this.move(this.first, tab), mergeTabs: (tab: SshTab) => this.merge(tab) })
            .onTouch((event: TouchEvent) => { if (event.type === TouchType.Down) this.focus(this.first); })
            .flexBasis(0).flexGrow(this.secondPane.tabs.length === 0 ? 1 : this.portion(this.ratio))
          if (this.secondPane.tabs.length > 0) {
            this.divider()
            WindowPane({ group: this.second, pane: this.secondPane, split: true, focused: this.secondFocused,
              keyboard: this.keyboard, switchTab: (tab: SshTab) => this.switchTo(this.second, tab),
              addTab: () => this.add(this.second), closeTab: () => this.confirmClose(this.second),
              moveTab: (tab: SshTab) => this.move(this.second, tab), mergeTabs: (tab: SshTab) => this.merge(tab) })
              .onTouch((event: TouchEvent) => { if (event.type === TouchType.Down) this.focus(this.second); })
              .flexBasis(0).flexGrow(1 - this.portion(this.ratio))
          }
        }.width('100%').height('100%').enabled(!this.closing)
        .onSizeChange((_: SizeOptions, size: SizeOptions) => {
          this.widthVp = Number(size.width);
          this.heightVp = Number(size.height);
        })
      }
    }.width('100%').height('100%').justifyContent(FlexAlign.Center)
  }
}
