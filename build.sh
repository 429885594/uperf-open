#!/bin/sh
# Build a static arm64 binary. Works natively on an aarch64 host (g++) or with
# a cross compiler (aarch64-linux-gnu-g++). Override with CXX=...
set -e
cd "$(dirname "$0")"
CXX=${CXX:-$(command -v aarch64-linux-gnu-g++ || command -v g++)}
mkdir -p build
$CXX -std=c++17 -O2 -static -s -Wall -Wextra -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -o build/uperf-open src/main.cpp
echo "built: build/uperf-open ($(wc -c < build/uperf-open) bytes)"
