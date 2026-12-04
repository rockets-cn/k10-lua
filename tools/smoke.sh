#!/usr/bin/env bash
# Flash k10-lua to a connected K10 and smoke-test upload+run.
#   bash tools/smoke.sh /dev/cu.usbmodemXXXX
set -euo pipefail
PORT="${1:?usage: smoke.sh <serial-port>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
. ~/.espressif/v5.5.4/esp-idf/export.sh >/dev/null
export IDF_COMPONENT_CACHE_PATH="$ROOT/../.idf-cache"
idf.py -p "$PORT" flash
sleep 3
PY="${PY:-python3}"
"$PY" tools/k10lua.py --port "$PORT" ls
"$PY" tools/k10lua.py --port "$PORT" put examples/hello.lua --run
