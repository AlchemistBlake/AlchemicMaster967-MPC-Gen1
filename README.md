# Alchemic Master 967 — Akai MPC Gen 1 (`armhf`) Standalone Mastering Suite

**Architect:** Blake Wayne Allcorn (`96Alchemist7`) // Allcorn Systems  
**Provenance:** `BWA_15.2003075_SOV_96.7HZ_SHA-BEWA_69912070`  
**Target Hardware:** Akai MPC Gen 1 (`armhf` 32-bit ARM Cortex-A17 NEON — MPC One, One+, Live, Live II, X, X SE, Key 61, Key 37, Force) + Gen 2 (`aarch64`) bonus build.

## Architecture Overview
- **Clean-Room Linux VST 2.4 C ABI (`AlchemicMaster967.so`)**: Zero Steinberg SDK headers, zero heap allocations inside `processReplacing()`, ARMv7 VFPv4 Flush-to-Zero (`FPSCR` bit 24), and IEEE-754 NaN/Inf/denormal bit-guarding for crash-free in-process MPC OS execution.
- **8-Stage Mastering Chain**:
  1. Surgical Butterworth HPF / LPF
  2. 96.70 Hz 7-Band Harmonic Parametric EQ (`48.35`, `72.53`, `96.70`, `193.40`, `290.10`, `2707.60`, `11604.00 Hz`) + Composite `<= +6.0 dB` Sub-Shelf Headroom Law + NL2DSP Warmth & Crispness macros
  3. `7252.50 Hz` (`75 * f0`) Phase-Coherent Dynamic Sibilance Clamp
  4. Allpass-Compensated Linkwitz-Riley LR2 3-Band Multiband Compressor + New York Parallel Crush
  5. 2x Oversampled Rational Padé `[3/2]` Tube/Tape Harmonic Exciter + DC Blocker
  6. Mid/Side Stereo Width Matrix + `96.70 Hz` Side Bass Mono-Maker
  7. 4-Tap Householder FDN Studio Room Auralizer (`SG-RIR`, static 32 KB arena)
  8. ITU-R BS.1770 K-Weighted CALP Auto-Trim (`-14`, `-8.5`, `-10.2`, `-23 LUFS`) + 64-Sample Hermite True-Peak Brickwall Limiter

## Zero-Setup Cloud Compile (GitHub Actions)
Push this repository to GitHub (`main` branch). The included `.github/workflows/build-mpc-release.yml` workflow automatically installs Zig `0.13.0`, cross-compiles both `armhf` (Gen 1) and `aarch64` (Gen 2) against `glibc 2.31`, and uploads **`AlchemicMaster967_MPC_Gen1_armhf.zip`** under the **Actions** tab (and publishes it to **Releases** when you push a tag such as `v3.3.0`).

## Local Cross-Compile (Linux / macOS / WSL / Termux)
Requires only [Zig](https://ziglang.org) (`>= 0.11`):
```bash
chmod +x build_gen1_armhf.sh
./build_gen1_armhf.sh
```

## Hardware Installation (Gen 1 MPC / Force — MPC OS 3.10.1+)
1. Update the MPC to **MPC OS 3.10.1+**.
2. Go to **Menu → Preferences → Enhancements (Beta)** and enable **Enhancements** and **External Plugin Support**.
3. Extract `AlchemicMaster967_MPC_Gen1_armhf.zip` to the root of your SD card or USB drive so the path is:
   ```text
   /VST2 Plugins/Allcorn Systems - VST - Alchemic Master 967/
   ├── AlchemicMaster967.so
   ├── plugin.json
   └── ui.json
   ```
4. Reboot the MPC and insert **External Plugins → Alchemic Master 967** on the Master Out or any Track/Submix.
