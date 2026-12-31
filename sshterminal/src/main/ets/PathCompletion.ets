import { FileEntry } from '@just-ads/sshkit';
import { LocalCommandResult } from '@just-ads/termkit';

const MAX_COMMAND = 4096;
const MAX_SHOWN = 20;
const MAX_SHOWN_CHARS = 240;
const INVALID_NAME = /[\x00-\x1f\x7f-\x9f\u061c\u200e\u200f\u202a-\u202e\u2066-\u2069\u2028\u2029]/;

function validName(name: string): boolean {
  return name.length > 0 && name !== '.' && name !== '..' && name.indexOf('/') < 0 && !INVALID_NAME.test(name);
}

function visible(name: string, prefix: string): boolean {
  return prefix.startsWith('.') || !name.startsWith('.');
}

function commonPrefix(a: string, b: string): string {
  const limit = Math.min(a.length, b.length);
  let i = 0;
  while (i < limit && a.charCodeAt(i) === b.charCodeAt(i)) {
    i++;
  }
  if (i > 0) {
    const last = a.charCodeAt(i - 1);
    if (last >= 0xd800 && last <= 0xdbff) {
      i--;
    }
  }
  return a.slice(0, i);
}

function label(entry: FileEntry): string {
  return entry.type === 'directory' ? entry.name + '/' : entry.name;
}

export function completePath(raw: string, prefix: string, entries: FileEntry[]): LocalCommandResult {
  if (raw.length > MAX_COMMAND) {
    return { message: `命令超过 ${MAX_COMMAND} 字符上限，无法补全` };
  }
  if (!raw.endsWith(prefix)) {
    return { message: '补全上下文与输入不一致，未修改输入' };
  }
  const matches: FileEntry[] = entries.filter((e: FileEntry) =>
    validName(e.name) && visible(e.name, prefix) && e.name.startsWith(prefix));
  if (matches.length === 0) {
    return { message: '' };
  }
  matches.sort((a: FileEntry, b: FileEntry) => a.name < b.name ? -1 : (a.name > b.name ? 1 : 0));

  if (matches.length === 1) {
    const only = matches[0];
    const suffix = only.type === 'directory' ? '/' : '';
    const input = raw + only.name.slice(prefix.length) + suffix;
    if (input.length > MAX_COMMAND) {
      return { message: `补全后超过 ${MAX_COMMAND} 字符上限` };
    }
    return { message: '', input };
  }

  let common = matches[0].name;
  for (let i = 1; i < matches.length; i++) {
    common = commonPrefix(common, matches[i].name);
  }
  let message = '';
  let shown = 0;
  for (const m of matches) {
    const text = label(m);
    const sep = shown === 0 ? '' : '  ';
    if (shown >= MAX_SHOWN || message.length + sep.length + text.length > MAX_SHOWN_CHARS) {
      break;
    }
    message += sep + text;
    shown++;
  }
  const omitted = matches.length - shown;
  if (omitted > 0) {
    message += ` … 另有 ${omitted} 项`;
  }
  const input = raw + common.slice(prefix.length);
  if (input.length > MAX_COMMAND) {
    return { message: `${message}（补全后超过 ${MAX_COMMAND} 字符上限）` };
  }
  return { message, input };
}
