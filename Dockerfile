# syntax=docker/dockerfile:1

FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive

ARG INFERZERO_REPO=https://github.com/rizagp/inferzero.git
ARG INFERZERO_REF=main

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    git \
    g++ \
    python3 \
    python3-venv \
    python3-pip \
    && rm -rf /var/lib/apt/lists/*

# Build inferzero serverz binary (Level Zero & OpenCL are dlopen'd at runtime)
WORKDIR /src
RUN git clone --depth 1 --branch "${INFERZERO_REF}" "${INFERZERO_REPO}" inferzero \
    && cd inferzero \
    && ./build.sh serverz

# Assemble the LocalAI backend bundle
WORKDIR /bundle
COPY backend.proto backend.py requirements.txt protogen.sh run.sh ./
RUN chmod +x protogen.sh run.sh \
    && mkdir -p bin \
    && cp /src/inferzero/bin/serverz bin/serverz \
    && python3 -m venv .venv \
    && .venv/bin/pip install --no-cache-dir -r requirements.txt \
    && .venv/bin/python3 -m grpc_tools.protoc -I. --python_out=. --grpc_python_out=. backend.proto

# LocalAI OCI backend artifact bundle
FROM scratch
COPY --from=builder /bundle /
