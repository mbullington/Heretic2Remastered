#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p .dos-build/render-research
if [ ! -f .dos-build/heretic2-dos/build.ninja ]; then
  CMAKE_BUILD_PARALLEL_LEVEL=1 gtimeout --kill-after=15s 360s ./scripts/build-dos-bootstrap.sh > .dos-build/render-research/build.log 2>&1
else
  gtimeout --kill-after=15s 360s nix shell \
    'github:NixOS/nixpkgs/f2b17eb1b90f6a359082035b4538d4c63017aec3#djgpp_i586' \
    'github:NixOS/nixpkgs/f2b17eb1b90f6a359082035b4538d4c63017aec3#cmake' \
    'github:NixOS/nixpkgs/f2b17eb1b90f6a359082035b4538d4c63017aec3#ninja' \
    -c cmake --build .dos-build/heretic2-dos --parallel 1 --target SILVER \
    > .dos-build/render-research/build.log 2>&1 || {
      tail -35 .dos-build/render-research/build.log >&2
      exit 1
    }
fi
