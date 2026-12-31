import { common } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { cryptoFramework } from '@kit.CryptoArchitectureKit';
import { util } from '@kit.ArkTS';
import { systemDateTime } from '@kit.BasicServicesKit';
import { createClient, SshClient } from 'libsshkit.so';
import { LoginProfile, SavedLogin, loadLogin, saveLogin, forgetLogin, rejectSavedKey } from './SavedLogin';
import { readPrivateKey } from './PrivateKey';
import { SshFiles } from './SshFiles';

function hostKey(host: string, targetPort: number): string {
  // Keep even long DNS names within the Preferences key size limit.
  const md = cryptoFramework.createMd('SHA256');
  md.updateSync({ data: new util.TextEncoder().encodeInto(`[${host}]:${targetPort}`) });
  return new util.Base64Helper().encodeToStringSync(md.digestSync().data);
}

// Preferences exposes putSync to other instances before flush has succeeded.
const pendingHosts = new Set<string>();

@Observed
export class SshConnection {
  private context: () => common.UIAbilityContext;
  private onClosed: () => void;
  private onWarning: (message: string) => void;
  private readonly client: () => SshClient;
  private readonly profile?: LoginProfile;
  readonly files: SshFiles;

  constructor(context: () => common.UIAbilityContext,
    onClosed: () => void, onWarning: (message: string) => void, backgroundSeconds: number = 600, profileId?: string) {
    if (!Number.isInteger(backgroundSeconds) || backgroundSeconds < -1 || backgroundSeconds > 2147483) {
      throw new RangeError('后台保留时间必须为 -1 或 0 至 2147483 的整数秒');
    }
    this.backgroundSeconds = backgroundSeconds;
    this.context = context;
    this.onClosed = onClosed;
    this.onWarning = onWarning;
    if (profileId !== undefined) this.profile = new LoginProfile(profileId);
    try {
      // Keep the N-API receiver out of the @Observed proxy.
      const client = createClient();
      this.client = () => client;
      this.files = new SshFiles(client, () => !this.disposed && !this.stopping && this.phase === 'ready');
    } catch (error) {
      this.profile?.dispose();
      throw error as Error;
    }
  }

  write(data: string): boolean {
    return !this.disposed && !this.stopping && this.phase === 'ready' && this.client().write(data);
  }

  port(): Object {
    if (this.disposed) throw new Error('SSH 连接已释放');
    return this.client().port();
  }

  submit(): void {
    if (this.disposed || this.busy) return;
    if (this.canUseSaved) this.restore(false);
    else this.start();
  }

  get canUseSaved(): boolean {
    return this.hasLogin && (this.useKey ? this.hasSavedKey && !this.keySelected && !this.importFailed :
      !this.hasSavedKey && !this.password);
  }

  get keySelected(): boolean {
    return this.privateKey.length > 0;
  }

  selectAuth(useKey: boolean): void {
    if (this.disposed || this.busy || this.phase !== 'idle' || useKey === this.useKey) return;
    this.edited = true;
    this.useKey = useKey;
    this.keyRejected = useKey && this.savedKeyRejected;
    this.message = '';
    this.clearInputs();
  }

  async importPrivateKey(uri: string): Promise<void> {
    if (this.disposed || this.busy || !this.useKey || this.phase !== 'idle') return;
    const id = this.generation;
    this.busy = true;
    this.edited = true;
    this.clearInputs();
    try {
      const key = await readPrivateKey(uri);
      if (!this.disposed && id === this.generation) {
        this.privateKey = key;
        this.keyRejected = false;
        this.message = '';
      }
    } catch {
      if (this.disposed || id !== this.generation) return;
      this.importFailed = true;
      this.message = '无法读取私钥，请选择不超过 8 KiB 的 OpenSSH 或 PEM 私钥文件，不能使用公钥';
    } finally {
      if (!this.disposed) this.busy = false;
    }
  }

  private clearInputs(): void {
    this.password = '';
    this.passphrase = '';
    this.privateKey = '';
    this.importFailed = false;
  }

  dispose(): void {
    if (this.disposed) return;
    this.clearExpiry();
    this.visible = false;
    this.disposed = true;
    this.busy = false;
    this.saving = false;
    this.clearInputs();
    this.profile?.dispose();
    try {
      this.stop('');
    } finally {
      this.client().dispose();
    }
  }

  host: string = '';
  portText: string = '22';
  user: string = '';
  password: string = '';
  useKey: boolean = false;
  passphrase: string = '';
  hasSavedKey: boolean = false;
  keyRejected: boolean = false;
  private savedKeyRejected: boolean = false;
  private privateKey: string = '';
  private importFailed: boolean = false;
  private disposed: boolean = false;
  private stopping: boolean = false;
  phase: string = 'idle';
  message: string = '';
  fingerprint: string = '';
  saving: boolean = false;
  blocked: boolean = false;
  generation: number = 0;
  private store?: preferences.Preferences;
  private hostId: string = '';
  private known: string = '';
  private visible: boolean = false;
  private selected: boolean = true;
  busy: boolean = false;
  hasLogin: boolean = false;
  private paused: boolean = false;
  edited: boolean = false;
  private pending?: SavedLogin;
  private tryingSavedKey: boolean = false;
  private backgroundSeconds: number;
  private deadline: number = -1;
  private expiry: number = -1;
  private probeUntil: number = -1;

  private now(): number {
    // STARTUP includes time spent asleep and is unaffected by wall-clock changes.
    return systemDateTime.getUptime(systemDateTime.TimeType.STARTUP, false);
  }

  private clearExpiry(): void {
    if (this.expiry !== -1) clearTimeout(this.expiry);
    this.expiry = -1;
    this.deadline = -1;
  }

  private expireAfter(id: number): void {
    if (this.disposed || this.visible || id !== this.generation || this.deadline < 0) return;
    const remaining = this.deadline - this.now();
    if (remaining <= 0) {
      this.stop('后台保留时间已到');
      return;
    }
    this.expiry = setTimeout(() => this.expireAfter(id), remaining);
  }

  setSelected(selected: boolean): void {
    if (this.disposed || this.selected === selected) return;
    this.selected = selected;
    if (selected && this.visible && this.phase === 'idle') this.restore(true);
  }

  private canAutoRestore(): boolean {
    return this.visible && this.selected && !this.paused && !this.edited && !this.blocked;
  }

  foreground(): void {
    if (this.disposed || this.visible) return;
    this.visible = true;
    const expired = this.deadline >= 0 && this.now() >= this.deadline;
    this.clearExpiry();
    if (expired) this.stop('后台保留时间已到');
    if (this.phase === 'ready') {
      this.probeUntil = this.now() + 30000;
      this.client().probe();
      return;
    }
    this.restore(true);
  }

  background(): void {
    if (!this.visible) return;
    this.visible = false;
    this.probeUntil = -1;
    if (this.phase !== 'idle' && this.backgroundSeconds !== -1) {
      this.deadline = this.now() + this.backgroundSeconds * 1000;
      this.expireAfter(this.generation);
    }
  }
  private async restore(automatic: boolean): Promise<void> {
    if (this.disposed || !this.profile || this.phase !== 'idle' || this.busy || this.saving || this.blocked) return;
    if (automatic && !this.canAutoRestore()) return;
    const id = this.generation;
    this.busy = true;
    try {
      const login = await this.profile.run(loadLogin);
      if (this.disposed || id !== this.generation) return;
      this.hasLogin = login !== undefined;
      this.hasSavedKey = login?.privateKey !== undefined;
      if (!login || !this.visible || (automatic && !this.canAutoRestore())) return;
      if (!automatic && (this.host !== login.host || this.portText !== String(login.port) || this.user !== login.user ||
        this.useKey !== this.hasSavedKey)) {
        this.message = this.useKey ? '连接信息已修改，请重新选择私钥' : '连接信息已修改，请输入密码';
        return;
      }
      this.host = login.host;
      this.portText = String(login.port);
      this.user = login.user;
      this.useKey = this.hasSavedKey;
      this.savedKeyRejected = login.rejected === true;
      this.keyRejected = this.savedKeyRejected || (!automatic && this.useKey && this.keyRejected);
      if (automatic && this.keyRejected) {
        this.paused = true;
        this.message = '上次私钥认证失败，自动连接已暂停';
        return;
      }
      this.start(login, automatic);
    } catch {
      if (this.disposed || id !== this.generation) return;
      this.hasLogin = true;
      this.message = '无法读取已保存的连接，请解锁设备后重试或忘记连接';
    } finally {
      if (!this.disposed) this.busy = false;
    }
  }

  private async remember(login: SavedLogin): Promise<void> {
    if (this.disposed || !this.profile) return;
    this.busy = true;
    try {
      await this.profile.run((alias: string) => saveLogin(alias, login));
      if (this.disposed) return;
      this.hasLogin = true;
      this.hasSavedKey = login.privateKey !== undefined;
      this.savedKeyRejected = false;
      this.keyRejected = false;
    } catch {
      if (this.disposed) return;
      this.paused = true;
      this.onWarning('保存失败，原有连接可能仍保留');
    } finally {
      if (!this.disposed) this.busy = false;
    }
  }

  private async pauseSavedKey(): Promise<void> {
    if (this.disposed || !this.profile) return;
    this.busy = true;
    try {
      await this.profile.run(rejectSavedKey);
    } catch {
      if (!this.disposed) this.onWarning('无法保存暂停状态，重启后可能再次尝试连接');
    } finally {
      if (!this.disposed) this.busy = false;
    }
  }

  async forget(): Promise<boolean> {
    if (this.disposed || !this.profile || this.busy || this.phase !== 'idle') return false;
    this.busy = true;
    this.paused = true;
    try {
      await this.profile.run(forgetLogin);
      if (this.disposed) return true;
      this.hasLogin = false;
      this.hasSavedKey = false;
      this.savedKeyRejected = false;
      this.keyRejected = false;
      this.useKey = false;
      this.host = '';
      this.portText = '22';
      this.user = '';
      this.clearInputs();
      this.message = '已忘记连接，保留主机指纹';
      return true;
    } catch {
      if (!this.disposed) this.message = '未能删除已保存的连接，请重试';
      return false;
    } finally {
      if (!this.disposed) this.busy = false;
    }
  }

  private async start(saved?: SavedLogin, automatic: boolean = false): Promise<void> {
    if (this.disposed || this.phase !== 'idle' || this.saving || this.blocked) return;
    const key = saved ? saved.privateKey : this.privateKey;
    const replacePhrase = this.useKey && (this.passphrase.length > 0 || this.keyRejected);
    const secret = saved && !replacePhrase ? saved.password : (this.useKey ? this.passphrase : this.password);
    if (this.useKey && !key) {
      this.message = '请选择私钥文件';
      return;
    }
    const host = this.host.trim().toLowerCase().replace(/^\[([0-9a-f:.]+)\]$/, '$1');
    const targetPort = Number(this.portText);
    if (!host || /[\s\x00/@?#\[\]]/.test(host) || (host.includes(':') && !host.includes('::') &&
      host.split(':').length < 3) || !/^\d{1,5}$/.test(this.portText) || targetPort < 1 || targetPort > 65535 ||
      !this.user.trim() || (!this.useKey && !secret) || this.user.includes('\x00') || secret.includes('\x00')) {
      this.message = this.useKey ? '请检查主机、端口（1–65535）、用户名和私钥口令' : '请输入主机、端口（1–65535）、用户名和密码';
      return;
    }
    this.host = host;
    this.portText = String(targetPort);
    this.phase = 'connecting';
    this.message = '';
    const id = ++this.generation;
    const user = this.user.trim();
    const useKey = this.useKey;
    this.password = '';
    this.passphrase = '';
    try {
      const hostId = hostKey(host, targetPort);
      // Open the preferences file asynchronously. Read the cached pin and check
      // pending writes in one turn, after validating the connection attempt.
      const store = await preferences.getPreferences(this.context(), { name: 'ssh_known_hosts' });
      if (this.disposed || id !== this.generation) return;
      if (automatic && !this.canAutoRestore()) {
        // No native connection exists yet. Leave the next selection free to restore.
        this.clearExpiry();
        this.phase = 'idle';
        return;
      }
      if (pendingHosts.has(hostId)) {
        this.stop('主机指纹尚未保存，请稍后重试');
        return;
      }
      this.hostId = hostId;
      this.store = store;
      const known = store.getSync(hostId, '');
      if (typeof known !== 'string' || (!known && store.hasSync(hostId))) {
        this.stop('已保存的主机指纹无效，连接已阻止');
        return;
      }
      if (saved && (!known || known !== saved.fingerprint)) {
        this.stop('已保存的连接与主机指纹不匹配，已阻止自动认证');
        return;
      }
      this.known = known;
      this.tryingSavedKey = useKey && !!saved && !replacePhrase;
      if (this.profile && (!saved || replacePhrase)) {
        this.pending = { host, port: targetPort, user, password: secret, fingerprint: '' };
        if (useKey) this.pending.privateKey = key;
      }
    } catch {
      if (!this.disposed && id === this.generation) this.stop('无法读取主机指纹，连接已阻止');
      return;
    }
    try {
      const notify = (state: string, detail: string): void => this.notify(id, state, detail);
      if (useKey) this.client().connect(host, targetPort, user, secret, this.known, notify, key);
      else this.client().connect(host, targetPort, user, secret, this.known, notify);
    } catch {
      this.stop('无法启动 SSH 连接');
    }
  }

  private notify(id: number, state: string, detail: string): void {
    if (this.disposed || id !== this.generation) return;
    if (state === 'changed' || (state === 'verify' && this.known)) {
      this.stop(`主机指纹已变更，已阻止连接。请联系管理员核对。\n原指纹：${this.known}\n新指纹：${detail}`);
    } else if (state === 'verify' && this.phase === 'connecting' && detail.trim()) {
      this.fingerprint = detail;
      this.phase = 'verify';
    } else if (state === 'ready' && this.phase === 'connecting' && this.known) {
      this.phase = 'ready';
      this.edited = false;
      this.paused = false;
      this.clearInputs();
      if (this.pending) {
        this.pending.fingerprint = this.known;
        this.remember(this.pending);
        this.pending = undefined;
      }
    } else if (state === 'keyRejected' && this.phase === 'connecting' && this.useKey) {
      this.paused = true;
      this.keyRejected = true;
      if (this.tryingSavedKey) {
        this.savedKeyRejected = true;
        this.pauseSavedKey();
      }
      this.stop(detail);
    } else if (state === 'error' || state === 'closed') {
      // A normal shell EOF (e.g. `exit`) is not a failed transport probe.
      const retry = state === 'error' && this.phase === 'ready' && this.canAutoRestore() &&
        this.now() <= this.probeUntil;
      this.stop(state === 'error' ? (detail || 'SSH 连接失败') : 'SSH 连接已关闭');
      if (retry) this.restore(true);
    } else {
      this.stop('SSH 连接状态异常，已断开');
    }
  }

  async trust(id: number): Promise<void> {
    const store = this.store;
    if (this.disposed || id !== this.generation || this.phase !== 'verify' || this.saving || !store) return;
    const key = this.hostId;
    const fingerprint = this.fingerprint;
    if (pendingHosts.has(key)) {
      this.stop('主机指纹尚未保存，请稍后重试');
      return;
    }
    this.saving = true;
    this.phase = 'connecting';
    let writing = false;
    let rollbackFailed = false;
    pendingHosts.add(key);
    try {
      // A different session may have accepted this host while our prompt was open.
      if (store.hasSync(key)) {
        if (store.getSync(key, '') !== fingerprint) {
          this.stop('主机指纹与已保存的记录不匹配，连接已阻止');
          return;
        }
      } else {
        writing = true;
        store.putSync(key, fingerprint);
        await store.flush();
      }
    } catch {
      if (writing) {
        try {
          store.deleteSync(key);
        } catch {
          // Do not let any other client authenticate against an unflushed key.
          rollbackFailed = true;
        }
      }
      if (!this.disposed && id === this.generation) {
        if (rollbackFailed) this.blocked = true;
        this.stop(rollbackFailed ? '清除未保存的指纹失败，请重启应用' : '保存主机指纹失败，已阻止连接');
      }
      return;
    } finally {
      if (!rollbackFailed) pendingHosts.delete(key);
      if (!this.disposed) this.saving = false;
    }
    if (this.disposed || id !== this.generation) return;
    this.known = fingerprint;
    try {
      this.client().confirm();
    } catch {
      this.stop('确认主机指纹失败');
    }
  }

  stop(reason: string): void {
    this.clearExpiry();
    this.probeUntil = -1;
    if (this.stopping) return;
    if (this.phase === 'idle') {
      // Asset Store restore and key import run before a native attempt exists.
      if (this.busy && !reason) {
        ++this.generation;
        this.paused = true;
        this.clearInputs();
      }
      return;
    }
    this.stopping = true;
    if (!reason) this.paused = true;
    this.pending = undefined;
    this.tryingSavedKey = false;
    if (!reason) this.clearInputs();
    ++this.generation;
    this.message = reason;
    this.fingerprint = '';
    this.files.invalidate();
    try {
      this.onClosed();
    } finally {
      // dispose() owns permanent teardown, including when called by onClosed.
      try {
        if (!this.disposed) this.client().disconnect();
      } catch {
        this.blocked = true;
        this.message = 'SSH 断开失败，请重启应用';
      }
      this.phase = 'idle';
      this.stopping = false;
    }
  }

}
