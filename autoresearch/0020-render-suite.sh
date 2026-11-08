#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p .dos-build/render-research
# Three retail maps, 160 moving-camera frames each, production DOSBox path.
gtimeout --kill-after=15s 450s python3 scripts/run-dos-entity-suite.py > .dos-build/render-research/suite.log 2>&1 || {
  tail -40 .dos-build/render-research/suite.log >&2
  exit 1
}
rg -q '^status=PASS$' .dos-build/render-research/suite.log
rg '^METRIC |^status=' .dos-build/render-research/suite.log
python3 - <<'PY'
from pathlib import Path
import runpy
from shutil import copyfile

artifacts = Path('.dos-build/guest')
baselines = Path('.dos-build/render-research')
diff_stats = runpy.run_path('scripts/check-dos-bench.py')['diff_stats']
for scene in ('SSTOWN', 'HIVE1', 'TUTORIAL2'):
    evidence = (artifacts / f'ENTITY-{scene}-EVIDENCE.TXT').read_text()
    fields = dict(line.split('=', 1) for line in evidence.splitlines() if '=' in line)
    for phase in ('world', 'entities', 'sky', 'lights', 'blend', 'particles', 'clear', 'present'):
        print(f'METRIC {scene.lower()}_{phase}_us={int(fields[f"bench-avg-us-{phase}"])}', flush=True)
    expected_frames = {'SSTOWN': '132', 'HIVE1': '132', 'TUTORIAL2': '144'}[scene]
    if fields.get('bench-frames') != expected_frames:
        raise SystemExit(f'{scene}: expected {expected_frames} measured frames')
    capture = artifacts / f'ENTITY-{scene}-CLIENT.PPM'
    baseline = baselines / f'baseline-{scene}.PPM'
    if not baseline.exists():
        copyfile(capture, baseline)
    width, height, _, big, psnr = diff_stats(baseline, capture)
    print(f'GATE {scene}: {big}/{width * height} pixels >2LSB; PSNR={psnr:.2f}dB', flush=True)
    if big > width * height * 0.02 or psnr < 32:
        raise SystemExit(f'{scene}: retail capture changed outside quality budget')
PY
