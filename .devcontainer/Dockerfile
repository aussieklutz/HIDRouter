# Build environment for HID Router: PlatformIO (ESP-IDF 6 for ESP32-S3),
# Python tooling, Go for the slot manager, and a host C++ compiler for the
# router_core unit tests. The CI workflow installs the same versions.
FROM mcr.microsoft.com/devcontainers/python:3.12-bookworm

ARG GO_VERSION=1.24.4
ARG PLATFORMIO_VERSION=6.1.19

RUN apt-get update \
    && export DEBIAN_FRONTEND=noninteractive \
    && apt-get install -y --no-install-recommends build-essential clang cmake ninja-build git curl unzip udev \
    && rm -rf /var/lib/apt/lists/*

# Go (no cgo needed: the UI's serial and Bluetooth libraries are pure Go on Linux/Windows).
RUN arch="$(dpkg --print-architecture)" \
    && curl -fsSL "https://go.dev/dl/go${GO_VERSION}.linux-${arch}.tar.gz" | tar -C /usr/local -xz
ENV PATH="/usr/local/go/bin:/home/vscode/go/bin:${PATH}"

# PlatformIO itself; the ESP-IDF toolchain is fetched on first build into
# ~/.platformio, which devcontainer.json keeps in a named volume.
RUN pip install --no-cache-dir "platformio==${PLATFORMIO_VERSION}"

# Flashing from inside the container on a Linux host needs the serial devices
# passed through (see devcontainer.json); these group memberships make them usable.
RUN usermod -aG dialout vscode
