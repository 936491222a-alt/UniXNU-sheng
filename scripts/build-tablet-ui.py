#!/usr/bin/env python3
"""Build the Route A pure-userspace ShengTabletUI app + probes bundle; never deploy.

Produces a self-contained directory suitable for copying to a running sheng macOS
system and installing with `sudo ./install.sh`. Never touches kernel, boot, or UniXNU
sources.
"""
import hashlib
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
if len(sys.argv) != 2:
    raise SystemExit('usage: build-tablet-ui.py OUTPUT')

raw_out = Path(sys.argv[1])
if raw_out.is_symlink():
    raise SystemExit(f'Refusing symlink output path: {raw_out}')
out = raw_out.resolve()
home = Path.home().resolve()
unsafe_paths = {Path(out.anchor).resolve(), root.resolve(), home, *root.resolve().parents, *home.parents}
if out in unsafe_paths:
    raise SystemExit(f'Refusing unsafe output path: {out}')
src = root / 'tools/tablet-ui'
work = root / 'build/tablet-ui-work'

MARKER = '.sheng-tablet-ui-artifact'
MARKER_TEXT = 'sheng-tablet-ui-bundle\n'
expected_outputs = {
    MARKER,
    'ShengTabletUI.app',
    'bin',
    'install.sh',
    'uninstall.sh',
    'org.unixnu.sheng-tablet-ui.plist',
    'README.md',
    'SHA256SUMS',
}
if out.exists():
    if not out.is_dir():
        raise SystemExit(f'Output path exists and is not a directory: {out}')
    entries = list(out.iterdir())
    if entries:
        marker_file = out / MARKER
        if not marker_file.is_file() or marker_file.read_text(encoding='utf-8') != MARKER_TEXT:
            raise SystemExit(f'Refusing to overwrite non-empty directory missing valid {MARKER} marker: {out}')
        unexpected = sorted(p.name for p in entries if p.name not in expected_outputs)
        if unexpected:
            raise SystemExit(f'Refusing to overwrite non-empty directory with unexpected entries {unexpected}: {out}')
        for item in entries:
            if item.is_dir() and not item.is_symlink():
                shutil.rmtree(item)
            else:
                item.unlink()
else:
    out.mkdir(parents=True)

(out / MARKER).write_text(MARKER_TEXT, encoding='utf-8')

if work.exists():
    shutil.rmtree(work)
work.mkdir(parents=True)


def run(*args, env=None):
    subprocess.run(list(map(str, args)), check=True, env=env)


env = dict(os.environ)
env.pop('SDKROOT', None)
dev_dir = env.get('DEVELOPER_DIR') or '/Applications/Xcode.app/Contents/Developer'
if Path(dev_dir).is_dir():
    env['DEVELOPER_DIR'] = dev_dir
sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True, env=env).strip()
toolchain = Path(dev_dir) / 'Toolchains/XcodeDefault.xctoolchain'
plugin_dir = Path(sdk).parent.parent / 'usr/lib/swift/host/plugins'
plugin_args = []
plugin_server = toolchain / 'usr/bin/swift-plugin-server'
if plugin_dir.is_dir() and plugin_server.is_file():
    plugin_args = ['-external-plugin-path', f'{plugin_dir}#{plugin_server}']

# 1. Objective-C++ bridge.
bridge_o = work / 'OPDTouchBridge.o'
run('xcrun', 'clang++', '-arch', 'arm64', '-mmacosx-version-min=26.0', '-isysroot', sdk,
    '-std=c++17', '-fobjc-arc', '-O2', '-Wall', '-Wextra',
    '-c', src / 'App/OPDTouchBridge.mm', '-o', bridge_o, env=env)

# 2. Swift sources: OPPO Keyboard/ 8 files (in fixed order) + sheng shims/host.
kbd_order = [
    'OPDInputSourceManager.swift',
    'OPDKeyboardEngine.swift',
    'OPDKeyboardLayout.swift',
    'OPDKeyboardIPC.swift',
    'OPDQuickTypeEngine.swift',
    'OPDMultiTouchKeyView.swift',
    'OPDTopBarView.swift',
    'OPDKeyboardPanel.swift',
]
app = out / 'ShengTabletUI.app'
mac_dir = app / 'Contents/MacOS'
mac_dir.mkdir(parents=True)
resources_dir = app / 'Contents/Resources'
resources_dir.mkdir(parents=True)

swift_files = [src / 'Keyboard' / name for name in kbd_order]
for p in swift_files:
    if not p.is_file():
        raise SystemExit(f'missing keyboard source: {p}')
swift_files += [
    src / 'App/ShengShim.swift',
    src / 'App/main.swift',
]

swift_args = [
    'xcrun', 'swiftc', '-target', 'arm64-apple-macos26.0', '-sdk', sdk, '-O',
    *plugin_args,
    '-import-objc-header', src / 'App/OPDHidBridge.h',
    *swift_files, bridge_o,
    '-Xlinker', '-lc++',
]
for fw in ['AppKit', 'SwiftUI', 'Combine', 'QuartzCore', 'IOKit', 'CoreFoundation',
           'Carbon', 'ApplicationServices', 'AVFoundation', 'CryptoKit',
           'UniformTypeIdentifiers']:
    swift_args += ['-framework', fw]
swift_args += ['-o', mac_dir / 'ShengTabletUI']
run(*swift_args, env=env)

(app / 'Contents/Info.plist').write_bytes(plistlib.dumps({
    'CFBundleIdentifier': 'org.unixnu.sheng-tablet-ui',
    'CFBundleName': 'ShengTabletUI',
    'CFBundleDisplayName': 'Sheng Tablet UI',
    'CFBundleExecutable': 'ShengTabletUI',
    'CFBundlePackageType': 'APPL',
    'CFBundleVersion': '1',
    'CFBundleShortVersionString': '0.1',
    'LSMinimumSystemVersion': '26.0',
    'LSUIElement': True,
    'NSHighResolutionCapable': True,
    'NSPrincipalClass': 'NSApplication',
}))

# 3. Probe CLI tools (bin/).
bin_dir = out / 'bin'
bin_dir.mkdir()
common_cflags = ['-arch', 'arm64', '-mmacosx-version-min=26.0', '-isysroot', sdk,
                 '-O2', '-fobjc-arc', '-Wall', '-Wextra']
run('xcrun', 'clang', *common_cflags, src / 'Probes/sheng-hid-probe.m',
    '-framework', 'Foundation', '-framework', 'IOKit', '-framework', 'CoreFoundation',
    '-o', bin_dir / 'sheng-hid-probe', env=env)

# 4. Packaging scripts, LaunchAgent plist, README.
pkg = src / 'packaging'
for name in ['install.sh', 'uninstall.sh']:
    shutil.copy2(pkg / name, out / name)
    (out / name).chmod(0o755)
shutil.copy2(pkg / 'org.unixnu.sheng-tablet-ui.plist', out / 'org.unixnu.sheng-tablet-ui.plist')
readme_src = src / 'README.md'
if readme_src.is_file():
    shutil.copy2(readme_src, out / 'README.md')

# 5. Ad-hoc codesign with UniXNU page size convention.
pagesize = os.environ.get('UNIXNU_PAGE_SIZE', '16384')
if pagesize not in ('4096', '16384'):
    raise SystemExit(f'UNIXNU_PAGE_SIZE must be 4096 or 16384, got {pagesize!r}')


def sign(target, ident, ent=None):
    args = ['codesign', '--force', '--sign', '-', '--options', 'runtime',
            '--pagesize', pagesize, '--identifier', ident]
    if ent is not None:
        args += ['--entitlements', ent]
    run(*args, target)
    run('codesign', '--verify', '--strict', target)


ent_plist = pkg / 'ShengTabletUI.entitlements'
if not ent_plist.is_file():
    raise SystemExit(f'missing entitlements plist: {ent_plist}')
sign(app, 'org.unixnu.sheng.tabletui.app', ent=ent_plist)
sign(bin_dir / 'sheng-hid-probe', 'org.unixnu.sheng.tabletui.hidprobe')

# 6. SHA256SUMS over everything in the bundle.
files = sorted(p for p in out.rglob('*') if p.is_file() and p.name not in ('SHA256SUMS', MARKER))
(out / 'SHA256SUMS').write_text(
    ''.join(hashlib.sha256(p.read_bytes()).hexdigest() + '  ' + str(p.relative_to(out)) + '\n' for p in files)
)
shutil.rmtree(work, ignore_errors=True)
print(out)
