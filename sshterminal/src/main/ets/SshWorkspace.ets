import { FrameCallback, window } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { inputMethod } from '@kit.IMEKit';
import { SshConnection } from '@just-ads/sshkit';
import { TerminalSurface } from '@just-ads/termkit';
import { readLayout, SshTab, TabGroup, TabLayout } from './SshTab';
import { ConnectionPane } from './ConnectionPane';
import { SshConnectOptions } from './SshTerminal';

export interface SshTabOptions extends SshConnectOptions {
  title?: string;
}

export type SshWindowId = 'first' | 'second';
export type SshSplitDirection = 'right' | 'bottom';

export interface SshTabSnapshot {
  id: string;
  title: string;
  windowId: SshWindowId;
  /** 当前焦点窗口的选中标签。 */
  active: boolean;
}

interface WorkspaceBinding {
  open: (options: SshTabOptions) => string;
  connect: (id: string, options: SshConnectOptions) => boolean;
  disconnect: (id: string) => boolean;
  activate: (id: string) => boolean;
  split: (id: string, direction: SshSplitDirection) => boolean;
  move: (id: string, windowId: SshWindowId) => boolean;
  merge: () => boolean;
  focus: (windowId: SshWindowId) => boolean;
  write: (id: string, data: string) => boolean;
  close: (id: string) => Promise<boolean>;
  closeAll: () => Promise<boolean>;
  tabs: () => SshTabSnapshot[];
  foreground: () => void;
  background: () => void;
  back: () => boolean;
}

const bindings = new WeakMap<SshWorkspaceController, WorkspaceBinding>();

export class SshWorkspaceController {
  onTabsChange?: (tabs: SshTabSnapshot[]) => void;

  /** 在挂载且恢复完成后调用。返回新标签 ID；未开始连接时返回空串。 */
  open(options: SshTabOptions): string {
    return bindings.get(this)?.open(options) ?? '';
  }

  /** 复用已断开的标签。true 表示已开始连接，不表示认证成功。 */
  connect(id: string, options: SshConnectOptions): boolean {
    return bindings.get(this)?.connect(id, options) ?? false;
  }

  /** 断开但保留标签和登录信息。 */
  disconnect(id: string): boolean {
    return bindings.get(this)?.disconnect(id) ?? false;
  }

  activate(id: string): boolean {
    return bindings.get(this)?.activate(id) ?? false;
  }

  split(id: string, direction: SshSplitDirection): boolean {
    return bindings.get(this)?.split(id, direction) ?? false;
  }

  move(id: string, windowId: SshWindowId): boolean {
    return bindings.get(this)?.move(id, windowId) ?? false;
  }

  merge(): boolean {
    return bindings.get(this)?.merge() ?? false;
  }

  focus(windowId: SshWindowId): boolean {
    return bindings.get(this)?.focus(windowId) ?? false;
  }

  write(id: string, data: string): boolean {
    return bindings.get(this)?.write(id, data) ?? false;
  }

  /** 不弹窗。持久化工作区同时删除此标签的登录信息，不删除主机指纹。 */
  close(id: string): Promise<boolean> {
    return bindings.get(this)?.close(id) ?? Promise.resolve(false);
  }

  /** 与 close 同样的删除语义；遇到失败即停止，已成功关闭的标签不会恢复。 */
  closeAll(): Promise<boolean> {
    return bindings.get(this)?.closeAll() ?? Promise.resolve(false);
  }

  tabs(): SshTabSnapshot[] {
    return bindings.get(this)?.tabs() ?? [];
  }

  foreground(): void {
    bindings.get(this)?.foreground();
  }

  background(): void {
    bindings.get(this)?.background();
  }

  back(): boolean {
    return bindings.get(this)?.back() ?? false;
  }
}

@Component
struct TabTitle {
  @ObjectLink session: SshConnection;
  title?: string;
  @Prop selected: boolean;
  @Require numberLabel: number;

  build() {
    Row({ space: 6 }) {
      Row().width(7).height(7).borderRadius(4).backgroundColor(this.session.phase === 'ready' ? '#65E8BE' :
        (this.session.phase === 'idle' ? '#94A3B8' : '#FBBF24'))
      Text(`${this.numberLabel}  ${this.title || this.session.host || 'SSH'}`)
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

// Host changes also affect custom tab bars while the built-in strip is hidden.
@Component
struct WorkspaceConnection {
  @Require tab: SshTab;
  @Require group: TabGroup;
  @ObjectLink @Watch('sessionChanged') session: SshConnection;
  @Prop keyboard: boolean;
  @Prop compact: boolean;
  @Prop showShortcuts: boolean;
  @Prop enableFileTransfer: boolean;
  @Require titleChanged: () => void;
  private host: string = '';

  aboutToAppear(): void {
    this.host = this.session.host;
  }

  private sessionChanged(): void {
    if (this.tab.title || this.host === this.session.host) return;
    this.host = this.session.host;
    this.titleChanged();
  }

  build() {
    ConnectionPane({ tab: this.tab, session: this.session, keyboard: this.keyboard, surface: this.group.controller.surface,
      compact: this.compact, showShortcuts: this.showShortcuts, enableFileTransfer: this.enableFileTransfer })
  }
}

@Component
struct WindowPane {
  @Require group: TabGroup;
  @ObjectLink pane: PaneTabs;
  @Prop split: boolean;
  @Prop focused: boolean;
  @Prop keyboard: boolean;
  @Prop showTabs: boolean;
  @Prop showShortcuts: boolean;
  @Prop enableFileTransfer: boolean;
  @Prop enableSplit: boolean;
  @Require titleChanged: () => void;
  @Require switchTab: (tab: SshTab) => void;
  @Require addTab: () => void;
  @Require closeTab: () => void;
  @Require moveTab: (tab: SshTab) => void;
  @Require mergeTabs: (tab: SshTab) => void;
  @State private windowActions: boolean = false;

  @Builder
  private options(tab: SshTab) {
    if (this.enableSplit) {
      Menu() {
        MenuItem({ content: this.split ? '移到另一窗口' : '分屏' }).onClick(() => this.moveTab(tab))
        if (this.split) {
          MenuItem({ content: '合并窗口' }).onClick(() => this.mergeTabs(tab))
        }
      }
    }
  }

  @Builder
  private tabStrip() {
    Row() {
      List({ scroller: this.group.strip,
        initialIndex: Math.max(0, this.pane.tabs.findIndex((tab: SshTab) => tab.id === this.pane.activeId)) }) {
        ForEach(this.pane.tabs, (tab: SshTab, index: number) => {
          ListItem() {
            TabTitle({ session: tab.session, title: tab.title, selected: this.pane.activeId === tab.id, numberLabel: index + 1 })
          }
          .onClick(() => this.switchTab(tab))
          .bindContextMenu(() => { this.options(tab); }, ResponseType.LongPress)
        }, (tab: SshTab, index: number) => `${tab.id}:${index}`)
      }.listDirection(Axis.Horizontal).layoutWeight(1).height(44).scrollBar(BarState.Off)
      Button('+', { type: ButtonType.Normal }).width(44).height(44).fontSize(23).padding(0)
        .backgroundColor(Color.Transparent).fontColor(Color.White).focusable(false)
        .accessibilityText('新建 SSH 标签').onClick(() => this.addTab())
      if (this.pane.tabs.length) {
        if (this.enableSplit) {
          Button('⋯', { type: ButtonType.Normal }).width(44).height(44).fontSize(23).padding(0)
            .backgroundColor(Color.Transparent).fontColor(Color.White).focusable(false)
            .accessibilityText('当前标签的窗口操作')
            .onClick(() => { this.windowActions = !this.windowActions; })
        }
        Button('×', { type: ButtonType.Normal }).width(44).height(44).fontSize(23).padding(0)
          .backgroundColor(Color.Transparent).fontColor(Color.White).focusable(false)
          .accessibilityText('关闭当前 SSH 标签').onClick(() => this.closeTab())
      }
    }.width('100%').backgroundColor('#101923').padding({ left: 6 })
    .border({ width: { bottom: this.split ? 2 : 0 }, color: this.focused ? '#65E8BE' : '#30455D' })
  }

  build() {
    Column() {
      if (this.showTabs) {
        this.tabStrip()
        if (this.windowActions && this.enableSplit && this.pane.activeId) {
          Row({ space: 8 }) {
            Button(this.split ? '移到另一窗口' : '分屏').onClick(() => {
              this.windowActions = false;
              if (this.group.active) this.moveTab(this.group.active);
            })
            if (this.split) {
              Button('合并窗口').onClick(() => {
                this.windowActions = false;
                if (this.group.active) this.mergeTabs(this.group.active);
              })
            }
          }.width('100%').justifyContent(FlexAlign.End).padding(6).backgroundColor('#101923')
        }
      }
      Stack({ alignContent: Alignment.TopStart }) {
        TerminalSurface({ controller: this.group.controller.surface })
        ForEach(this.pane.tabs.filter((tab: SshTab) => tab.id === this.pane.activeId), (tab: SshTab) => {
          WorkspaceConnection({ tab, session: tab.session, keyboard: this.keyboard, group: this.group,
            compact: this.split && this.keyboard && !this.focused, showShortcuts: this.showShortcuts, titleChanged: this.titleChanged,
            enableFileTransfer: this.enableFileTransfer })
        }, (tab: SshTab) => tab.id)
      }.width('100%').layoutWeight(1).clip(true)
    }.width('100%').height('100%').clip(true)
  }
}

@Component
export struct SshWorkspace {
  @Require controller: SshWorkspaceController;
  @Prop showTabs: boolean = true;
  @Prop showShortcuts: boolean = true;
  @Prop enableFileTransfer: boolean = true;
  @Prop @Watch('splitChanged') enableSplit: boolean = true;
  // Storage policy is fixed for the lifetime of this workspace.
  persist: boolean = false;
  private readonly first: TabGroup = new TabGroup();
  private readonly second: TabGroup = new TabGroup();
  @State private firstPane: PaneTabs = new PaneTabs(this.first);
  @State private secondPane: PaneTabs = new PaneTabs(this.second);
  @State private secondFocused: boolean = false;
  @State private horizontal: boolean = false;
  private splitDirection?: SshSplitDirection;
  @State private ratio: number = 0.5;
  @State private widthVp: number = 0;
  @State private heightVp: number = 0;
  private dragStart: number = 0;
  @State private keyboard: boolean = false;
  @State private closing: boolean = false;
  @State private loadFailed: boolean = false;
  private main?: window.Window;
  private store?: preferences.Preferences;
  private restoring: boolean = false;
  private visible: boolean = false;
  private notificationPending: boolean = false;

  private active(): SshTab | undefined {
    return this.secondFocused ? this.second.active : this.first.active;
  }

  private tabs(): SshTab[] {
    return this.first.tabs.concat(this.second.tabs);
  }

  private snapshots(): SshTabSnapshot[] {
    const active = this.active();
    return this.tabs().map((tab: SshTab): SshTabSnapshot => {
      return { id: tab.id, title: tab.title || tab.session.host || 'SSH',
        windowId: tab.controller === this.first.controller ? 'first' : 'second', active: tab === active };
    });
  }

  // Notify outside the mutation / ArkUI lifecycle, once both panes have settled.
  private notifyTabs(): void {
    if (this.notificationPending || !this.controller.onTabsChange) return;
    this.notificationPending = true;
    Promise.resolve().then(() => {
      this.notificationPending = false;
      if (this.ready()) this.controller.onTabsChange?.(this.snapshots());
    }).catch(() => { console.error('SshWorkspace onTabsChange failed'); });
  }

  private ready(): boolean {
    return !!this.main && !this.closing && (!this.persist || !!this.store);
  }

  private find(id: string): SshTab | undefined {
    return this.ready() ? this.tabs().find((tab: SshTab) => tab.id === id) : undefined;
  }

  private groupOf(tab: SshTab): TabGroup {
    return tab.controller === this.first.controller ? this.first : this.second;
  }

  private focus(group: TabGroup): boolean {
    if (!this.ready() || !group.active) return false;
    const changed = this.secondFocused !== (group === this.second);
    this.secondFocused = group === this.second;
    group.controller.focus();
    if (changed) {
      this.save();
      this.notifyTabs();
    }
    return true;
  }

  private async restore(): Promise<void> {
    if (!this.persist || !this.main || this.restoring || this.store) return;
    this.restoring = true;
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
      for (const id of layout.ids) tabs.push(new SshTab(ui, this.first.controller, id, this.persist));
      this.first.tabs = tabs;
      this.first.select(tabs[layout.ids.indexOf(layout.selected)]);
      this.first.controller.focus();
      if (this.visible) tabs.forEach((tab: SshTab) => tab.session.foreground());
      this.store = store;
    } catch {
      tabs.forEach((tab: SshTab) => tab.dispose());
      if (!this.main) return;
      this.first.tabs = [];
      this.first.active = undefined;
      this.loadFailed = true;
    } finally {
      this.restoring = false;
    }
    this.publishTabs();
  }

  private notice(message: string): void {
    if (this.main) this.getUIContext().getPromptAction().showToast({ message });
  }

  private async save(): Promise<void> {
    const store = this.store;
    const active = this.active();
    if (!store) return;
    try {
      if (active) {
        const layout: TabLayout = { ids: this.tabs().map((tab: SshTab) => tab.id), selected: active.id };
        store.putSync('layout', JSON.stringify(layout));
      } else {
        store.deleteSync('layout');
      }
      await store.flush();
    } catch {
      this.notice('未能保存标签列表，重启后可能无法恢复本次更改');
    }
  }

  private publishTabs(): void {
    if (!this.firstPane.matches(this.first)) this.firstPane = new PaneTabs(this.first);
    if (!this.secondPane.matches(this.second)) this.secondPane = new PaneTabs(this.second);
    this.notifyTabs();
  }

  private reveal(group: TabGroup): void {
    this.secondFocused = group === this.second;
    this.publishTabs();
    if (group.active) group.controller.focus();
    this.save();
    if (this.showTabs && group.active) this.getUIContext().postFrameCallback(new RevealTab(group, group.active));
  }

  private switchTo(group: TabGroup, tab: SshTab): boolean {
    if (!this.ready() || !group.tabs.includes(tab)) return false;
    if (group.active === tab) return this.focus(group);
    group.select(tab);
    this.reveal(group);
    return true;
  }

  private connect(tab: SshTab, options: SshConnectOptions): boolean {
    const session = tab.session;
    if (!this.visible || tab.session.phase !== 'idle' || session.busy || session.saving || session.blocked ||
      !options || typeof options.host !== 'string' || !options.host.trim() ||
      typeof options.username !== 'string' || !options.username.trim() || typeof options.password !== 'string' ||
      !options.password || (options.port !== undefined && (!Number.isInteger(options.port) ||
      options.port < 1 || options.port > 65535))) return false;
    session.selectAuth(false);
    session.host = options.host;
    session.portText = String(options.port ?? 22);
    session.user = options.username;
    session.password = options.password;
    session.submit();
    session.password = '';
    return session.phase === 'connecting';
  }

  private disconnect(id: string): boolean {
    const tab = this.find(id);
    if (!tab || tab.session.busy || tab.session.saving) return false;
    tab.session.stop('');
    return !tab.session.blocked;
  }

  private write(id: string, data: string): boolean {
    const tab = this.find(id);
    if (!tab || typeof data !== 'string' || !data) return false;
    try {
      return tab.session.write(data);
    } catch {
      tab.session.stop('SSH 写入失败');
      return false;
    }
  }

  private createTab(group: TabGroup, options?: SshTabOptions): SshTab | undefined {
    const tab = new SshTab(this.getUIContext(), group.controller, undefined, this.persist);
    if (options) {
      // Submit before selection can start an automatic asset-store lookup.
      if (!this.connect(tab, options)) {
        tab.dispose();
        return undefined;
      }
      tab.title = options.title?.trim();
    }
    if (this.visible) tab.session.foreground();
    group.tabs = group.tabs.concat([tab]);
    group.select(tab);
    return tab;
  }

  private open(options: SshTabOptions): string {
    if (!this.ready() || !this.visible || !options ||
      (options.title !== undefined && typeof options.title !== 'string')) return '';
    const group = this.secondFocused ? this.second : this.first;
    const tab = this.createTab(group, options);
    if (!tab) return '';
    this.reveal(group);
    return tab.id;
  }

  private add(group: TabGroup): void {
    if (!this.ready()) return;
    this.createTab(group);
    this.reveal(group);
  }

  private split(id: string, direction: SshSplitDirection): boolean {
    const tab = this.find(id);
    if (!tab || !this.enableSplit || this.second.active || (direction !== 'right' && direction !== 'bottom')) return false;
    this.splitDirection = direction;
    this.horizontal = direction === 'right';
    return this.move(this.first, tab);
  }

  private moveTo(id: string, windowId: SshWindowId): boolean {
    const tab = this.find(id);
    if (!tab || !this.enableSplit || !this.second.active || (windowId !== 'first' && windowId !== 'second')) return false;
    const source = this.groupOf(tab);
    if ((source === this.first) === (windowId === 'first')) return false;
    return this.move(source, tab);
  }

  private move(group: TabGroup, tab: SshTab): boolean {
    if (!this.ready() || !this.enableSplit || !group.tabs.includes(tab)) return false;
    const target = group === this.first ? this.second : this.first;
    group.move(tab, target);
    if (!group.tabs.length) this.createTab(group);
    this.reveal(target);
    return true;
  }

  private splitChanged(): void {
    if (!this.enableSplit) this.merge(this.active());
  }

  private merge(tab?: SshTab): boolean {
    if (!this.ready() || !tab || !this.second.active || !this.tabs().includes(tab)) return false;
    this.first.mergeFrom(this.second, tab);
    this.resetDirection();
    this.reveal(this.first);
    return true;
  }

  private resetDirection(): void {
    this.splitDirection = undefined;
    if (this.main) this.windowChanged(this.main.getWindowProperties().windowRect);
  }

  private confirmClose(group: TabGroup): void {
    const tab = group.active;
    if (!tab || !this.ready()) return;
    this.getUIContext().showAlertDialog({
      title: `关闭会话 ${group.tabs.indexOf(tab) + 1}？`,
      message: this.persist ? '将断开此标签的连接、中止传输并删除此标签保存的登录信息。其他标签和主机指纹不受影响。' :
        '将断开此标签的连接并中止传输。其他标签和主机指纹不受影响。',
      primaryButton: { value: '取消', defaultFocus: true, action: () => {} },
      secondaryButton: { value: this.persist ? '关闭并删除' : '关闭', action: () => {
        if (group.active === tab) this.closeTabs([tab], group);
      } }
    });
  }

  private async closeTabs(tabs: SshTab[], keepPane?: TabGroup): Promise<boolean> {
    if (!this.ready()) return false;
    if (!tabs.length) return true;
    if (tabs.some((tab: SshTab) => tab.session.busy || tab.session.saving)) {
      this.notice('正在处理登录信息，请稍后再关闭');
      return false;
    }
    this.closing = true;
    const removed: SshTab[] = [];
    try {
      for (const tab of tabs) {
        if (tab.session.busy || tab.session.saving) return false;
        tab.session.stop('');
        if (this.persist && !(await tab.session.forget())) {
          this.notice('无法删除登录信息，已保留标签，请解锁后重试');
          return false;
        }
        if (!this.main) return false;
        removed.push(tab);
      }
      return true;
    } finally {
      if (this.main) {
        // Apply the completed deletions together, without auto-restoring intermediate selections.
        for (const tab of removed.filter((item: SshTab) => !item.selected)) this.groupOf(tab).close(tab);
        for (const tab of removed.filter((item: SshTab) => item.selected)) this.groupOf(tab).close(tab);
        this.closing = false;
        // UI close keeps a login form in the pane. Controller close never creates a replacement.
        if (keepPane && !keepPane.active) this.createTab(keepPane);
        if (!this.first.active && this.second.active) this.first.mergeFrom(this.second, this.second.active);
        if (!this.second.active) this.resetDirection();
        if (!this.enableSplit && this.second.active) {
          this.merge(this.active());
        } else {
          this.reveal(this.secondFocused && this.second.active ? this.second : this.first);
        }
      }
    }
  }

  private foreground(): void {
    if (this.visible) return;
    this.visible = true;
    this.tabs().forEach((tab: SshTab) => tab.session.foreground());
  }

  private enterBackground(): void {
    if (!this.visible) return;
    this.visible = false;
    this.tabs().forEach((tab: SshTab) => tab.session.background());
  }

  private keyboardChanged = (height: number): void => {
    this.keyboard = height > 0;
  };

  private windowChanged = (size: window.Size): void => {
    this.horizontal = this.splitDirection ? this.splitDirection === 'right' : size.width > size.height;
  };

  private bindController(): void {
    bindings.set(this.controller, {
      open: (options: SshTabOptions) => this.open(options),
      connect: (id: string, options: SshConnectOptions) => {
        const tab = this.find(id);
        if (!tab) return false;
        const host = tab.session.host;
        const started = this.connect(tab, options);
        if (!tab.title && host !== tab.session.host) this.notifyTabs();
        return started;
      },
      disconnect: (id: string) => this.disconnect(id),
      activate: (id: string) => {
        const tab = this.find(id);
        return tab ? this.switchTo(this.groupOf(tab), tab) : false;
      },
      split: (id: string, direction: SshSplitDirection) => this.split(id, direction),
      move: (id: string, windowId: SshWindowId) => this.moveTo(id, windowId),
      merge: () => this.merge(this.active()),
      focus: (windowId: SshWindowId) => {
        if (windowId !== 'first' && windowId !== 'second') return false;
        return this.focus(windowId === 'first' ? this.first : this.second);
      },
      write: (id: string, data: string) => this.write(id, data),
      close: (id: string) => {
        const tab = this.find(id);
        return tab ? this.closeTabs([tab]) : Promise.resolve(false);
      },
      closeAll: () => this.closeTabs(this.tabs()),
      tabs: () => this.snapshots(),
      foreground: () => this.foreground(),
      background: () => this.enterBackground(),
      back: () => this.back()
    });
  }

  aboutToAppear(): void {
    if (bindings.has(this.controller)) throw new Error('同一个 SshWorkspaceController 不能同时绑定多个工作区');
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    this.main = context.windowStage.getMainWindowSync();
    this.windowChanged(this.main.getWindowProperties().windowRect);
    this.keyboardChanged(this.main.getWindowAvoidArea(window.AvoidAreaType.TYPE_KEYBOARD).bottomRect.height);
    this.main.on('windowSizeChange', this.windowChanged);
    this.main.on('keyboardHeightChange', this.keyboardChanged);
    this.bindController();
    this.foreground();
    if (this.persist) this.restore();
    else this.notifyTabs();
  }

  aboutToDisappear(): void {
    if (this.main) bindings.delete(this.controller);
    this.main?.off('windowSizeChange', this.windowChanged);
    this.main?.off('keyboardHeightChange', this.keyboardChanged);
    this.main = undefined;
    this.store = undefined;
    this.visible = false;
    this.first.controller.dispose();
    this.second.controller.dispose();
    this.tabs().forEach((tab: SshTab) => tab.dispose());
  }

  private back(): boolean {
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
      } else if (this.persist && this.firstPane.tabs.length === 0 && !this.store) {
        LoadingProgress().width(32).height(32)
      } else {
        Flex({ direction: this.horizontal ? FlexDirection.Row : FlexDirection.Column, alignItems: ItemAlign.Stretch }) {
          WindowPane({ group: this.first, pane: this.firstPane, split: this.secondPane.tabs.length > 0, focused: !this.secondFocused,
            showTabs: this.showTabs, showShortcuts: this.showShortcuts, enableFileTransfer: this.enableFileTransfer,
            enableSplit: this.enableSplit, titleChanged: () => this.notifyTabs(),
            keyboard: this.keyboard, switchTab: (tab: SshTab) => this.switchTo(this.first, tab),
            addTab: () => this.add(this.first), closeTab: () => this.confirmClose(this.first),
            moveTab: (tab: SshTab) => this.move(this.first, tab), mergeTabs: (tab: SshTab) => this.merge(tab) })
            .onTouch((event: TouchEvent) => { if (event.type === TouchType.Down) this.focus(this.first); })
            .flexBasis(0).flexGrow(this.secondPane.tabs.length === 0 ? 1 : this.portion(this.ratio))
          if (this.secondPane.tabs.length > 0) {
            this.divider()
            WindowPane({ group: this.second, pane: this.secondPane, split: true, focused: this.secondFocused,
              showTabs: this.showTabs, showShortcuts: this.showShortcuts, enableFileTransfer: this.enableFileTransfer,
              enableSplit: this.enableSplit, titleChanged: () => this.notifyTabs(),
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
