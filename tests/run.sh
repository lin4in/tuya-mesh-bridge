#!/bin/sh
# Host tests for the web interface logic (no board needed): .../tests/run.sh, from any folder.
# Builds tests/web_logic_test.cpp against the component's web_logic.cpp, runs it, then the JSON contract test.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
C="$ROOT/esphome/components/tuya_mesh"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
c++ -std=c++17 -Wall -Wextra -Werror -I"$C" "$ROOT/tests/web_logic_test.cpp" "$C/web_logic.cpp" -o "$OUT/web_logic_test"
"$OUT/web_logic_test"
if [ -f "$ROOT/tests/contract_test.py" ]; then
  TEST_BIN="$OUT/web_logic_test" python3 -I "$ROOT/tests/contract_test.py"
fi
