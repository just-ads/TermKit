export function createClient(): SshClient;

export interface SshClient {
  /** Omit privateKey for password auth. With a key, secret is its passphrase ('' if none); keyRejected is terminal. */
  connect(host: string, port: number, user: string, secret: string,
    knownFingerprint: string, notify: (state: string, detail: string) => void, privateKey?: string): void;
  confirm(): void;
  disconnect(): void;
  probe(): void;
  write(data: string): boolean;
  port(): Object;
  startFile(op: string, path: string, fd: number, mode: string, overwrite: boolean,
    notify: (event: FileEvent) => void): number;
  cancelFile(id: number): boolean;
  /** Permanently release the native client. */
  dispose(): void;
}

export interface FileEntry {
  name: string;
  type: string;
  size: number;
}
export interface FileProgress {
  backend: string;
  done: number;
  total: number;
}
export interface FileResult extends FileProgress {
  entries: FileEntry[];
}
export interface FileEvent extends FileResult {
  kind: string;
  code: string;
}
