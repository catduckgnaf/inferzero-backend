# LocalAI inferzero Backend

A LocalAI gRPC backend that wraps [inferzero](https://github.com/rizagp/inferzero)'s `serverz` engine for fast GGUF inference on Intel integrated GPUs (Meteor Lake / Lunar Lake / Panther Lake) and discrete Intel Arc GPUs via Level Zero & OpenCL.

## How It Works

This backend implements LocalAI's `backend.proto` gRPC contract in Python (`backend.py`) and manages an `inferzero` `serverz` subprocess:
- `LoadModel`: launches `serverz` on a local ephemeral port with the requested GGUF model and waits for readiness.
- `Predict` / `PredictStream`: proxies chat (`/v1/chat/completions`) and completion (`/v1/completions`) requests to `serverz`, including SSE streaming and token usage reporting.
- `AudioTranscription`: proxies audio files to `serverz`'s `/v1/audio/transcriptions` endpoint.
- `Free`: gracefully terminates the `serverz` subprocess.

## Local Development / Testing

1. Build `serverz` from `inferzero` (requires `g++` 13+ on x86-64 Linux):
   ```bash
   git clone --depth 1 https://github.com/rizagp/inferzero.git
   (cd inferzero && ./build.sh serverz)
   mkdir -p bin && cp inferzero/bin/serverz bin/serverz
   ```

2. Set up the Python environment and generate gRPC stubs:
   ```bash
   python3 -m venv .venv
   .venv/bin/pip install -r requirements.txt
   ./protogen.sh
   ```

3. Run with LocalAI as an external gRPC backend:
   ```bash
   local-ai --external-grpc-backends "inferzero:/home/firstof9/github/inferzero-backend/run.sh"
   ```

4. Reference `backend: inferzero` in your LocalAI model YAML:
   ```yaml
   name: qwen3.5-4b
   backend: inferzero
   parameters:
     model: Qwen3.5-4B-UD-Q4_K_XL.gguf
   ```

## Environment Variables

| Variable | Default | Description |
|---|---|---|
| `INFERZERO_BIN` | `./bin/serverz` | Path to the `serverz` binary |
| `INFERZERO_CTX` | `auto` | Default `--ctx` value when `ContextSize` is not set |
| `INFERZERO_EXTRA_ARGS` | *(empty)* | Extra CLI flags passed to `serverz` (e.g. `--mtp --slots 2`) |
| `INFERZERO_STARTUP_TIMEOUT` | `300` | Seconds to wait for `serverz` to finish loading a model |
| `LOG_LEVEL` | `INFO` | Python logging level |

## Runtime Requirements

- x86-64 Linux host with an Intel GPU (`/dev/dri` passed through in Docker)
- Intel Level Zero (`libze_loader.so.1`) and OpenCL (`libOpenCL.so.1`) compute runtime installed on the host / LocalAI container
