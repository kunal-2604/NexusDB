#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

BUILD_TYPE="${BUILD_TYPE:-Debug}"
CLEAN="${CLEAN:-0}"

if [[ "$CLEAN" == "1" ]]; then
    rm -rf build
fi

cmake -S . -B build -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
cmake --build build -j
./build/database-engine/nexus_db --version

PYTHON_BIN="${PYTHON_BIN:-python3}"
if [[ -x "intelligence/.venv/bin/python" ]]; then
    PYTHON_BIN="intelligence/.venv/bin/python"
fi
if "$PYTHON_BIN" -m ruff --version >/dev/null 2>&1; then
    "$PYTHON_BIN" -m ruff check intelligence
fi
