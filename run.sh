#!/usr/bin/env bash
set -euo pipefail

CURDIR="$(cd "$(dirname "$0")" && pwd)"

if [ -d "$CURDIR/lib" ]; then
  export LD_LIBRARY_PATH="$CURDIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

if [ -x "$CURDIR/bin/serverz" ]; then
  export INFERZERO_BIN="$CURDIR/bin/serverz"
fi

if [ -x "$CURDIR/.venv/bin/python3" ]; then
  exec "$CURDIR/.venv/bin/python3" "$CURDIR/backend.py" "$@"
else
  exec python3 "$CURDIR/backend.py" "$@"
fi
