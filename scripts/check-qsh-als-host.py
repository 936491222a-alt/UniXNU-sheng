#!/usr/bin/env python3
"""Host ASan/UBSan tests for QcomQshPb.h, QcomQshAls.h, QcomQrtr service hook, and ShengAls.c."""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / 'kits/sheng' if (ROOT / 'kits/sheng').is_dir() else ROOT / 'package'
SOURCES = ['tests/qsh_als_host.c', 'ShengAls.c', 'QcomQrtr.c']

with tempfile.TemporaryDirectory(prefix='qsh-als-') as tmp:
    for label, extra in (('ipados-500nit', []), ('macos-900nit', ['-DXNU_TARGET_OS_OSX=1'])):
        exe = Path(tmp) / f'qsh-als-host-{label}'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=address,undefined',
                        *extra, '-I', str(PACKAGE), *[str(PACKAGE / s) for s in SOURCES], '-o', str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.strip()
        print(f'{label}: {out}')
        if not out.startswith('PASS'):
            sys.exit(1)
sys.exit(0)
