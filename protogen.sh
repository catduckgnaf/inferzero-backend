#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
python3 -m grpc_tools.protoc \
  -I. \
  --python_out=. \
  --grpc_python_out=. \
  backend.proto
echo "Generated backend_pb2.py and backend_pb2_grpc.py"
