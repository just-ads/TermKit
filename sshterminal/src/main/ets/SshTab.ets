import { common } from '@kit.AbilityKit';
import { util } from '@kit.ArkTS';
import { SshConnection } from '@just-ads/sshkit';
import { TerminalSession, TerminalViewController } from '@just-ads/termkit';
import { FileCommands } from './FileCommands';

export interface TabLayout {
  ids: string[];
  selected: string;
}

export function readLayout(value: string): TabLayout {
  const layout = JSON.parse(value) as TabLayout;
  if (!layout || !Array.isArray(layout.ids) || !layout.ids.includes(layout.selected) ||
    layout.ids.some((id: string) => typeof id !== 'string' || !/^(default|[0-9a-f]{32})$/.test(id)) ||
    new Set<string>(layout.ids).size !== layout.ids.length) {
    throw new Error('无效的会话标签记录');
  }
  return layout;
}

// Only opaque IDs and selection are stored in Preferences. SSHKit owns each login.
export class SshTab {
  readonly id: string;
  title?: string;
  readonly session: SshConnection;
  selected: boolean = false;
  // A login form occupies a slot but creates no native VT until first mount.
  terminalSession: TerminalSession = new TerminalSession();
  controller: TerminalViewController;
  private disposed: boolean = false;
  sshAttached: boolean = false;
  private files?: FileCommands;
  private ui: UIContext;

  constructor(ui: UIContext, controller: TerminalViewController,
    id: string = util.generateRandomUUID().replace(/-/g, '').toLowerCase(), persist: boolean = true) {
    this.id = id;
    this.ui = ui;
    this.controller = controller;
    this.session = new SshConnection(
      () => ui.getHostContext() as common.UIAbilityContext,
      () => this.releaseTerminal(),
      (message: string) => ui.getPromptAction().showToast({ message: message }),
      600, persist ? id : undefined);
    this.session.setSelected(false);
    controller.addSession(this.terminalSession);
  }

  select(selected: boolean): void {
    this.selected = selected;
    this.session.setSelected(selected);
  }

  moveTo(target: TerminalViewController): void {
    this.controller.moveSession(this.terminalSession, target);
    this.controller = target;
  }

  commands(): FileCommands {
    if (!this.files) this.files = new FileCommands(this.session, this.ui, () => this.selected);
    return this.files;
  }

  private releaseTerminal(): void {
    const terminal = this.terminalSession;
    if (!this.disposed) {
      this.terminalSession = new TerminalSession();
      this.controller.addSession(this.terminalSession);
      if (this.selected) this.controller.activate(this.terminalSession);
    }
    this.sshAttached = false;
    this.files = undefined;
    terminal.dispose();
  }

  dispose(): void {
    this.disposed = true;
    this.selected = false;
    this.session.dispose();
    this.terminalSession.dispose();
  }
}

// Tab order also includes login forms, whose TerminalSession changes on disconnect.
export class TabGroup {
  readonly controller: TerminalViewController = new TerminalViewController();
  readonly strip: Scroller = new Scroller();
  tabs: SshTab[] = [];
  active?: SshTab;

  select(tab: SshTab): void {
    this.controller.activate(tab.terminalSession);
    if (this.active === tab) return;
    this.active?.select(false);
    this.active = tab;
    tab.select(true);
  }

  private removeAt(index: number): void {
    const removed = this.tabs[index];
    this.tabs = this.tabs.filter((item: SshTab) => item !== removed);
    if (this.active !== removed) return;
    this.active = undefined;
    if (this.tabs.length) this.select(this.tabs[Math.min(index, this.tabs.length - 1)]);
  }

  close(tab: SshTab): void {
    const index = this.tabs.indexOf(tab);
    if (index < 0) throw new Error('标签不属于当前窗口');
    this.removeAt(index);
    tab.dispose();
  }

  move(tab: SshTab, target: TabGroup): void {
    const index = this.tabs.indexOf(tab);
    if (index < 0) throw new Error('标签不属于当前窗口');
    tab.moveTo(target.controller);
    this.removeAt(index);
    target.tabs = target.tabs.concat([tab]);
    target.select(tab);
    target.controller.focus();
  }

  mergeFrom(other: TabGroup, selected: SshTab): void {
    // Retire the visible slot last. Repeated moveSession calls would briefly
    // activate (and potentially resize) hidden terminals in both panes.
    for (const tab of other.tabs) {
      if (tab !== other.active) other.controller.removeSession(tab.terminalSession);
    }
    if (other.active) other.controller.removeSession(other.active.terminalSession);
    for (const tab of other.tabs) {
      this.controller.addSession(tab.terminalSession);
      tab.controller = this.controller;
    }
    this.tabs = this.tabs.concat(other.tabs);
    if (other.active && other.active !== selected) other.active.select(false);
    other.tabs = [];
    other.active = undefined;
    this.select(selected);
    this.controller.focus();
  }
}
