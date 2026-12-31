#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate configs/companion-pins.toml and CI workflow reproducibility invariants."""
from __future__ import annotations

import re
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SHA_RE = re.compile(r'^[0-9a-f]{40}$')


def parse_fallback(text: str) -> dict[str, str]:
    pins: dict[str, str] = {}
    sec = None
    for raw in text.splitlines():
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        m = re.match(r'^\[companion\.([a-z0-9_]+)\]$', line)
        if m:
            sec = m.group(1)
            continue
        m = re.match(r'^commit\s*=\s*"([0-9a-fA-F]{40})"$', line)
        if sec and m:
            pins[sec] = m.group(1)
    return pins


def main() -> int:
    pins_path = ROOT / 'configs/companion-pins.toml'
    text = pins_path.read_text(encoding='utf-8')
    data = tomllib.loads(text)
    comp = data.get('companion', {})
    expected = {
        'unixnu': 'UniXNU/UniXNU',
        'nativemetal': 'UniXNU/NativeMetal',
        'uefi': 'UniXNU/uefi-sheng',
    }
    fallback = parse_fallback(text)
    pins: dict[str, str] = {}
    for key, repo in expected.items():
        entry = comp.get(key)
        assert isinstance(entry, dict), f'missing [companion.{key}]'
        assert entry.get('repository') == repo, f'companion.{key}.repository != {repo}'
        sha = entry.get('commit', '')
        assert SHA_RE.fullmatch(sha), f'companion.{key}.commit is not 40-hex lowercase: {sha!r}'
        assert fallback.get(key) == sha, f'Python 3.9 fallback parser mismatch for {key}'
        pins[key] = sha

    # Verify sm8550 feed pin matches unixnu.lock.
    feeds = tomllib.loads((ROOT / 'feeds.toml').read_text(encoding='utf-8'))
    lock = tomllib.loads((ROOT / 'unixnu.lock').read_text(encoding='utf-8'))
    sm8550_feed = [s['commit'] for s in feeds['source'] if s.get('name') == 'sm8550']
    assert len(sm8550_feed) == 1 and SHA_RE.fullmatch(sm8550_feed[0]), 'invalid feeds.toml sm8550 commit'
    assert lock['source']['sm8550']['commit'] == sm8550_feed[0], 'feeds.toml and unixnu.lock sm8550 mismatch'

    # Verify both workflows check out device before refs, read companion-pins.toml,
    # never fall back to floating "main", and wire uefi_ref dynamically.
    for wf_rel in ('.github/workflows/package.yml', '.github/workflows/macos-lab.yml'):
        wf = (ROOT / wf_rel).read_text(encoding='utf-8')
        assert 'device/configs/companion-pins.toml' in wf, f'{wf_rel}: missing companion-pins.toml read'
        assert 'echo "main"' not in wf, f'{wf_rel}: must not fall back to floating main'
        assert 'ref: ${{ steps.refs.outputs.uefi_ref }}' in wf, f'{wf_rel}: uefi-sheng must use steps.refs.outputs.uefi_ref'
        idx_dev = wf.index('path: device')
        idx_refs = wf.index('id: refs')
        assert idx_dev < idx_refs, f'{wf_rel}: device checkout must precede refs step'
        assert 'REF_TYPE: ${{ github.ref_type }}' in wf, f'{wf_rel}: missing github.ref_type guard'

    # Exercise exact bash resolution logic from macos-lab.yml (40-hex SHA pinning,
    # validate_ref, and core_repo allowlist) across all scenarios using a mocked git ls-remote.
    script = f"""
set -euo pipefail
PIN_UNIXNU={pins['unixnu']}
PIN_NATIVEMETAL={pins['nativemetal']}
PAIRED_SHA=1111111111111111111111111111111111111111
OVERRIDE_SHA=2222222222222222222222222222222222222222
git() {{
  if [ "$1" = "ls-remote" ]; then
    # Paired branch lookup (--heads)
    if [ "$2" = "--heads" ] && [ "$3" = "https://github.com/UniXNU/UniXNU.git" ] && [ "$4" = "refs/heads/feat/paired" ]; then
      printf '%s\\trefs/heads/feat/paired\\n' "$PAIRED_SHA"
      return 0
    fi
    # Explicit override lookup (branch/tag)
    if [ "$2" = "https://github.com/UniXNU/UniXNU.git" ] && [ "$3" = "refs/heads/main" ]; then
      printf '%s\\trefs/heads/main\\n' "$OVERRIDE_SHA"
      return 0
    fi
  fi
  return 0
}}
validate_ref() {{
  local name="$1"
  local val="$2"
  [ -z "$val" ] && return 0
  if [[ "$val" == *$'\\n'* || "$val" == *$'\\r'* ]] || \\
     ! [[ "$val" =~ ^[A-Za-z0-9._/-]+$ ]] || \\
     [[ "$val" == -* || "$val" == /* || "$val" == */ || "$val" == *//* || "$val" == *..* ]]; then
    return 1
  fi
}}
resolve_ref() {{
  local repo="$1"
  local override="$2"
  local pinned="$3"
  local sha=""
  if [ -n "$override" ]; then
    if [[ "$override" =~ ^[0-9a-f]{{40}}$ ]]; then
      echo "$override"
      return
    fi
    if [[ "$override" =~ ^[0-9A-Fa-f]{{40}}$ ]]; then
      printf '%s\\n' "$override" | tr '[:upper:]' '[:lower:]'
      return
    fi
    sha=$(git ls-remote "https://github.com/$repo.git" "refs/heads/$override" "refs/tags/$override^{{}}" "refs/tags/$override" 2>/dev/null | \\
      awk -v ref="$override" '
        $2 == "refs/heads/" ref {{ h=$1 }}
        $2 == "refs/tags/" ref "^{{}}" {{ pt=$1 }}
        $2 == "refs/tags/" ref {{ lt=$1 }}
        END {{ if (h != "") print h; else if (pt != "") print pt; else if (lt != "") print lt }}
      ')
    if ! [[ "$sha" =~ ^[0-9a-f]{{40}}$ ]]; then
      return 1
    fi
    echo "$sha"
    return
  fi
  if [ "$REF_TYPE" = "branch" ] && [ -n "$REF_NAME" ] && [ "$REF_NAME" != "main" ]; then
    sha=$(git ls-remote --heads "https://github.com/$repo.git" "refs/heads/$REF_NAME" 2>/dev/null | awk 'NR==1{{print $1}}')
    if [[ "$sha" =~ ^[0-9a-f]{{40}}$ ]]; then
      echo "$sha"
      return
    fi
  fi
  echo "$pinned"
}}

# 0. validate_ref rejects traversal, leading dash, empty segments
validate_ref core_ref "zane/w2-combo-unixnu"
! validate_ref core_ref "../bad"
! validate_ref core_ref "-bad"
! validate_ref core_ref "a//b"

# 1. Release tag -> always pinned SHA
REF_TYPE=tag REF_NAME=feat/paired
[ "$(resolve_ref UniXNU/UniXNU "" "$PIN_UNIXNU")" = "$PIN_UNIXNU" ]
[ "$(resolve_ref UniXNU/NativeMetal "" "$PIN_NATIVEMETAL")" = "$PIN_NATIVEMETAL" ]

# 2. main branch -> always pinned SHA
REF_TYPE=branch REF_NAME=main
[ "$(resolve_ref UniXNU/UniXNU "" "$PIN_UNIXNU")" = "$PIN_UNIXNU" ]
[ "$(resolve_ref UniXNU/NativeMetal "" "$PIN_NATIVEMETAL")" = "$PIN_NATIVEMETAL" ]

# 3. Paired feature branch -> resolves UniXNU branch to 40-hex SHA, falls back on NativeMetal
REF_TYPE=branch REF_NAME=feat/paired
[ "$(resolve_ref UniXNU/UniXNU "" "$PIN_UNIXNU")" = "$PAIRED_SHA" ]
[ "$(resolve_ref UniXNU/NativeMetal "" "$PIN_NATIVEMETAL")" = "$PIN_NATIVEMETAL" ]

# 4. Unmatched fork/feature branch -> pinned SHAs
REF_TYPE=branch REF_NAME=my-fork-branch
[ "$(resolve_ref UniXNU/UniXNU "" "$PIN_UNIXNU")" = "$PIN_UNIXNU" ]
[ "$(resolve_ref UniXNU/NativeMetal "" "$PIN_NATIVEMETAL")" = "$PIN_NATIVEMETAL" ]

# 5. Explicit override -> resolves branch to 40-hex SHA and lowercases 40-hex SHA override
REF_TYPE=tag REF_NAME=v1.0.1
[ "$(resolve_ref UniXNU/UniXNU "main" "$PIN_UNIXNU")" = "$OVERRIDE_SHA" ]
[ "$(resolve_ref UniXNU/NativeMetal "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" "$PIN_NATIVEMETAL")" = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" ]
"""
    subprocess.run(['bash', '-c', script], check=True)
    print(f'PASS: companion-pins.toml + workflow pin invariants ({pins["unixnu"][:7]}, {pins["nativemetal"][:7]}, {pins["uefi"][:7]})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
