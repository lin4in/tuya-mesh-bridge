"""The page is developed against tools/web_mock.py: its /api/state must have the same shape as the board's.
Compares the keys and value types of the board's JSON (state_json, via `web_logic_test --sample`) with
web_mock.state(0). null matches any type; list elements are merged before comparing.
Run by tests/run.sh (TEST_BIN = the built test binary)."""
import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent


def board_sample() -> dict:
    binary = os.environ.get("TEST_BIN")
    if not binary:
        out = pathlib.Path(tempfile.mkdtemp()) / "web_logic_test"
        comp = ROOT / "esphome/components/tuya_mesh"
        subprocess.run(["c++", "-std=c++17", f"-I{comp}", str(ROOT / "tests/web_logic_test.cpp"),
                        str(comp / "web_logic.cpp"), "-o", str(out)], check=True)
        binary = str(out)
    return json.loads(subprocess.run([binary, "--sample"], check=True, capture_output=True, text=True).stdout)


def mock_state() -> dict:
    spec = importlib.util.spec_from_file_location("web_mock", ROOT / "tools/web_mock.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.state(0)


def shape(v):
    if v is None:
        return None
    if isinstance(v, bool):
        return "bool"
    if isinstance(v, (int, float)):
        return "number"
    if isinstance(v, str):
        return "string"
    if isinstance(v, list):
        merged = None
        for e in v:
            merged = merge(merged, shape(e))
        return ["list", merged]
    return {k: shape(x) for k, x in v.items()}


def merge(a, b):
    if a is None:
        return b
    if b is None:
        return a
    if isinstance(a, dict) and isinstance(b, dict):
        out = dict(a)
        for k, v in b.items():
            out[k] = merge(out.get(k), v)
        return out
    if isinstance(a, list) and isinstance(b, list):
        return ["list", merge(a[1], b[1])]
    return a


def compare(a, b, path, errors):
    if a is None or b is None:
        return
    if isinstance(a, dict) and isinstance(b, dict):
        for k in sorted(set(a) | set(b)):
            if k not in a:
                errors.append(f"{path}.{k}: only in the mock")
            elif k not in b:
                errors.append(f"{path}.{k}: only on the board")
            else:
                compare(a[k], b[k], f"{path}.{k}", errors)
    elif isinstance(a, list) and isinstance(b, list):
        if a[1] is None or b[1] is None:
            errors.append(f"{path}[]: empty list, cannot compare (fill it in both samples)")
        else:
            compare(a[1], b[1], f"{path}[]", errors)
    elif a != b:
        errors.append(f"{path}: board {a}, mock {b}")


def main() -> int:
    errors = []
    compare(shape(board_sample()), shape(mock_state()), "state", errors)
    for e in errors:
        print("contract:", e, file=sys.stderr)
    if not errors:
        print("contract OK")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
