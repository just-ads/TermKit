/** Omit privateKey for password auth. With a key, secret is its passphrase ('' if none); keyRejected is terminal. */
export function connect(host: string, port: number, user: string, secret: string,
  knownFingerprint: string, notify: (state: string, detail: string) => void, privateKey?: string): void;
export function confirm(): void;
export function disconnect(): void;
export function probe(): void;
export function write(data: string): boolean;
export function port(): Object;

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
export function startFile(op: string, path: string, fd: number, mode: string, overwrite: boolean,
  notify: (event: FileEvent) => void): number;
export function cancelFile(id: number): boolean;
