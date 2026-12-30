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
async function readRoot(): Promise<SavedLogin | KeyIndex | undefined> {
  const bytes = await readAsset(ROOT);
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

async function clearBank(bank: number): Promise<void> {
  for (let i = 0; i < MAX_PARTS; i++) await removeAsset(`${ROOT}.${bank}.${i}`);
}

export async function loadLogin(): Promise<SavedLogin | undefined> {
  const root = await readRoot();
  if (!root) return undefined;
  const index = root as KeyIndex;
  if (index.bank === undefined) return root as SavedLogin;
  const bytes = new Uint8Array(index.parts * PART_SIZE);
  let length = 0;
  try {
    for (let i = 0; i < index.parts; i++) {
      const part = await readAsset(`${ROOT}.${index.bank}.${i}`);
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

export async function rejectSavedKey(): Promise<void> {
  const index = await readRoot() as KeyIndex;
  if (!index || index.bank === undefined) throw new Error('缺少私钥索引');
  index.rejected = true;
  await writeAsset(ROOT, util.TextEncoder.create().encodeInto(JSON.stringify(index)));
}

export async function saveLogin(login: SavedLogin): Promise<void> {
  validate(login);
  const previous = await readRoot() as KeyIndex | undefined;
  const bytes = util.TextEncoder.create().encodeInto(JSON.stringify(login));
  if (login.privateKey === undefined) {
    await writeAsset(ROOT, bytes);
  } else {
    const bank = previous?.bank === 0 ? 1 : 0;
    const parts = Math.ceil(bytes.length / PART_SIZE);
    try {
      if (parts > MAX_PARTS) throw new Error('登录记录过大');
      await clearBank(bank);
      for (let i = 0; i < parts; i++) {
        await writeAsset(`${ROOT}.${bank}.${i}`, bytes.slice(i * PART_SIZE, (i + 1) * PART_SIZE));
      }
      const index: KeyIndex = { bank, parts, rejected: false };
      await writeAsset(ROOT, util.TextEncoder.create().encodeInto(JSON.stringify(index)));
    } catch {
      await clearBank(bank);
      throw new Error('未能保存私钥记录');
    } finally {
      bytes.fill(0);
    }
  }
  if (previous && previous.bank !== undefined) await clearBank(previous.bank);
}

export async function forgetLogin(): Promise<void> {
  await removeAsset(ROOT);
  await clearBank(0);
  await clearBank(1);
}
