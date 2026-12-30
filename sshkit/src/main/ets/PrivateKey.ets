import { fileIo as fs } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';

const LIMIT = 8192;

export function validPrivateKey(key: string): boolean {
  return typeof key === 'string' && key.length <= LIMIT && !/[^\x20-\x7e\n\r]/.test(key) &&
    /^-----BEGIN ((?:OPENSSH |RSA |EC |ENCRYPTED )?PRIVATE KEY)-----\r?\n[\s\S]+\n-----END \1-----\r?\n?$/.test(key);
}

// Never retain the picker URI or copy an imported key into the app's files.
export async function readPrivateKey(uri: string): Promise<string> {
  const file = await fs.open(uri, fs.OpenMode.READ_ONLY);
  const buffer = new ArrayBuffer(LIMIT + 1);
  const bytes = new Uint8Array(buffer);
  try {
    let length = 0;
    while (length <= LIMIT) {
      const part = new ArrayBuffer(buffer.byteLength - length);
      const count = await fs.read(file.fd, part);
      if (count === 0) break;
      const chunk = new Uint8Array(part);
      bytes.set(chunk.subarray(0, count), length);
      chunk.fill(0);
      length += count;
    }
    if (length > LIMIT) throw new Error('私钥过大');
    const key = util.TextDecoder.create('utf-8', { fatal: true }).decodeToString(bytes.subarray(0, length));
    if (!validPrivateKey(key)) throw new Error('私钥格式错误');
    return key;
  } finally {
    bytes.fill(0);
    await fs.close(file);
  }
}
