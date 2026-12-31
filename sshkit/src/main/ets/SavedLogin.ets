import { util } from '@kit.ArkTS';
import { asset } from '@kit.AssetStoreKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { validPrivateKey } from './PrivateKey';

export interface SavedLogin {
  host: string;
  port: number;
  user: string;
  // Preserve the original password format. With a privateKey this field is
  // solely its local unlock phrase and can be empty.
  password: string;
  privateKey?: string;
  rejected?: boolean;
  fingerprint: string;
}

const ROOT = 'termkit.saved-login';
const PART_SIZE = 1024;
const MAX_PARTS = 12;

// A live owner prevents a second connection from replacing a key during auth.
// On handoff, drain any outstanding AssetStore operation before reusing its banks.
const owners = new Set<string>();
const pending = new Map<string, Promise<void>>();

export class LoginProfile {
  private readonly alias: string;
  private released: boolean = false;

  constructor(id: string) {
    if (typeof id !== 'string' || !/^[A-Za-z0-9_-]{1,32}$/.test(id)) {
      throw new RangeError('登录标识须为 1 至 32 位字母、数字、下划线或连字符');
    }
    this.alias = id === 'default' ? ROOT : `${ROOT}.profile.${id}`;
    if (owners.has(this.alias)) throw new Error('登录标识已被其他 SSH 连接占用');
    owners.add(this.alias);
  }

  dispose(): void {
    if (this.released) return;
    this.released = true;
    owners.delete(this.alias);
  }

  async run<T>(operation: (alias: string) => Promise<T>): Promise<T> {
    const alias = this.alias;
    const previous = pending.get(alias) ?? Promise.resolve<void>(undefined);
    const task = previous.then((): Promise<T> => {
      if (this.released) throw new Error('登录标识已释放');
      return operation(alias);
    });
    // Only the ordering barrier ignores failure; the caller gets the actual error.
    const barrier = task.then((): void => {}, (): void => {});
    pending.set(alias, barrier);
    try {
      return await task;
    } finally {
      if (pending.get(alias) === barrier) pending.delete(alias);
    }
  }
}

interface KeyIndex {
  bank: number;
  parts: number;
  rejected: boolean;
}

function loginQuery(alias: string): asset.AssetMap {
  const query: asset.AssetMap = new Map<asset.Tag, asset.Value>();
  query.set(asset.Tag.ALIAS, util.TextEncoder.create().encodeInto(alias));
  return query;
}

function validate(login: SavedLogin): void {
  if (!login || typeof login.host !== 'string' || !login.host || /[\s\x00/@?#\[\]]/.test(login.host) ||
    !Number.isInteger(login.port) || login.port < 1 || login.port > 65535 ||
    typeof login.user !== 'string' || !login.user.trim() || login.user.includes('\x00') ||
    typeof login.password !== 'string' || login.password.includes('\x00') ||
    (login.privateKey === undefined ? !login.password : !validPrivateKey(login.privateKey)) ||
    typeof login.fingerprint !== 'string' || !/^SHA256:[A-Za-z0-9+/]{43}$/.test(login.fingerprint)) {
    throw new Error('登录记录格式无效');
  }
}

async function readAsset(alias: string): Promise<Uint8Array | undefined> {
  const query = loginQuery(alias);
  query.set(asset.Tag.RETURN_TYPE, asset.ReturnType.ALL);
  let rows: asset.AssetMap[];
  try {
    rows = await asset.query(query);
  } catch (error) {
    if ((error as BusinessError).code === asset.ErrorCode.NOT_FOUND) {
      return undefined;
    }
    throw new Error(`读取登录记录失败：${(error as BusinessError).code}`);
  }
  if (rows.length === 0) {
    return undefined;
  }
  const bytes = rows[0].get(asset.Tag.SECRET);
  if (!(bytes instanceof Uint8Array)) {
    throw new Error('登录记录内容无效');
  }
  return bytes;
}

function decode(bytes: Uint8Array): string {
  try {
    return util.TextDecoder.create('utf-8', { fatal: true }).decodeToString(bytes);
  } finally {
    bytes.fill(0);
  }
}

async function writeAsset(alias: string, bytes: Uint8Array): Promise<void> {
  const attributes = loginQuery(alias);
  attributes.set(asset.Tag.SECRET, bytes);
  attributes.set(asset.Tag.ACCESSIBILITY, asset.Accessibility.DEVICE_UNLOCKED);
  attributes.set(asset.Tag.SYNC_TYPE, asset.SyncType.NEVER);
  attributes.set(asset.Tag.CONFLICT_RESOLUTION, asset.ConflictResolution.OVERWRITE);
  try {
    await asset.add(attributes);
  } finally {
    bytes.fill(0);
  }
}

async function removeAsset(alias: string): Promise<void> {
  try {
    await asset.remove(loginQuery(alias));
  } catch (error) {
    if ((error as BusinessError).code !== asset.ErrorCode.NOT_FOUND) {
      throw new Error(`删除登录记录失败：${(error as BusinessError).code}`);
    }
  }
}

// The original password record is inline. Key records use a small root pointing
// to a complete bank of 1 KiB assets, so replacement never mixes two logins.
async function readRoot(alias: string): Promise<SavedLogin | KeyIndex | undefined> {
  const bytes = await readAsset(alias);
  if (!bytes) return undefined;
  const root = JSON.parse(decode(bytes)) as SavedLogin | KeyIndex;
  const value = root as KeyIndex;
  if (value.bank === undefined) {
    const login = root as SavedLogin;
    if (login.privateKey !== undefined || login.rejected !== undefined) throw new Error('登录记录无效');
    validate(login);
    return login;
  }
  if ((value.bank !== 0 && value.bank !== 1) || !Number.isInteger(value.parts) ||
    value.parts < 1 || value.parts > MAX_PARTS || typeof value.rejected !== 'boolean') {
    throw new Error('私钥索引无效');
  }
  return value;
}

async function clearBank(alias: string, bank: number): Promise<void> {
  for (let i = 0; i < MAX_PARTS; i++) await removeAsset(`${alias}.${bank}.${i}`);
}

export async function loadLogin(alias: string): Promise<SavedLogin | undefined> {
  const root = await readRoot(alias);
  if (!root) return undefined;
  const index = root as KeyIndex;
  if (index.bank === undefined) return root as SavedLogin;
  const bytes = new Uint8Array(index.parts * PART_SIZE);
  let length = 0;
  try {
    for (let i = 0; i < index.parts; i++) {
      const part = await readAsset(`${alias}.${index.bank}.${i}`);
      if (!part || (i + 1 < index.parts && part.length !== PART_SIZE)) throw new Error('私钥记录不完整');
      bytes.set(part, length);
      length += part.length;
      part.fill(0);
    }
    const login = JSON.parse(decode(bytes.subarray(0, length))) as SavedLogin;
    validate(login);
    if (!login.privateKey) throw new Error('缺少私钥');
    login.rejected = index.rejected;
    return login;
  } finally {
    bytes.fill(0);
  }
}

export async function rejectSavedKey(alias: string): Promise<void> {
  const index = await readRoot(alias) as KeyIndex;
  if (!index || index.bank === undefined) throw new Error('缺少私钥索引');
  index.rejected = true;
  await writeAsset(alias, util.TextEncoder.create().encodeInto(JSON.stringify(index)));
}

export async function saveLogin(alias: string, login: SavedLogin): Promise<void> {
  validate(login);
  const previous = await readRoot(alias) as KeyIndex | undefined;
  const bytes = util.TextEncoder.create().encodeInto(JSON.stringify(login));
  if (login.privateKey === undefined) {
    await writeAsset(alias, bytes);
  } else {
    const bank = previous?.bank === 0 ? 1 : 0;
    const parts = Math.ceil(bytes.length / PART_SIZE);
    try {
      if (parts > MAX_PARTS) throw new Error('登录记录过大');
      await clearBank(alias, bank);
      for (let i = 0; i < parts; i++) {
        await writeAsset(`${alias}.${bank}.${i}`, bytes.slice(i * PART_SIZE, (i + 1) * PART_SIZE));
      }
      const index: KeyIndex = { bank, parts, rejected: false };
      await writeAsset(alias, util.TextEncoder.create().encodeInto(JSON.stringify(index)));
    } catch {
      await clearBank(alias, bank);
      throw new Error('未能保存私钥记录');
    } finally {
      bytes.fill(0);
    }
  }
  if (previous && previous.bank !== undefined) await clearBank(alias, previous.bank);
}

export async function forgetLogin(alias: string): Promise<void> {
  await removeAsset(alias);
  await clearBank(alias, 0);
  await clearBank(alias, 1);
}
