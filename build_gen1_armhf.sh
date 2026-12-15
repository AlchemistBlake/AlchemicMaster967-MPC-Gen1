#!/usr/bin/env bash
# =============================================================================
# BUILD: Alchemic Master 967 -> Akai MPC Gen 1 (armhf, glibc 2.31, Cortex-A17)
# USAGE: chmod +x build_gen1_armhf.sh && ./build_gen1_armhf.sh
# REQUIRES: zig (>= 0.11) in PATH — single binary from https://ziglang.org
# =============================================================================
set -euo pipefail

VENDOR="Allcorn Systems"
PLUGIN="Alchemic Master 967"
BIN_NAME="AlchemicMaster967.so"

OUT_GEN1="dist_gen1_armhf/VST2 Plugins/${VENDOR} - VST - ${PLUGIN}"
OUT_GEN2="dist_gen2_aarch64/VST2 Plugins/${VENDOR} - VST - ${PLUGIN}"

mkdir -p "${OUT_GEN1}" "${OUT_GEN2}"

COMMON_FLAGS=(
  -std=c++17
  -O3
  -ffast-math
  -fno-finite-math-only
  -fno-exceptions
  -fno-rtti
  -fPIC
  -shared
  -fvisibility=hidden
  -Wl,--no-undefined
)

echo "[1/4] Compiling Gen 1 (32-bit armhf | Rockchip RK3288 Cortex-A17 NEON | glibc 2.31)..."
zig c++ -target arm-linux-gnueabihf.2.31 \
  -mcpu=cortex_a17+neon_vfpv4 \
  "${COMMON_FLAGS[@]}" \
  src/AlchemicMaster967.cpp \
  -o "${OUT_GEN1}/${BIN_NAME}"

cp plugin.json ui.json "${OUT_GEN1}/"

echo "[2/4] Compiling Gen 2 (64-bit aarch64 | glibc 2.31)..."
zig c++ -target aarch64-linux-gnu.2.31 \
  "${COMMON_FLAGS[@]}" \
  src/AlchemicMaster967.cpp \
  -o "${OUT_GEN2}/${BIN_NAME}"

cp plugin.json ui.json "${OUT_GEN2}/"

echo "[3/4] Packaging Gen 1 & Gen 2 SD/USB archives..."
(cd dist_gen1_armhf && zip -r ../AlchemicMaster967_MPC_Gen1_armhf.zip "VST2 Plugins")
(cd dist_gen2_aarch64 && zip -r ../AlchemicMaster967_MPC_Gen2_aarch64.zip "VST2 Plugins")

echo "[4/4] Verifying ELF binary targets..."
if command -v file >/dev/null 2>&1; then
  file "${OUT_GEN1}/${BIN_NAME}"
  file "${OUT_GEN2}/${BIN_NAME}"
fi

echo "DONE -> AlchemicMaster967_MPC_Gen1_armhf.zip is ready for your friend's MPC."
