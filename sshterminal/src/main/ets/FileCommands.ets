import { common } from '@kit.AbilityKit';
import { UIContext } from '@kit.ArkUI';
import { fileIo as fs, fileUri, picker } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import { BusinessError, systemDateTime } from '@kit.BasicServicesKit';
import { FileEntry, FileError, FileProgress, FileResult, SshConnection } from '@just-ads/sshkit';
import { LocalCommandResult, TransferReporter } from '@just-ads/termkit';
import { completePath } from './PathCompletion';

// Parse flags only before the reference. The registered name and destination may contain spaces.
const PUSH_PREFIX = /^push(?:\s+(-f|--force))?(?=\s|$)\s*/;
const MAX_SOURCES = 50;
const INVALID_SOURCE = '引用无效或已过期，请重新输入 push 选择文件。';

interface DirectorySnapshot {
  directory: string;
  expires: number;
  entries: FileEntry[];
}

interface UploadSource {
  token: string;
  uri: string;
  name: string;
  ino: bigint;
}

interface PushReference {
  source: UploadSource;
  ref: string;
  tail: string;
}

function validPath(path: string): boolean {
  return path.startsWith('/') && !path.includes('//') && !/(^|\/)\.{1,2}(\/|$)/.test(path) &&
    !/[\x00-\x1f\x7f-\x9f\u2028\u2029]/.test(path);
}

function failure(code: string): string {
  switch (code) {
    case 'NOT_READY':
    case 'DISCONNECTED': return 'SSH 连接已断开，请重新执行。';
    case 'CANCELLED': return '已取消传输。';
    case 'BUSY': return '已有传输任务，请稍后重试。';
    case 'INVALID_PATH': return '远端路径无效，请使用绝对路径。';
    case 'EXISTS': return '目标文件已存在，未覆盖。';
    case 'NOT_REGULAR': return '目标不是普通文件，不能覆盖目录、符号链接或特殊文件。';
    case 'NOT_FOUND': return '远端文件或目录不存在。';
    case 'DENIED': return '远端拒绝访问，请检查权限。';
    case 'UNSUPPORTED':
    case 'UNAVAILABLE': return '服务器不支持此传输方式。';
    case 'LOCAL_IO': return '无法读写本地文件，请重新选择。';
    case 'REMOTE_IO': return '远端读写失败，请检查目录、权限和剩余空间。';
    case 'PROTOCOL': return '服务器返回了异常的传输响应。';
    case 'LIMIT': return '超出文件传输限制。';
    default: return '文件操作失败，请检查文件和连接后重试。';
  }
}

// Owned by one authenticated session. Console history holds the token and name, never the picker URI.
export class FileCommands {
  private readonly sources: Map<string, UploadSource> = new Map();
  private directories: DirectorySnapshot[] = [];
  private readonly session: SshConnection;
  private readonly id: number;
  private readonly ui: UIContext;
  private readonly selected: () => boolean;

  constructor(session: SshConnection, ui: UIContext, selected: () => boolean) {
    this.session = session;
    this.id = session.generation;
    this.ui = ui;
    this.selected = selected;
  }

  private checkSession(): void {
    if (this.session.generation !== this.id || this.session.phase !== 'ready') throw new FileError('DISCONNECTED');
  }

  private remember(source: UploadSource): void {
    this.sources.delete(source.token);
    this.sources.set(source.token, source);
    if (this.sources.size > MAX_SOURCES) {
      this.sources.delete(this.sources.keys().next().value);
    }
  }

  private sourceFailure(source: UploadSource, code: number): LocalCommandResult {
    switch (code) {
      case 201:
      case 13900001:
      case 13900012:
        this.sources.delete(source.token);
        return { message: '文件读取授权已失效，请输入 push 重新选择文件。' };
      case 13900002:
      case 13900018:
      case 13900019:
        this.sources.delete(source.token);
        return { message: '原文件已删除、移动或不再是普通文件，请输入 push 重新选择文件。' };
      default:
        return { message: '暂时无法读取本地文件，请重试或输入 push 重新选择文件。' };
    }
  }

  async execute(raw: string, reporter: TransferReporter): Promise<LocalCommandResult> {
    try {
      this.checkSession();
      const command = raw.trimStart();
      const view = new picker.DocumentViewPicker(this.ui.getHostContext() as common.UIAbilityContext);
      const push = PUSH_PREFIX.exec(command);
      const prefix = push && push[1] ? `push ${push[1]}` : 'push';
      if (push && push[0].length === command.length) {
        const options = new picker.DocumentSelectOptions();
        options.maxSelectNumber = 1;
        const uris = await view.select(options);
        this.checkSession();
        if (!uris.length) return { message: '已取消选择。' };
        const name = new fileUri.FileUri(uris[0]).name;
        if (!name || name.includes('/') || !validPath(`/${name}`)) return { message: '不支持此文件名。' };
        let stat: fs.Stat;
        try {
          const file = await fs.open(uris[0], fs.OpenMode.READ_ONLY);
          try {
            stat = await fs.stat(file.fd);
          } finally {
            await fs.close(file);
          }
        } catch {
          return { message: '无法读取所选文件，请输入 push 重新选择文件。' };
        }
        this.checkSession();
        if (!stat.isFile()) return { message: '请选择普通文件。' };
        let token: string;
        do {
          token = `tk://${util.generateRandomUUID().slice(0, 8)}`;
        } while (this.sources.has(token));
        const ref = `${token}/${name}`;
        this.remember({ token, uri: uris[0], name, ino: stat.ino });
        return { message: `已选 ${name}，请追加远端路径，例如 /tmp/`, input: `${prefix} ${ref} ` };
      }

      if (push) {
        const body = command.slice(push[0].length);
        if (body.startsWith('-')) return { message: '用法：push [-f | --force] tk://… /远端路径', input: raw };
        const matched = this.matchPush(body);
        if (!matched) return { message: INVALID_SOURCE };
        const destMatch = /^\s+([\s\S]*)$/.exec(matched.tail);
        const dest = destMatch ? destMatch[1] : undefined;
        if (!dest || !validPath(dest)) {
          return { message: '请追加远端绝对路径，目录以 / 结尾。', input: `${prefix} ${matched.ref} ` };
        }
        return await this.transfer(matched.source,
          dest.endsWith('/') ? dest + matched.source.name : dest, reporter, raw, !!push[1]);
      }

      const pull = /^pull\s+(.+)$/.exec(command);
      if (!pull || !validPath(pull[1]) || pull[1].endsWith('/')) {
        return { message: '用法：pull /远端文件路径', input: 'pull ' };
      }
      const path = pull[1];
      const options = new picker.DocumentSaveOptions();
      options.newFileNames = [path.slice(path.lastIndexOf('/') + 1)];
      const targets = await view.save(options);
      this.checkSession();
      if (!targets.length) return { message: '已取消保存。' };
      return await this.transfer(targets[0], path, reporter);
    } catch (error) {
      if (error instanceof FileError) return { message: failure(error.code) };
      return { message: '无法选择或打开文件，请检查文件名和本地访问权限。' };
    }
  }

  private matchPush(body: string): PushReference | null {
    const token = /^(tk:\/\/[^/\s]+)\//.exec(body);
    if (!token) return null;
    const source = this.sources.get(token[1]);
    if (!source) return null;
    const rest = body.slice(token[0].length);
    if (!rest.startsWith(source.name)) return null;
    const tail = rest.slice(source.name.length);
    if (tail !== '' && !/^\s/.test(tail)) return null;
    return { source: source, ref: `${token[1]}/${source.name}`, tail: tail };
  }

  async complete(raw: string, current: () => boolean): Promise<LocalCommandResult> {
    const command = raw.trimStart();
    const push = PUSH_PREFIX.exec(command);
    const pull = /^\s*pull\s+(.*)$/.exec(raw);
    if (!push && !pull) return { message: '请先输入 push 并回车选择文件。' };
    let path: string;
    if (push) {
      const body = command.slice(push[0].length);
      const matched = this.matchPush(body);
      if (!matched) {
        if (body.startsWith('tk://') || /\s/.test(body)) return { message: INVALID_SOURCE };
        return { message: '请先输入 push 并回车选择文件。' };
      }
      const destMatch = /^\s+([\s\S]*)$/.exec(matched.tail);
      if (!destMatch) return { message: '请先输入 push 并回车选择文件。' };
      path = destMatch[1];
    } else {
      path = pull![1];
    }
    const split = path.lastIndexOf('/') + 1;
    const directory = path === '' ? '/' : path.slice(0, split);
    if (!validPath(directory)) return { message: failure('INVALID_PATH') };
    try {
      this.checkSession();
      const entries = await this.list(directory);
      this.checkSession();
      if (!current()) return { message: '' };
      return completePath(path === '' ? raw + '/' : raw, path.slice(split), entries);
    } catch (error) {
      if ((error as FileError).code === 'CANCELLED') return { message: '' };
      return { message: failure((error as FileError).code) };
    }
  }

  private async list(directory: string): Promise<FileEntry[]> {
    const now = systemDateTime.getUptime(systemDateTime.TimeType.STARTUP, false);
    this.directories = this.directories.filter((d: DirectorySnapshot) => d.expires > now);
    const cached = this.directories.find((d: DirectorySnapshot) => d.directory === directory);
    if (cached) return cached.entries;

    const result = await this.session.files.list(directory, { mode: 'allowExec' }).result;
    this.checkSession();
    const expires = systemDateTime.getUptime(systemDateTime.TimeType.STARTUP, false) + 5000;
    if (this.directories.length >= 4) this.directories.shift();
    this.directories.push({ directory: directory, expires: expires, entries: result.entries });
    return result.entries;
  }

  private confirmOverwrite(path: string): Promise<boolean> {
    return new Promise<boolean>((resolve) => {
      this.ui.showAlertDialog({
        title: '目标文件已存在',
        message: `是否覆盖以下远端文件？\n${path}`,
        primaryButton: { value: '取消', defaultFocus: true, action: () => resolve(false) },
        secondaryButton: { value: '覆盖', action: () => resolve(true) },
        cancel: () => resolve(false)
      });
    });
  }

  private async transfer(local: UploadSource | string, path: string,
    reporter: TransferReporter, raw: string = '', force: boolean = false): Promise<LocalCommandResult> {
    const upload = typeof local !== 'string';
    let file: fs.File;
    try {
      file = typeof local === 'string' ? await fs.open(local, fs.OpenMode.WRITE_ONLY) :
        await fs.open(local.uri, fs.OpenMode.READ_ONLY);
    } catch (error) {
      if (typeof local !== 'string') return this.sourceFailure(local, (error as BusinessError).code);
      return { message: failure('LOCAL_IO') };
    }
    let staged: fs.File | undefined;
    let writingBack = false;
    try {
      let stat: fs.Stat;
      try {
        stat = await fs.stat(file.fd);
      } catch (error) {
        if (typeof local !== 'string') return this.sourceFailure(local, (error as BusinessError).code);
        return { message: failure('LOCAL_IO') };
      }
      this.checkSession();
      if (typeof local !== 'string') {
        if (!stat.isFile() || stat.ino !== local.ino) {
          this.sources.delete(local.token);
          return { message: '原文件已被替换，请输入 push 重新选择文件。' };
        }
        this.remember(local);
      } else {
        if (!stat.isFile()) return { message: '请选择普通文件作为保存位置。' };
        if (stat.size > 0) {
          const context = this.ui.getHostContext() as common.UIAbilityContext;
          const temp = `${context.cacheDir}/pull-${util.generateRandomUUID()}`;
          staged = await fs.open(temp, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE);
          // Only the descriptors own this private file, even if the process exits mid-transfer.
          await fs.unlink(temp);
        }
      }
      const fd = staged ? staged.fd : file.fd;
      const run = (overwrite: boolean): Promise<FileResult> => {
        this.checkSession();
        const files = this.session.files;
        const onProgress = (p: FileProgress): void => reporter.progress(p.done, p.total);
        const task = upload ? files.upload(path, file.fd, { mode: 'allowExec', onProgress, overwrite }) :
          files.download(path, fd, { mode: 'allowExec', onProgress });
        reporter.start(upload, path.slice(path.lastIndexOf('/') + 1), () => task.cancel());
        return task.result;
      };
      let result: FileResult;
      try {
        result = await run(force);
      } catch (error) {
        if (!upload || force || (error as FileError).code !== 'EXISTS') throw error as Error;
        this.checkSession();
        if (!this.selected()) return { message: '目标文件已存在，重新提交命令可确认覆盖。', input: raw };
        const confirmed = await this.confirmOverwrite(path);
        this.checkSession();
        if (!confirmed) return { message: '已取消覆盖。', input: raw };
        result = await run(true);
      }
      if (upload) {
        const parent = path.slice(0, path.lastIndexOf('/') + 1);
        this.directories = this.directories.filter((d: DirectorySnapshot) => d.directory !== parent);
      } else if (staged) {
        if ((await fs.stat(staged.fd)).size !== result.done) throw new FileError('LOCAL_IO');
        this.checkSession();
        reporter.progress(result.done, result.done);
        writingBack = true;
        // The picker authorized this descriptor, not a path to delete or rename.
        if (result.done === 0) await fs.truncate(file.fd, 0);
        else await fs.copyFile(staged.fd, file.fd);
        if ((await fs.stat(file.fd)).size !== result.done) throw new FileError('LOCAL_IO');
      }
      return { message: `${upload ? '上传' : '下载'}完成：${result.done} 字节（${result.backend}）。` };
    } catch (error) {
      if (writingBack) return { message: '保存失败，请检查可用空间和目标文件，原文件可能未完整写入。' };
      const code = error instanceof FileError ? error.code : 'LOCAL_IO';
      const note = upload || code === 'EXISTS' ? '' : staged ? '未覆盖原文件。' :
        '请检查保存位置，可能留有空文件或未完成的文件。';
      return { message: failure(code) + note };
    } finally {
      try {
        try {
          if (staged) await fs.close(staged);
        } finally {
          await fs.close(file);
        }
      } catch {
        throw new FileError('LOCAL_IO');
      }
    }
  }
}
