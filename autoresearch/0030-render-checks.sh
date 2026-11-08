#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
gtimeout --kill-after=15s 120s python3 scripts/run-dos-renderer.py > .dos-build/render-research/renderer.log 2>&1 || {
  tail -35 .dos-build/render-research/renderer.log >&2
  exit 1
}
python3 - <<'PY'
from pathlib import Path
import runpy
from shutil import copyfile

artifacts = Path('.dos-build/guest')
baselines = Path('.dos-build/render-research')
diff_stats = runpy.run_path('scripts/check-dos-bench.py')['diff_stats']
for name in ('EFFECTS', 'RENDER', 'FLEXOLD', 'FLEXMID', 'FLEXNEW', 'FLEXSKEL'):
    capture = artifacts / f'{name}.PPM'
    baseline = baselines / f'baseline-{name}.PPM'
    if not baseline.exists():
        copyfile(capture, baseline)
    width, height, _, big, psnr = diff_stats(baseline, capture)
    print(f'GATE {name}: {big}/{width * height} pixels >2LSB; PSNR={psnr:.2f}dB', flush=True)
    limit = 0.0006 if name == 'EFFECTS' else 0.02
    if big > width * height * limit or (name != 'EFFECTS' and psnr < 32):
        raise SystemExit(f'{name}: synthetic capture changed outside quality budget')
PY
