#!/usr/bin/env bash
set -euo pipefail

CURDIR="$(cd "$(dirname "$0")" && pwd)"

if [ -d "$CURDIR/lib" ]; then
  export LD_LIBRARY_PATH="$CURDIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  # Point OpenCL ICD loader at our bundled Intel OpenCL driver if present
  if [ -f "$CURDIR/lib/libigdrcl.so" ] && [ -z "${OCL_ICD_VENDORS:-}" ]; then
    ICD_DIR="${TMPDIR:-/tmp}/inferzero-ocl-icd-$$"
    mkdir -p "$ICD_DIR"
    printf '%s\n' "$CURDIR/lib/libigdrcl.so" > "$ICD_DIR/intel.icd"
    export OCL_ICD_VENDORS="$ICD_DIR"
  fi
fi

exec "$CURDIR/bin/inferzero-grpc" "$@"
