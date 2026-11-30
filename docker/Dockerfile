# Build image for wup-ps5: the ps5-payload-sdk (same pinned release ProsperoSunshine builds with), nasm for the
# x264/FFmpeg assembly, and the host toolchain for the Linux simulator build.
FROM debian:trixie
RUN apt-get update -qq && apt-get install -y --no-install-recommends \
        bash ca-certificates clang-18 lld-18 llvm-18-dev libclang-rt-18-dev cmake ninja-build make git curl unzip \
        xz-utils patch python3 nasm pkg-config build-essential \
    && rm -rf /var/lib/apt/lists/*
ARG SDK_VERSION=v0.45
ARG SDK_SHA256=5fac64093d0e3e69f2584ce7935f24f703f622d9681f1495c85b9f00d1291a2c
RUN curl -fL "https://github.com/ps5-payload-dev/sdk/releases/download/${SDK_VERSION}/ps5-payload-sdk.zip" -o /sdk.zip \
    && echo "${SDK_SHA256}  /sdk.zip" | sha256sum -c - \
    && unzip -q /sdk.zip -d /opt && rm /sdk.zip
ENV PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
WORKDIR /repo
