import { startFile, cancelFile, FileEvent, FileProgress, FileResult } from 'libsshkit.so';
export { FileEntry, FileProgress, FileResult } from 'libsshkit.so';

export type FileMode = 'sftp' | 'allowExec' | 'exec';

export interface FileOptions {
  /** Defaults to sftp. allowExec permits fallback only when SFTP is unavailable. */
  mode?: FileMode;
  onProgress?: (progress: FileProgress) => void;
}

export interface UploadOptions extends FileOptions {
  /** Only replace a regular file after staging and verifying the upload. Defaults to false. */
  overwrite?: boolean;
}

export class FileError extends Error {
  readonly code: string;

  constructor(code: string) {
    super(code);
    this.code = code;
  }
}

export interface FileTask {
  /** Rejects with a coded error on startup failure, transfer failure or cancellation. */
  result: Promise<FileResult>;
  cancel: () => boolean;
}

/** One operation per session. The caller owns the local fd and must grant the required access. */
export class SshFiles {
  private readonly isReady: () => boolean;

  constructor(isReady: () => boolean) {
    this.isReady = isReady;
  }

  list(path: string, options?: FileOptions): FileTask {
    return this.start('list', path, -1, options);
  }

  upload(path: string, fd: number, options?: UploadOptions): FileTask {
    return this.start('upload', path, fd, options, options?.overwrite ?? false);
  }

  /** Supply a writable fd for a new local destination. */
  download(path: string, fd: number, options?: FileOptions): FileTask {
    return this.start('download', path, fd, options);
  }

  private start(op: string, path: string, fd: number, options?: FileOptions, overwrite: boolean = false): FileTask {
    let id: number = -1;
    let finished: boolean = false;
    const onProgress = options?.onProgress;
    const result = new Promise<FileResult>((resolve, reject) => {
      if (!this.isReady()) {
        reject(new FileError('NOT_READY'));
        return;
      }
      id = startFile(op, path, fd, options?.mode ?? 'sftp', overwrite, (event: FileEvent) => {
        if (finished) {
          return;
        }
        if (event.kind === 'progress') {
          onProgress?.(event);
          return;
        }
        finished = true;
        if (event.code !== '') {
          reject(new FileError(event.code));
        } else {
          resolve(event);
        }
      });
    });
    return { result: result, cancel: (): boolean => !finished && id >= 0 && cancelFile(id) };
  }
}
