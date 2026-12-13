#!/usr/bin/env bash
# Antigravity PostToolUse hook: silently auto-format or verify C/C++ files if clang-format is installed.
# Always returns valid empty JSON {} so it fails open and never disrupts the agent loop.
set -euo pipefail

INPUT=$(cat)
if ! command -v clang-format >/dev/null 2>&1; then
    printf '{}\n'
    exit 0
fi

TARGET_PATH=$(python3 -c '
import json, sys
try:
    data = json.loads(sys.argv[1])
    args = data.get("toolCall", {}).get("args", {})
    print(args.get("Path", ""))
except Exception:
    pass
' "$INPUT" 2>/dev/null || true)

if [[ -n "$TARGET_PATH" && -f "$TARGET_PATH" && "$TARGET_PATH" =~ \.(c|h|cpp|hpp)$ ]]; then
    clang-format -i "$TARGET_PATH" >/dev/null 2>&1 || true
fi

printf '{}\n'
