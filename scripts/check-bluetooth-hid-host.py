#!/usr/bin/env python3
"""Host ASan/UBSan test for Bluetooth 2.4 GHz coex policy, BLE HID conn-param floor, and board contracts."""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / 'kits/sheng' if (ROOT / 'kits/sheng').is_dir() else ROOT / 'package'

REQUIRED_BT_TOKENS = (
    'BluetoothCoexPolicy.h',
    'nw_wifi_status_get',
    'native_wifi_stats[0]',
    'native_wifi_mhi[0]',
    'coex_pushed_valid',
    '__atomic_thread_fence(__ATOMIC_RELEASE)',
    '__atomic_thread_fence(__ATOMIC_ACQUIRE)',
    'sheng_bt_coex_evaluate',
    'sheng_bt_coex_next_deadline',
    'qbt_set_wifi_coex',
    'QBT_LE_CONN_PARAM_API',
    'qbt_set_le_conn_param_min_interval',
    'bt-coex',
    'bt-le-min-interval',
    'sleepQuiesceOnWorker',
    'sleepResumeOnWorker',
    'geniQuiescedState',
    'bt.geni.state != QBT_GENI_RUN',
    'initial_boot_pending',
    'SHENG_BT_WIFI_STA_ASSOC_MIN == NW_STA_ASSOC',
    'btSleepWake',
    'sheng_bt_sleep_quiesce',
    'sheng_bt_sleep_resume',
    'powerResult(true,-EAGAIN)',  # PR #260 sleep power-request handling preserved
)

bt_src = (PACKAGE / 'BluetoothProbe.cpp').read_text(encoding='utf-8')
missing = [tok for tok in REQUIRED_BT_TOKENS if tok not in bt_src]
if missing:
    raise SystemExit(f'FAIL bluetooth contract: missing {missing} in BluetoothProbe.cpp')
if 'bt.geni.state == QBT_GENI_RUN) ? quiesce() : 0' in bt_src:
    raise SystemExit('FAIL bluetooth contract: stale GENI RUN-only quiesce ternary must not exist')
if 'SHENG_BT_WIFI_STA_AUTH_MIN' in (PACKAGE / 'BluetoothCoexPolicy.h').read_text(encoding='utf-8'):
    raise SystemExit('FAIL bluetooth contract: rename SHENG_BT_WIFI_STA_AUTH_MIN -> SHENG_BT_WIFI_STA_ASSOC_MIN')

sleep_src = (PACKAGE / 'ShengSleep.cpp').read_text(encoding='utf-8')
if sleep_src.count('sheng_bt_sleep_resume()') < 2:
    raise SystemExit('FAIL bluetooth contract: ShengSleep.cpp must call sheng_bt_sleep_resume() in WillNotSleep and HasPoweredOn')

wifi_src = (PACKAGE / 'WifiProbe.cpp').read_text(encoding='utf-8')
if '__atomic_store_n(&st[0], r ? (uint32_t)(0x80000000u | (uint32_t)(-r & 0xffff)) : 21u, __ATOMIC_RELEASE)' not in wifi_src:
    raise SystemExit('FAIL bluetooth contract: WifiProbe.cpp must publish st[0]=21 with __ATOMIC_RELEASE')

build_script = ROOT / 'scripts/build-gop-legacy-display-27.py'
if build_script.is_file():
    bsrc = build_script.read_text(encoding='utf-8')
    if "'WifiProbe.cpp'" not in bsrc or 'missing_from_manifest' not in bsrc:
        raise SystemExit('FAIL bluetooth contract: build-gop-legacy-display-27.py must hash WifiProbe.cpp and verify manifest completeness')

diag_src = (PACKAGE / 'BootDiagExport.c').read_text(encoding='utf-8')
for tok in ('unixnu_bt_coex', 'unixnu_bt_le_min_interval', 'unixnu_bt_coex_diag'):
    if tok not in diag_src:
        raise SystemExit(f'FAIL bluetooth contract: missing {tok} in BootDiagExport.c')
for line in diag_src.splitlines():
    if 'SYSCTL_PROC' in line and ('unixnu_bt_coex,' in line or 'unixnu_bt_le_min_interval,' in line):
        if 'CTLFLAG_ANYBODY' in line:
            raise SystemExit(f'FAIL bluetooth security contract: writable BT sysctl must be root-only: {line}')

with tempfile.TemporaryDirectory() as tmp:
    exe_c = Path(tmp) / 'bt-hid-coex-c'
    exe_cpp = Path(tmp) / 'bt-hid-coex-cpp'
    subprocess.run([
        'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=address,undefined',
        str(PACKAGE / 'tests/bluetooth_hid_coex_host.c'), '-o', str(exe_c),
    ], check=True)
    out = subprocess.run([str(exe_c)], check=True, capture_output=True, text=True).stdout.strip()

    cpp_check = Path(tmp) / 'bt_coex_cpp_check.cpp'
    cpp_check.write_text(
        '#include "BluetoothCoexPolicy.h"\n'
        'int main() {\n'
        '    ShengBtCoexPolicy p{};\n'
        '    sheng_bt_coex_init(&p, SHENG_BT_COEX_AUTO, SHENG_BT_COEX_HOLD_NS);\n'
        '    int chg = 0;\n'
        '    return sheng_bt_coex_evaluate(&p, 0, 6u, 2412u, 1000ULL, &chg) == 1 && chg == 1 ? 0 : 1;\n'
        '}\n',
        encoding='utf-8',
    )
    subprocess.run([
        'c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-I', str(PACKAGE),
        str(cpp_check), '-o', str(exe_cpp),
    ], check=True)
    subprocess.run([str(exe_cpp)], check=True)

print(f'{out} (+ C++17 header check + {len(REQUIRED_BT_TOKENS)} BluetoothProbe.cpp contract checks)')
sys.exit(0 if out.startswith('PASS') else 1)
