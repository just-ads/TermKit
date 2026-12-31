#!/usr/bin/env python3
"""Build libghostty-vt for OHOS arm64. Run: python3 scripts/build-vt.py."""

import hashlib
import json
import os
import platform
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / '.cache'
OUTPUT = ROOT / 'third_party/vt'
REV = '3aec13b768d95ee3c3079915834fcde5d5fc0d21'
ZIG_VERSION = '0.17.1'
SDK = Path(os.environ.get('OHOS_NDK_HOME',
    '/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony/native'))
SHA256 = {
    'ghostty': '55c8f489738f78a72c0cc6e7c206a87dce7f9b4196194ad4a43b7c69155d220d',
    'zig': '75f1bc7a1e9852f17ec9a0c1895f767c4ec56d46bc8a834920eece1d0359dd8d',
    'aro': 'cbe70387fdec7ba9bdaea4c28f1ea4a09a771eec03fd8165bff1f9ae9f604daa',
    'highway': '87d4f8893ef4e08f224973608ffebf94268a81380ba79c12e8841968c80aa212',
    'translate_c': 'e344433bcce14759529e58ea600e67d7c39846b1775b122f88db7cb4dad58591',
    'uucode': '9e574f5b72c07f426eb31e2604860f22ba0fc5f9ccb44ef44e3212a5e9001828',
    'wuffs': '17877d346f7988651d6c62e45b2e3b05c86809a6442c5e34612374b2a9719a1c',
}


def unpack(name, url, archive, dest):
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        partial = archive.with_suffix('.part')
        subprocess.run(['curl', '-fsSL', '--retry', '2', url, '-o', partial], check=True)
        partial.replace(archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256[name]:
        raise SystemExit(f'Invalid SHA256: {archive}; remove and retry')
    dest.mkdir(parents=True, exist_ok=True)
    subprocess.run(['tar', 'xf', archive, '-C', dest, '--strip-components=1'], check=True)


def zig_binary():
    zig = os.environ.get('ZIG') or shutil.which('zig')
    if zig and subprocess.check_output([zig, 'version'], text=True).strip() == ZIG_VERSION:
        return Path(zig).resolve()
    if (platform.system(), platform.machine()) != ('Darwin', 'arm64'):
        raise SystemExit(f'Set ZIG to a Zig {ZIG_VERSION} executable')
    dest = CACHE / f'zig-aarch64-macos-{ZIG_VERSION}'
    unpack('zig', f'https://ziglang.org/download/{ZIG_VERSION}/{dest.name}.tar.xz',
           CACHE / 'zig.tar.xz', dest)
    return dest / 'zig'


def main():
    zig = zig_binary()
    src = CACHE / f'ghostty-{REV}'
    unpack('ghostty', f'https://codeload.github.com/ghostty-org/ghostty/tar.gz/{REV}',
           CACHE / 'ghostty.tar.gz', src)
    packages = CACHE / 'packages'
    manifest = src / 'deps/libghostty-vt-third-party.json'
    dependencies = json.loads(manifest.read_text())['third_party']
    for dep in dependencies:
        if dep['kind'] == 'zig-package':
            unpack(dep['name'], dep['url'], CACHE / 'dist' / Path(dep['url']).name,
                   packages / dep['hash'])

    stage = CACHE / 'vt-stage'
    env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(CACHE / 'zig-global'))
    subprocess.run([zig, 'build', '-Dtarget=aarch64-linux-ohos', '-Doptimize=ReleaseSmall',
                    '-Demit-lib-vt', '-Dsimd=false', '-Dversion-string=1.4.1-dev',
                    '-Dlib-version-string=1.1.1-dev', '--system', packages, '--prefix', stage],
                   cwd=src, env=env, check=True)
    archive = stage / 'lib/libghostty-vt.a'
    # Link every member into an OHOS shared object; do not mistake a host archive for a valid build.
    subprocess.run([SDK / 'llvm/bin/clang', '--target=aarch64-linux-ohos',
                    f'--sysroot={SDK / "sysroot"}', '-shared', '-Wl,--no-undefined',
                    '-Wl,--whole-archive', archive, '-Wl,--no-whole-archive',
                    '-o', stage / 'vt-check.so'], check=True)
    (OUTPUT / 'lib').mkdir(parents=True, exist_ok=True)
    shutil.copy2(archive, OUTPUT / 'lib')
    shutil.copytree(stage / 'include/ghostty', OUTPUT / 'include/ghostty', dirs_exist_ok=True)
    shutil.copy2(src / 'LICENSE', OUTPUT)
    shutil.copy2(manifest, OUTPUT)
    for dep in dependencies:
        source = packages / dep['hash'] if dep['kind'] == 'zig-package' else src / dep['path']
        dest = OUTPUT / 'licenses' / dep['name']
        dest.mkdir(parents=True, exist_ok=True)
        for license_file in source.glob('LICENSE*'):
            if license_file.is_file():
                shutil.copy2(license_file, dest)
        if (source / 'licenses').is_dir():
            shutil.copytree(source / 'licenses', dest, dirs_exist_ok=True)
    notices = ROOT / 'termkit/src/main/resources/rawfile/licenses/termkit'
    shutil.copytree(OUTPUT / 'licenses', notices, dirs_exist_ok=True)
    shutil.copy2(OUTPUT / 'LICENSE', notices / 'libghostty-vt-LICENSE.txt')
    print(f'libghostty-vt {REV} => {OUTPUT}')


if __name__ == '__main__':
    main()
