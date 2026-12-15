// =============================================================================
// PROJECT: Alchemic Sovereign Mastering Suite v3.3 (MPC Gen 1 armhf Edition)
// ARCHITECT: Blake Wayne Allcorn (96Alchemist7) // Allcorn Systems
// PROVENANCE: BWA_15.2003075_SOV_96.7HZ_SHA-BEWA_69912070
// ABI: Clean-Room Linux VST 2.4 C Interface (32-bit armhf & 64-bit aarch64)
// SIGNAL FLOW:
//   Input Drive -> Surgical Butterworth HPF/LPF -> 96.70 Hz 7-Band NL2DSP EQ
//   (+6.0 dB Composite Sub-Shelf Headroom Guard + Warmth/Crispness Macros) ->
//   7252.50 Hz (75*f0) Phase-Coherent Dynamic Sibilance Clamp ->
//   Allpass-Compensated LR2 3-Band Multiband Compressor + NY Parallel Crush ->
//   2x Oversampled Rational Pade Tube/Tape Harmonic Exciter ->
//   M/S Stereo Width Matrix + 96.70 Hz Side Bass Mono-Maker ->
//   4-Tap Householder FDN Studio Room Auralizer (SG-RIR) ->
//   ITU-R BS.1770 K-Weighted CALP Auto-Trim + 64-Sample Hermite True-Peak
//   Brickwall Limiter -> Parameter 0 Host-Safe Master Output Trim.
// =============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

// -----------------------------------------------------------------------------
// 1. CLEAN-ROOM VST 2.4 BINARY INTERFACE (ZERO STEINBERG SDK DEPENDENCY)
// -----------------------------------------------------------------------------
using VstInt32  = int32_t;
using VstIntPtr = intptr_t;

struct AEffect;
using audioMasterCallback      = VstIntPtr (*)(AEffect*, VstInt32, VstInt32, VstIntPtr, void*, float);
using AEffectDispatcherProc    = VstIntPtr (*)(AEffect*, VstInt32, VstInt32, VstIntPtr, void*, float);
using AEffectProcessProc       = void (*)(AEffect*, float**, float**, VstInt32);
using AEffectProcessDoubleProc = void (*)(AEffect*, double**, double**, VstInt32);
using AEffectSetParameterProc  = void (*)(AEffect*, VstInt32, float);
using AEffectGetParameterProc  = float (*)(AEffect*, VstInt32);

struct AEffect {
    VstInt32 magic;
    AEffectDispatcherProc dispatcher;
    AEffectProcessProc process;
    AEffectSetParameterProc setParameter;
    AEffectGetParameterProc getParameter;
    VstInt32 numPrograms;
    VstInt32 numParams;
    VstInt32 numInputs;
    VstInt32 numOutputs;
    VstInt32 flags;
    VstIntPtr resvd1;
    VstIntPtr resvd2;
    VstInt32 initialDelay;
    VstInt32 realQualities;
    VstInt32 offQualities;
    float ioRatio;
    void* object;
    void* user;
    VstInt32 uniqueID;
    VstInt32 version;
    AEffectProcessProc processReplacing;
    AEffectProcessDoubleProc processDoubleReplacing;
    char future[56];
};

static_assert(sizeof(void*) == 4 ? sizeof(AEffect) == 144 : sizeof(AEffect) == 192,
              "AEffect binary layout mismatch for target pointer width");

enum VstOpcodes : VstInt32 {
    effOpen                    = 0,
    effClose                   = 1,
    effSetProgram              = 2,
    effGetProgram              = 3,
    effSetProgramName          = 4,
    effGetProgramName          = 5,
    effGetParamLabel           = 6,
    effGetParamDisplay         = 7,
    effGetParamName            = 8,
    effSetSampleRate           = 10,
    effSetBlockSize            = 11,
    effMainsChanged            = 12,
    effGetChunk                = 23,
    effSetChunk                = 24,
    effCanBeAutomated          = 26,
    effGetProgramNameIndexed   = 29,
    effGetEffectName           = 45,
    effGetVendorString         = 47,
    effGetProductString        = 48,
    effGetVendorVersion        = 49,
    effCanDo                   = 51,
    effGetTailSize             = 52,
    effGetVstVersion           = 58
};

static constexpr VstInt32 kEffectMagic            = 0x56737450; // 'VstP'
static constexpr VstInt32 kPluginUniqueID         = 0x414D3936; // 'AM96'
static constexpr VstInt32 effFlagsCanReplacing    = 1 << 4;
static constexpr VstInt32 effFlagsProgramChunks   = 1 << 5;
static constexpr VstInt32 kLookaheadSamples       = 64;
static constexpr float    kPi                     = 3.14159265358979323846f;

// -----------------------------------------------------------------------------
// 2. HARDWARE FTZ & BIT-EXACT IEEE-754 SANITIZER (CRASH-FREE IN-PROCESS GUARD)
// -----------------------------------------------------------------------------
static inline void enableHardwareFTZ() noexcept {
#if defined(__arm__) && defined(__VFP_FP__) && !defined(__SOFTFP__)
    uint32_t fpscr = 0;
    __asm__ __volatile__("vmrs %0, fpscr" : "=r"(fpscr));
    fpscr |= (1u << 24); // ARMv7 VFPv4 Flush-to-Zero
    __asm__ __volatile__("vmsr fpscr, %0" : : "r"(fpscr));
#elif defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
    fpcr |= (1ull << 24);
    __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr));
#endif
}

static inline float sanitize(float x) noexcept {
    uint32_t u = 0;
    std::memcpy(&u, &x, sizeof(uint32_t));
    const uint32_t expBits = u & 0x7F800000u;
    if (expBits == 0x7F800000u || expBits == 0u) return 0.0f;
    return x;
}

static inline float clampf(float v, float lo, float hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float dbToLin(float db) noexcept {
    return std::pow(10.0f, db * 0.05f);
}

// Rational Pade [3/2] saturator: zero transcendentals in inner sample loop
static inline float fastTanh(float x) noexcept {
    const float xc = clampf(x, -3.0f, 3.0f);
    const float x2 = xc * xc;
    return xc * (27.0f + x2) / (27.0f + 9.0f * x2);
}

// 4-point Hermite midpoint (t = 0.5) for inter-sample True-Peak detection
static inline float hermiteMidpoint(float xm1, float x0, float x1, float x2) noexcept {
    return 0.5625f * (x0 + x1) - 0.0625f * (xm1 + x2);
}

// -----------------------------------------------------------------------------
// 3. PARAMETER DEFINITIONS (32 Q-LINK PARAMETERS, STABLE INDEX LOCK)
// -----------------------------------------------------------------------------
enum ParamIndex : int {
    P_OUT_TRIM_DB = 0,   // Param 0: Host-safe linear output trim (nudged on MPC load)
    P_IN_DRIVE_DB,
    P_HPF_HZ,
    P_LPF_HZ,
    P_B0_INFRA_DB,       // 48.35 Hz  (0.50 * f0)
    P_B1_KICK_DB,        // 72.53 Hz  (0.75 * f0)
    P_B2_ROOT_DB,        // 96.70 Hz  (1.00 * f0)
    P_SUB_GUARD_ON,      // Composite <= +6.0 dB Sub-Shelf Headroom Law
    P_B3_CHEST_DB,       // 193.40 Hz (2.00 * f0)
    P_B4_MUD_DB,         // 290.10 Hz (3.00 * f0)
    P_B5_FORMANT_DB,     // 2707.60 Hz (28.00 * f0)
    P_B6_AIR_DB,         // 11604.00 Hz (120.00 * f0)
    P_NL_WARMTH,         // Semantic NL2DSP Warmth (-100%..+100%)
    P_NL_CRISP,          // Semantic NL2DSP Crispness (-100%..+100%)
    P_DEESS_THRESH_DB,   // 7252.50 Hz (75.00 * f0) Sibilance Threshold
    P_DEESS_DEPTH,       // 7252.50 Hz Dynamic Clamp Depth
    P_MB_LOW_COMP,       // < 193.40 Hz Band Compression
    P_MB_MID_COMP,       // 193.40 - 2707.60 Hz Band Compression
    P_MB_HIGH_COMP,      // > 2707.60 Hz Band Compression
    P_NY_GLUE_MIX,       // New York Parallel Crush Mix
    P_EXC_DRIVE_DB,      // 2x Oversampled Exciter Drive
    P_EXC_TUBE_TAPE,     // 0% Asymmetric Tube (Even) <-> 100% Symmetric Tape (Odd)
    P_EXC_FOCUS_HZ,      // Exciter High-Pass Focus (default 967.0 Hz = 10 * f0)
    P_EXC_MIX,           // Exciter Wet Mix
    P_MS_WIDTH,          // Mid/Side Stereo Width (0%..200%)
    P_MONO_MAKER_HZ,     // Side High-Pass Bass Mono-Maker (default 96.70 Hz)
    P_RIR_SIZE,          // SG-RIR FDN4 Studio Room Size
    P_RIR_MIX,           // SG-RIR Auralizer Wet Mix
    P_CALP_MODE,         // 0=-14 LUFS, 1=-8.5 LUFS, 2=-10.2 LUFS, 3=-23 LUFS
    P_LIM_PUSH_DB,       // Brickwall Limiter Push
    P_LIM_CEIL_DB,       // True-Peak Ceiling (-3.0..-0.1 dBFS)
    P_MASTER_BYPASS,     // Gain-Matched Master Bypass
    kNumParams = 32
};

struct ParamMeta {
    const char* name;    // <= 15 chars for VST2/MPC display clarity
    const char* unit;
    float minVal;
    float maxVal;
    float defVal;
    bool isStepped;
};

static const ParamMeta kParamMeta[kNumParams] = {
    {"Out Trim",      "dB",  -12.0f,    6.0f,     0.0f, false}, // 00
    {"In Drive",      "dB",  -12.0f,   12.0f,     0.0f, false}, // 01
    {"Surg HPF",      "Hz",   20.0f,  120.0f,    28.0f, false}, // 02
    {"Surg LPF",      "Hz", 12000.f, 22000.f, 20500.0f, false}, // 03
    {"B0 48.4Hz",     "dB",   -9.0f,    6.0f,     1.8f, false}, // 04
    {"B1 72.5Hz",     "dB",   -9.0f,    6.0f,     2.4f, false}, // 05
    {"B2 96.7Hz",     "dB",   -9.0f,    6.0f,     3.2f, false}, // 06
    {"Sub +6dB Law",  "",      0.0f,    1.0f,     1.0f, true }, // 07
    {"B3 193.4Hz",    "dB",   -9.0f,    6.0f,    -3.5f, false}, // 08
    {"B4 290.1Hz",    "dB",   -9.0f,    6.0f,    -4.0f, false}, // 09
    {"B5 2.71kHz",    "dB",   -9.0f,    6.0f,     2.5f, false}, // 10
    {"B6 11.6kHz",    "dB",   -9.0f,    6.0f,     2.0f, false}, // 11
    {"NL Warmth",     "%",  -100.0f,  100.0f,     0.0f, false}, // 12
    {"NL Crispness",  "%",  -100.0f,  100.0f,     0.0f, false}, // 13
    {"DeEss Thresh",  "dB",  -36.0f,    0.0f,   -18.0f, false}, // 14
    {"DeEss Clamp",   "%",     0.0f,  100.0f,    50.0f, false}, // 15
    {"Low Comp",      "%",     0.0f,  100.0f,    35.0f, false}, // 16
    {"Mid Comp",      "%",     0.0f,  100.0f,    30.0f, false}, // 17
    {"High Comp",     "%",     0.0f,  100.0f,    25.0f, false}, // 18
    {"NY Glue Mix",   "%",     0.0f,  100.0f,    20.0f, false}, // 19
    {"Excite Drive",  "dB",    0.0f,   18.0f,     3.5f, false}, // 20
    {"Tube-Tape",     "%",     0.0f,  100.0f,    45.0f, false}, // 21
    {"Excite Focus",  "Hz",  200.0f, 4000.0f,   967.0f, false}, // 22
    {"Excite Mix",    "%",     0.0f,  100.0f,    30.0f, false}, // 23
    {"M/S Width",     "%",     0.0f,  200.0f,   125.0f, false}, // 24
    {"Mono Maker",    "Hz",   40.0f,  300.0f,    96.7f, false}, // 25
    {"SG-RIR Size",   "%",    10.0f,  100.0f,    25.0f, false}, // 26
    {"SG-RIR Mix",    "%",     0.0f,   35.0f,     4.0f, false}, // 27
    {"CALP Target",   "",      0.0f,    3.0f,     0.0f, true }, // 28
    {"Limit Push",    "dB",    0.0f,   18.0f,     3.0f, false}, // 29
    {"TP Ceiling",    "dB",   -3.0f,   -0.1f,    -0.2f, false}, // 30
    {"Bypass",        "",      0.0f,    1.0f,     0.0f, true }  // 31
};

static inline float normToPhys(int idx, float norm) noexcept {
    const ParamMeta& m = kParamMeta[idx];
    const float v = m.minVal + clampf(norm, 0.0f, 1.0f) * (m.maxVal - m.minVal);
    return m.isStepped ? std::round(v) : v;
}

static inline float physToNorm(int idx, float phys) noexcept {
    const ParamMeta& m = kParamMeta[idx];
    return clampf((phys - m.minVal) / (m.maxVal - m.minVal), 0.0f, 1.0f);
}

// -----------------------------------------------------------------------------
// 4. CACHE-ALIGNED DSP PRIMITIVES (ZERO VIRTUAL DISPATCH, ZERO ALLOCATION)
// -----------------------------------------------------------------------------
struct StereoBiquad {
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float z1L = 0.0f, z2L = 0.0f, z1R = 0.0f, z2R = 0.0f;

    void reset() noexcept { z1L = z2L = z1R = z2R = 0.0f; }

    inline void processStereo(float& l, float& r) noexcept {
        const float outL = b0 * l + z1L;
        z1L = sanitize(b1 * l - a1 * outL + z2L);
        z2L = sanitize(b2 * l - a2 * outL);
        l = outL;

        const float outR = b0 * r + z1R;
        z1R = sanitize(b1 * r - a1 * outR + z2R);
        z2R = sanitize(b2 * r - a2 * outR);
        r = outR;
    }

    inline float processMonoL(float x) noexcept {
        const float out = b0 * x + z1L;
        z1L = sanitize(b1 * x - a1 * out + z2L);
        z2L = sanitize(b2 * x - a2 * out);
        return out;
    }

    inline float processMonoR(float x) noexcept {
        const float out = b0 * x + z1R;
        z1R = sanitize(b1 * x - a1 * out + z2R);
        z2R = sanitize(b2 * x - a2 * out);
        return out;
    }

    void setPeak(float fs, float fc, float q, float gainDb) noexcept {
        fc = clampf(fc, 15.0f, 0.475f * fs);
        q  = clampf(q, 0.15f, 12.0f);
        const float A     = std::pow(10.0f, gainDb / 40.0f);
        const float w0    = 2.0f * kPi * fc / fs;
        const float cosw  = std::cos(w0);
        const float alpha = std::sin(w0) / (2.0f * q);
        const float a0    = 1.0f + alpha / A;
        const float invA0 = 1.0f / a0;
        b0 = (1.0f + alpha * A) * invA0;
        b1 = (-2.0f * cosw)     * invA0;
        b2 = (1.0f - alpha * A) * invA0;
        a1 = b1;
        a2 = (1.0f - alpha / A) * invA0;
    }

    void setHighShelf(float fs, float fc, float q, float gainDb) noexcept {
        fc = clampf(fc, 100.0f, 0.475f * fs);
        q  = clampf(q, 0.2f, 4.0f);
        const float A     = std::pow(10.0f, gainDb / 40.0f);
        const float w0    = 2.0f * kPi * fc / fs;
        const float cosw  = std::cos(w0);
        const float alpha = std::sin(w0) / (2.0f * q);
        const float sqA   = 2.0f * std::sqrt(A) * alpha;
        const float invA0 = 1.0f / ((A + 1.0f) - (A - 1.0f) * cosw + sqA);
        b0 = (A * ((A + 1.0f) + (A - 1.0f) * cosw + sqA)) * invA0;
        b1 = (-2.0f * A * ((A - 1.0f) + (A + 1.0f) * cosw)) * invA0;
        b2 = (A * ((A + 1.0f) + (A - 1.0f) * cosw - sqA)) * invA0;
        a1 = (2.0f * ((A - 1.0f) - (A + 1.0f) * cosw)) * invA0;
        a2 = ((A + 1.0f) - (A - 1.0f) * cosw - sqA) * invA0;
    }

    void setHPF(float fs, float fc, float q = 0.70710678f) noexcept {
        fc = clampf(fc, 15.0f, 0.475f * fs);
        const float w0    = 2.0f * kPi * fc / fs;
        const float cosw  = std::cos(w0);
        const float alpha = std::sin(w0) / (2.0f * q);
        const float invA0 = 1.0f / (1.0f + alpha);
        b0 =  (1.0f + cosw) * 0.5f * invA0;
        b1 = -(1.0f + cosw) * invA0;
        b2 = b0;
        a1 = (-2.0f * cosw) * invA0;
        a2 = (1.0f - alpha) * invA0;
    }

    void setLPF(float fs, float fc, float q = 0.70710678f) noexcept {
        fc = clampf(fc, 40.0f, 0.475f * fs);
        const float w0    = 2.0f * kPi * fc / fs;
        const float cosw  = std::cos(w0);
        const float alpha = std::sin(w0) / (2.0f * q);
        const float invA0 = 1.0f / (1.0f + alpha);
        b0 = (1.0f - cosw) * 0.5f * invA0;
        b1 = (1.0f - cosw) * invA0;
        b2 = b0;
        a1 = (-2.0f * cosw) * invA0;
        a2 = (1.0f - alpha) * invA0;
    }

    void setBandPass(float fs, float fc, float q) noexcept {
        fc = clampf(fc, 80.0f, 0.475f * fs);
        const float w0    = 2.0f * kPi * fc / fs;
        const float cosw  = std::cos(w0);
        const float alpha = std::sin(w0) / (2.0f * q);
        const float invA0 = 1.0f / (1.0f + alpha);
        b0 =  alpha * invA0;
        b1 =  0.0f;
        b2 = -alpha * invA0;
        a1 = (-2.0f * cosw) * invA0;
        a2 = (1.0f - alpha) * invA0;
    }
};

// Linkwitz-Riley LR2 (Q = 0.5, k = 2.0) Trapezoidal SVF + 1st-Order Allpass
// Guarantees 0.000 dB flat magnitude sum across Low + Mid + High bands
struct LR2Split {
    float g = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    float ic1eqL = 0.0f, ic2eqL = 0.0f, ic1eqR = 0.0f, ic2eqR = 0.0f;

    void reset() noexcept { ic1eqL = ic2eqL = ic1eqR = ic2eqR = 0.0f; }

    void setFreq(float fs, float fc) noexcept {
        fc = clampf(fc, 20.0f, 0.45f * fs);
        g  = std::tan(kPi * fc / fs);
        a1 = 1.0f / (1.0f + g * (g + 2.0f)); // k = 2.0 (critically damped LR2)
        a2 = g * a1;
        a3 = g * a2;
    }

    inline void split(float inL, float inR, float& lpL, float& lpR, float& hpInvL, float& hpInvR) noexcept {
        // Left
        const float v3L = inL - ic2eqL;
        const float v1L = a1 * ic1eqL + a2 * v3L;
        const float v2L = ic2eqL + a2 * ic1eqL + a3 * v3L;
        ic1eqL = sanitize(2.0f * v1L - ic1eqL);
        ic2eqL = sanitize(2.0f * v2L - ic2eqL);
        lpL    = v2L;
        hpInvL = -(inL - 2.0f * v1L - v2L); // Inverted HP: lpL + hpInvL == 1st-order Allpass

        // Right
        const float v3R = inR - ic2eqR;
        const float v1R = a1 * ic1eqR + a2 * v3R;
        const float v2R = ic2eqR + a2 * ic1eqR + a3 * v3R;
        ic1eqR = sanitize(2.0f * v1R - ic1eqR);
        ic2eqR = sanitize(2.0f * v2R - ic2eqR);
        lpR    = v2R;
        hpInvR = -(inR - 2.0f * v1R - v2R);
    }
};

struct Allpass1 {
    float c = 0.0f, zL = 0.0f, zR = 0.0f;
    void reset() noexcept { zL = zR = 0.0f; }
    void setFreq(float fs, float fc) noexcept {
        const float g = std::tan(kPi * clampf(fc, 20.0f, 0.45f * fs) / fs);
        c = (1.0f - g) / (1.0f + g); // Matches (1 - s)/(1 + s) bilinear transform
    }
    inline void process(float& l, float& r) noexcept {
        const float yL = -c * l + zL;
        zL = sanitize(l + c * yL);
        l  = yL;
        const float yR = -c * r + zR;
        zR = sanitize(r + c * yR);
        r  = yR;
    }
};

// Binary State Chunk (No JSON parsing at audio/state runtime)
struct BinaryPresetChunk {
    uint32_t magic;          // 'AC96' (0x41433936)
    uint32_t version;        // 330
    int32_t  programIndex;
    float    normParams[kNumParams];
    uint32_t checksum;
};

struct FactoryPreset {
    char  name[24];
    float phys[kNumParams];
};

static const FactoryPreset kFactoryPresets[4] = {
    { "Stream Master -14LUFS",
      { 0.0f, 0.0f, 28.0f, 20500.f, 1.8f, 2.4f, 3.2f, 1.0f, -3.5f, -4.0f, 2.5f, 2.0f,
        10.0f, 15.0f, -18.0f, 50.0f, 35.0f, 30.0f, 25.0f, 20.0f, 3.5f, 45.0f, 967.0f, 30.0f,
        125.0f, 96.7f, 25.0f, 4.0f, 0.0f, 3.0f, -0.2f, 0.0f } },
    { "Sov Nerdcore 144 -8.5",
      { 0.0f, 1.5f, 32.0f, 19500.f, 2.0f, 2.8f, 3.4f, 1.0f, -3.8f, -4.5f, 3.2f, 2.4f,
        15.0f, 30.0f, -20.0f, 62.0f, 55.0f, 42.0f, 35.0f, 32.0f, 6.0f, 65.0f, 967.0f, 38.0f,
        130.0f, 96.7f, 18.0f, 3.0f, 1.0f, 6.5f, -0.2f, 0.0f } },
    { "Quantum Funk 112 -10",
      { 0.0f, 0.5f, 30.0f, 20500.f, 1.6f, 2.6f, 3.0f, 1.0f, -3.2f, -3.8f, 2.2f, 2.2f,
        25.0f, 20.0f, -18.0f, 45.0f, 45.0f, 35.0f, 28.0f, 25.0f, 4.5f, 30.0f, 773.6f, 34.0f,
        125.0f, 96.7f, 28.0f, 5.5f, 2.0f, 4.5f, -0.2f, 0.0f } },
    { "Cinema Hybrid 96.7",
      { 0.0f, 0.0f, 24.0f, 21000.f, 2.4f, 2.0f, 3.2f, 1.0f, -3.0f, -3.5f, 1.8f, 2.6f,
        20.0f, 18.0f, -16.0f, 40.0f, 30.0f, 25.0f, 20.0f, 18.0f, 3.0f, 25.0f, 967.0f, 25.0f,
        140.0f, 96.7f, 48.0f, 8.5f, 0.0f, 3.5f, -0.2f, 0.0f } }
};

// -----------------------------------------------------------------------------
// 5. CONTIGUOUS PRE-ALLOCATED MASTERING ENGINE ARENA (alignas(64))
// -----------------------------------------------------------------------------
struct alignas(64) AlchemicMasteringArena {
    AEffect effect{};
    audioMasterCallback hostCallback = nullptr;

    float sampleRate = 44100.0f;
    int   currentProgram = 0;
    char  programNames[4][24]{};
    float normParams[kNumParams]{};
    bool  coeffsDirty = true;

    // Smoothed linear gains for zipper-free Q-Link turns
    float smoothInGain  = 1.0f;
    float smoothOutGain = 1.0f;

    // Stage 1 & 2: Surgical Butterworth + 7-Band 96.70 Hz Harmonic Grid
    StereoBiquad surgHPF{}, surgLPF{};
    StereoBiquad eqBands[7]{};

    // Stage 3: 7252.50 Hz (75 * f0) Sibilance Clamp
    StereoBiquad deEssBPF{};
    float deEssEnv = 0.0f;
    float deEssAtt = 0.0f, deEssRel = 0.0f;

    // Stage 4: LR2 3-Band Crossover + Band Envelopes + NY Parallel Bus
    LR2Split xoverLow{}, xoverHigh{};
    Allpass1 xoverLowAP{};
    float mbEnv[4] = {0.0f, 0.0f, 0.0f, 0.0f}; // Low, Mid, High, NY Crush
    float mbAtt[4]{}, mbRel[4]{};

    // Stage 5: 2x Oversampled Tube/Tape Exciter
    StereoBiquad excFocusHPF{};
    float excPrevL = 0.0f, excPrevR = 0.0f;
    float dcInL = 0.0f, dcOutL = 0.0f, dcInR = 0.0f, dcOutR = 0.0f;

    // Stage 6: M/S Bass Mono-Maker (Side Channel HPF)
    StereoBiquad sideMonoHPF{};

    // Stage 7: 4-Tap Householder FDN Studio Room Auralizer (32 KB static arena)
    static constexpr int kFdnMask = 2047;
    float fdnBuf[4][2048]{};
    float fdnLpState[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int   fdnWritePos = 0;
    int   fdnDelays[4] = {293, 431, 617, 853};

    // Stage 8: ITU-R BS.1770 K-Weighting + CALP + 64-Sample Hermite True-Peak Limiter
    StereoBiquad kWeightShelf{}, kWeightHPF{};
    float calpPowerEnv = 1e-4f;
    float calpGain     = 1.0f;

    static constexpr int kRingMask = 127;
    float limRingL[128]{};
    float limRingR[128]{};
    int   limWritePos = 0;
    float histL[3] = {0.0f, 0.0f, 0.0f};
    float histR[3] = {0.0f, 0.0f, 0.0f};
    float limGainEnv = 1.0f;
    float limFastRel = 0.995f, limSlowRel = 0.9995f;

    BinaryPresetChunk chunkCache{};

    void init(audioMasterCallback master) noexcept {
        enableHardwareFTZ();
        hostCallback = master;
        for (int p = 0; p < 4; ++p) {
            std::memcpy(programNames[p], kFactoryPresets[p].name, sizeof(programNames[p])); programNames[p][23] = '\0';
        }
        loadProgram(0);
        resetStates();
    }

    void loadProgram(int idx) noexcept {
        currentProgram = (idx < 0) ? 0 : (idx > 3 ? 3 : idx);
        for (int i = 0; i < kNumParams; ++i) {
            normParams[i] = physToNorm(i, kFactoryPresets[currentProgram].phys[i]);
        }
        coeffsDirty = true;
    }

    void resetStates() noexcept {
        surgHPF.reset();
        surgLPF.reset();
        for (auto& b : eqBands) b.reset();
        deEssBPF.reset();
        deEssEnv = 0.0f;
        xoverLow.reset();
        xoverHigh.reset();
        xoverLowAP.reset();
        for (int i = 0; i < 4; ++i) mbEnv[i] = 0.0f;
        excFocusHPF.reset();
        excPrevL = excPrevR = dcInL = dcOutL = dcInR = dcOutR = 0.0f;
        sideMonoHPF.reset();
        std::memset(fdnBuf, 0, sizeof(fdnBuf));
        for (int i = 0; i < 4; ++i) fdnLpState[i] = 0.0f;
        fdnWritePos = 0;
        kWeightShelf.reset();
        kWeightHPF.reset();
        calpPowerEnv = 1e-4f;
        calpGain = 1.0f;
        std::memset(limRingL, 0, sizeof(limRingL));
        std::memset(limRingR, 0, sizeof(limRingR));
        limWritePos = 0;
        for (int i = 0; i < 3; ++i) histL[i] = histR[i] = 0.0f;
        limGainEnv = 1.0f;
        coeffsDirty = true;
    }

    void updateCoefficients() noexcept {
        const float fs = clampf(sampleRate, 22050.0f, 192000.0f);

        // Surgical Filters
        surgHPF.setHPF(fs, normToPhys(P_HPF_HZ, normParams[P_HPF_HZ]), 0.70710678f);
        surgLPF.setLPF(fs, normToPhys(P_LPF_HZ, normParams[P_LPF_HZ]), 0.70710678f);

        // Semantic NL2DSP Macro Offsets
        const float warmth = normToPhys(P_NL_WARMTH, normParams[P_NL_WARMTH]) * 0.01f;
        const float crisp  = normToPhys(P_NL_CRISP,  normParams[P_NL_CRISP])  * 0.01f;

        float g0 = normToPhys(P_B0_INFRA_DB,   normParams[P_B0_INFRA_DB])   + warmth * 0.6f;
        float g1 = normToPhys(P_B1_KICK_DB,    normParams[P_B1_KICK_DB])    + warmth * 0.8f;
        float g2 = normToPhys(P_B2_ROOT_DB,    normParams[P_B2_ROOT_DB])    + warmth * 1.2f;
        float g3 = normToPhys(P_B3_CHEST_DB,   normParams[P_B3_CHEST_DB])   + warmth * 2.0f;
        float g4 = normToPhys(P_B4_MUD_DB,     normParams[P_B4_MUD_DB])     - crisp  * 0.8f;
        float g5 = normToPhys(P_B5_FORMANT_DB, normParams[P_B5_FORMANT_DB]) + crisp  * 1.4f - warmth * 0.8f;
        float g6 = normToPhys(P_B6_AIR_DB,     normParams[P_B6_AIR_DB])     + crisp  * 2.4f;

        // Composite Sub-Shelf Headroom Law (<= +6.0 dB peak sum across 48.35 - 96.70 Hz)
        if (normToPhys(P_SUB_GUARD_ON, normParams[P_SUB_GUARD_ON]) > 0.5f) {
            const float posSum = std::max(0.0f, g0) + std::max(0.0f, g1) + std::max(0.0f, g2);
            if (posSum > 6.0f) {
                const float scale = 6.0f / posSum;
                if (g0 > 0.0f) g0 *= scale;
                if (g1 > 0.0f) g1 *= scale;
                if (g2 > 0.0f) g2 *= scale;
            }
        }

        // Exact 96.70 Hz Harmonic Grid Allocations
        eqBands[0].setPeak(fs,      48.35f, 1.6f, g0); // B0_INFRA  (0.50 * f0)
        eqBands[1].setPeak(fs,      72.53f, 2.2f, g1); // B1_KICK   (0.75 * f0)
        eqBands[2].setPeak(fs,      96.70f, 2.0f, g2); // B2_ROOT   (1.00 * f0)
        eqBands[3].setPeak(fs,     193.40f, 1.6f, g3); // B3_CHEST  (2.00 * f0)
        eqBands[4].setPeak(fs,     290.10f, 2.4f, g4); // B4_MUD    (3.00 * f0)
        eqBands[5].setPeak(fs,    2707.60f, 1.2f, g5); // B5_F2     (28.0 * f0)
        eqBands[6].setHighShelf(fs, 11604.f, 0.9f, g6); // B6_AIR    (120  * f0)

        // 7252.50 Hz (75 * f0) De-Esser Bandpass & Ballistics
        deEssBPF.setBandPass(fs, 7252.50f, 3.0f);
        deEssAtt = std::exp(-1.0f / (0.0005f * fs));
        deEssRel = std::exp(-1.0f / (0.0350f * fs));

        // LR2 Allpass-Compensated 3-Band Crossover (193.40 Hz & 2707.60 Hz)
        xoverLow.setFreq(fs, 193.40f);
        xoverHigh.setFreq(fs, 2707.60f);
        xoverLowAP.setFreq(fs, 2707.60f);

        const float attMs[4] = {0.012f, 0.006f, 0.002f, 0.0015f};
        const float relMs[4] = {0.110f, 0.075f, 0.045f, 0.0650f};
        for (int i = 0; i < 4; ++i) {
            mbAtt[i] = std::exp(-1.0f / (attMs[i] * fs));
            mbRel[i] = std::exp(-1.0f / (relMs[i] * fs));
        }

        // Exciter Focus HPF & Side Bass Mono-Maker HPF
        excFocusHPF.setHPF(fs, normToPhys(P_EXC_FOCUS_HZ, normParams[P_EXC_FOCUS_HZ]), 0.7071f);
        sideMonoHPF.setHPF(fs, normToPhys(P_MONO_MAKER_HZ, normParams[P_MONO_MAKER_HZ]), 0.7071f);

        // SG-RIR 4-Tap Householder FDN Coprime Delays
        const float roomScale = (normToPhys(P_RIR_SIZE, normParams[P_RIR_SIZE]) * 0.01f) * (fs / 44100.0f);
        const int basePrimes[4] = {389, 577, 829, 1153};
        for (int i = 0; i < 4; ++i) {
            const int d = static_cast<int>(basePrimes[i] * (0.35f + 1.15f * roomScale));
            fdnDelays[i] = (d < 32) ? 32 : (d > 2000 ? 2000 : d);
        }

        // ITU-R BS.1770 K-Weighting Pre-Filter + Limiter Release Ballistics
        kWeightShelf.setHighShelf(fs, 1681.97f, 0.7071f, 4.0f);
        kWeightHPF.setHPF(fs, 38.13f, 0.5003f);
        limFastRel = std::exp(-1.0f / (0.025f * fs));
        limSlowRel = std::exp(-1.0f / (0.180f * fs));

        coeffsDirty = false;
    }

    void processBlock(float* const* inputs, float* const* outputs, VstInt32 frames, bool accumulate) noexcept {
        if (frames <= 0 || !inputs || !outputs || !inputs[0] || !outputs[0]) return;
        if (coeffsDirty) updateCoefficients();

        const float* inL  = inputs[0];
        const float* inR  = (effect.numInputs > 1 && inputs[1]) ? inputs[1] : inputs[0];
        float*       outL = outputs[0];
        float*       outR = (effect.numOutputs > 1 && outputs[1]) ? outputs[1] : outputs[0];

        const float targetInGain  = dbToLin(normToPhys(P_IN_DRIVE_DB, normParams[P_IN_DRIVE_DB]));
        const float targetOutGain = dbToLin(normToPhys(P_OUT_TRIM_DB, normParams[P_OUT_TRIM_DB]));
        const bool  bypassed      = normToPhys(P_MASTER_BYPASS, normParams[P_MASTER_BYPASS]) > 0.5f;

        // Block-rate precomputed constants (zero transcendentals in sample loop)
        const float deEssThresh = dbToLin(normToPhys(P_DEESS_THRESH_DB, normParams[P_DEESS_THRESH_DB]));
        const float deEssDepth  = normToPhys(P_DEESS_DEPTH, normParams[P_DEESS_DEPTH]) * 0.01f;

        const float mbAmt[3] = {
            normToPhys(P_MB_LOW_COMP,  normParams[P_MB_LOW_COMP])  * 0.01f,
            normToPhys(P_MB_MID_COMP,  normParams[P_MB_MID_COMP])  * 0.01f,
            normToPhys(P_MB_HIGH_COMP, normParams[P_MB_HIGH_COMP]) * 0.01f
        };
        const float mbThresh[3] = {
            dbToLin(-6.0f - 20.0f * mbAmt[0]),
            dbToLin(-6.0f - 20.0f * mbAmt[1]),
            dbToLin(-8.0f - 20.0f * mbAmt[2])
        };
        const float mbSlope[3] = { 0.65f * mbAmt[0], 0.60f * mbAmt[1], 0.55f * mbAmt[2] };
        const float mbMakeup[3] = {
            1.0f + 0.35f * mbAmt[0],
            1.0f + 0.30f * mbAmt[1],
            1.0f + 0.25f * mbAmt[2]
        };
        const float nyMix    = normToPhys(P_NY_GLUE_MIX, normParams[P_NY_GLUE_MIX]) * 0.01f;
        const float nyThresh = dbToLin(-22.0f);

        const float excDrive = dbToLin(normToPhys(P_EXC_DRIVE_DB, normParams[P_EXC_DRIVE_DB]));
        const float excTape  = normToPhys(P_EXC_TUBE_TAPE, normParams[P_EXC_TUBE_TAPE]) * 0.01f;
        const float excBias  = 0.22f * (1.0f - excTape); // Asymmetric triode even-harmonic bias
        const float excMix   = normToPhys(P_EXC_MIX, normParams[P_EXC_MIX]) * 0.01f;
        const float invExcNorm = 1.0f / std::max(0.25f, fastTanh(excDrive * 0.65f));

        const float msWidth = normToPhys(P_MS_WIDTH, normParams[P_MS_WIDTH]) * 0.01f;
        const float rirMix  = normToPhys(P_RIR_MIX,  normParams[P_RIR_MIX])  * 0.01f;
        const float rirFb   = 0.32f + 0.38f * (normToPhys(P_RIR_SIZE, normParams[P_RIR_SIZE]) * 0.01f);

        const int   calpMode = static_cast<int>(normToPhys(P_CALP_MODE, normParams[P_CALP_MODE]));
        const float calpTargetsLufs[4] = { -14.0f, -8.5f, -10.2f, -23.0f };
        const float calpTargetPower = std::pow(10.0f, (calpTargetsLufs[calpMode & 3] + 0.691f) * 0.1f);
        const float calpAlpha = 1.0f - std::exp(-1.0f / (0.400f * sampleRate));

        const float limPush    = dbToLin(normToPhys(P_LIM_PUSH_DB, normParams[P_LIM_PUSH_DB]));
        const float limCeiling = dbToLin(normToPhys(P_LIM_CEIL_DB, normParams[P_LIM_CEIL_DB]));
        const float smoothStep = 1.0f / static_cast<float>(std::max<VstInt32>(frames, 16));

        for (VstInt32 i = 0; i < frames; ++i) {
            smoothInGain  += smoothStep * (targetInGain  - smoothInGain);
            smoothOutGain += smoothStep * (targetOutGain - smoothOutGain);

            const float dryInL = sanitize(inL[i]);
            const float dryInR = sanitize(inR[i]);

            float l = dryInL * smoothInGain;
            float r = dryInR * smoothInGain;

            // Stage 1: Surgical Butterworth HPF & LPF
            surgHPF.processStereo(l, r);
            surgLPF.processStereo(l, r);

            // Stage 2: 96.70 Hz 7-Band Harmonic Parametric EQ Grid
            for (int b = 0; b < 7; ++b) {
                eqBands[b].processStereo(l, r);
            }

            // Stage 3: 7252.50 Hz (75 * f0) Phase-Coherent Dynamic Sibilance Clamp
            if (deEssDepth > 0.001f) {
                const float sibL = deEssBPF.processMonoL(l);
                const float sibR = deEssBPF.processMonoR(r);
                const float sibPeak = std::max(std::fabs(sibL), std::fabs(sibR));
                const float c = (sibPeak > deEssEnv) ? deEssAtt : deEssRel;
                deEssEnv = sanitize(c * deEssEnv + (1.0f - c) * sibPeak);
                if (deEssEnv > deEssThresh) {
                    const float atten = deEssDepth * (1.0f - (deEssThresh / (deEssEnv + 1e-9f)));
                    l -= atten * sibL;
                    r -= atten * sibR;
                }
            }

            // Stage 4: Allpass-Compensated LR2 3-Band Multiband Comp + NY Parallel Glue
            const float preCompL = l, preCompR = r;
            float lowL, lowR, hiRemL, hiRemR, midL, midR, highL, highR;
            xoverLow.split(l, r, lowL, lowR, hiRemL, hiRemR);
            xoverHigh.split(hiRemL, hiRemR, midL, midR, highL, highR);
            xoverLowAP.process(lowL, lowR);

            float* bL[3] = { &lowL, &midL, &highL };
            float* bR[3] = { &lowR, &midR, &highR };
            for (int b = 0; b < 3; ++b) {
                if (mbAmt[b] > 0.001f) {
                    const float pk = std::max(std::fabs(*bL[b]), std::fabs(*bR[b]));
                    const float c  = (pk > mbEnv[b]) ? mbAtt[b] : mbRel[b];
                    mbEnv[b] = sanitize(c * mbEnv[b] + (1.0f - c) * pk);
                    float g = 1.0f;
                    if (mbEnv[b] > mbThresh[b]) {
                        const float over = (mbThresh[b] + (mbEnv[b] - mbThresh[b]) * (1.0f - mbSlope[b])) / (mbEnv[b] + 1e-9f);
                        g = over;
                    }
                    g *= mbMakeup[b];
                    *bL[b] *= g;
                    *bR[b] *= g;
                }
            }
            l = lowL + midL + highL;
            r = lowR + midR + highR;

            if (nyMix > 0.001f) {
                const float nyPk = std::max(std::fabs(preCompL), std::fabs(preCompR));
                const float c = (nyPk > mbEnv[3]) ? mbAtt[3] : mbRel[3];
                mbEnv[3] = sanitize(c * mbEnv[3] + (1.0f - c) * nyPk);
                float nyG = 1.8f;
                if (mbEnv[3] > nyThresh) {
                    nyG = 1.8f * ((nyThresh + (mbEnv[3] - nyThresh) * 0.125f) / (mbEnv[3] + 1e-9f));
                }
                l = l * (1.0f - 0.35f * nyMix) + (preCompL * nyG) * nyMix;
                r = r * (1.0f - 0.35f * nyMix) + (preCompR * nyG) * nyMix;
            }

            // Stage 5: 2x Oversampled Rational Pade Tube/Tape Harmonic Exciter
            if (excMix > 0.001f) {
                float hfL = l, hfR = r;
                excFocusHPF.processStereo(hfL, hfR);

                const float u0L = 0.5f * (excPrevL + hfL), u1L = hfL;
                const float u0R = 0.5f * (excPrevR + hfR), u1R = hfR;
                excPrevL = hfL;
                excPrevR = hfR;

                const float biasOut = fastTanh(excBias);
                const float s0L = (fastTanh(u0L * excDrive + excBias) - biasOut) * invExcNorm;
                const float s1L = (fastTanh(u1L * excDrive + excBias) - biasOut) * invExcNorm;
                const float s0R = (fastTanh(u0R * excDrive + excBias) - biasOut) * invExcNorm;
                const float s1R = (fastTanh(u1R * excDrive + excBias) - biasOut) * invExcNorm;

                const float rawExcL = 0.5f * (s0L + s1L);
                const float rawExcR = 0.5f * (s0R + s1R);

                // DC Blocker
                dcOutL = sanitize(rawExcL - dcInL + 0.9993f * dcOutL);
                dcInL  = rawExcL;
                dcOutR = sanitize(rawExcR - dcInR + 0.9993f * dcOutR);
                dcInR  = rawExcR;

                l += excMix * dcOutL;
                r += excMix * dcOutR;
            }

            // Stage 6: M/S Stereo Width Matrix + 96.70 Hz Side Bass Mono-Maker
            {
                const float mid  = 0.5f * (l + r);
                float       side = 0.5f * (l - r);
                side = sideMonoHPF.processMonoL(side) * msWidth;
                l = mid + side;
                r = mid - side;
            }

            // Stage 7: 4-Tap Householder FDN Studio Room Auralizer (SG-RIR)
            if (rirMix > 0.0005f) {
                float taps[4];
                for (int t = 0; t < 4; ++t) {
                    const int rIdx = (fdnWritePos - fdnDelays[t]) & kFdnMask;
                    fdnLpState[t]  = sanitize(0.65f * fdnBuf[t][rIdx] + 0.35f * fdnLpState[t]);
                    taps[t]        = fdnLpState[t];
                }
                // Householder reflection: H * x = x - 0.5 * sum(x)
                const float halfSum = 0.5f * (taps[0] + taps[1] + taps[2] + taps[3]);
                const float inExcite[4] = { l * 0.25f, r * 0.25f, (l - r) * 0.18f, (l + r) * 0.18f };
                for (int t = 0; t < 4; ++t) {
                    fdnBuf[t][fdnWritePos] = sanitize(inExcite[t] + rirFb * (taps[t] - halfSum));
                }
                fdnWritePos = (fdnWritePos + 1) & kFdnMask;

                const float wetL = taps[0] + taps[2];
                const float wetR = taps[1] - taps[3];
                l = l * (1.0f - 0.5f * rirMix) + wetL * rirMix;
                r = r * (1.0f - 0.5f * rirMix) + wetR * rirMix;
            }

            // Stage 8: Audiophile CALP K-Weighted Auto-Trim + 64-Sample Hermite True-Peak Limiter
            {
                float kwL = l, kwR = r;
                kWeightShelf.processStereo(kwL, kwR);
                kWeightHPF.processStereo(kwL, kwR);
                const float instPow = 0.5f * (kwL * kwL + kwR * kwR);
                if (instPow > 3.16e-5f) { // -45 dBFS silence gate
                    calpPowerEnv = sanitize(calpPowerEnv + calpAlpha * (instPow - calpPowerEnv));
                    const float desired = clampf(std::sqrt(calpTargetPower / (calpPowerEnv + 1e-7f)), 0.59f, 1.68f); // +-4.5 dB range
                    calpGain += 0.0002f * (desired - calpGain);
                }

                const float preLimL = l * calpGain * limPush;
                const float preLimR = r * calpGain * limPush;

                // 4-point Hermite midpoint inter-sample True-Peak estimation
                const float midTpL = std::fabs(hermiteMidpoint(histL[0], histL[1], histL[2], preLimL));
                const float midTpR = std::fabs(hermiteMidpoint(histR[0], histR[1], histR[2], preLimR));
                histL[0] = histL[1]; histL[1] = histL[2]; histL[2] = preLimL;
                histR[0] = histR[1]; histR[1] = histR[2]; histR[2] = preLimR;

                const float truePeak = std::max(std::max(std::fabs(preLimL), std::fabs(preLimR)),
                                                std::max(midTpL, midTpR));

                limRingL[limWritePos] = bypassed ? dryInL : preLimL;
                limRingR[limWritePos] = bypassed ? dryInR : preLimR;
                const int readPos = (limWritePos - kLookaheadSamples) & kRingMask;
                limWritePos = (limWritePos + 1) & kRingMask;

                const float neededGain = (truePeak > limCeiling) ? (limCeiling / (truePeak + 1e-9f)) : 1.0f;
                if (neededGain < limGainEnv) {
                    // Lookahead smooth attack ramp over 64 samples
                    limGainEnv += (neededGain - limGainEnv) * (1.0f / 16.0f);
                    if (neededGain < limGainEnv * 0.85f) limGainEnv = neededGain;
                } else {
                    const float rel = (limGainEnv < 0.7f) ? limFastRel : limSlowRel;
                    limGainEnv = rel * limGainEnv + (1.0f - rel) * 1.0f;
                }

                float finalL = limRingL[readPos];
                float finalR = limRingR[readPos];
                if (!bypassed) {
                    finalL = clampf(finalL * limGainEnv, -limCeiling, limCeiling) * smoothOutGain;
                    finalR = clampf(finalR * limGainEnv, -limCeiling, limCeiling) * smoothOutGain;
                } else {
                    finalL *= smoothOutGain;
                    finalR *= smoothOutGain;
                }

                if (accumulate) {
                    outL[i] += finalL;
                    outR[i] += finalR;
                } else {
                    outL[i] = finalL;
                    outR[i] = finalR;
                }
            }
        }
    }
};

// -----------------------------------------------------------------------------
// 6. VST 2.4 C CALLBACK BRIDGE & CHUNK SERIALIZATION
// -----------------------------------------------------------------------------
static uint32_t computeCRC32(const uint8_t* data, size_t len) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (-(crc & 1u)));
        }
    }
    return ~crc;
}

static VstIntPtr vstDispatcher(AEffect* e, VstInt32 opcode, VstInt32 index,
                               VstIntPtr value, void* ptr, float opt) {
    auto* arena = static_cast<AlchemicMasteringArena*>(e ? e->object : nullptr);
    if (!arena) return 0;

    switch (opcode) {
        case effOpen:
            enableHardwareFTZ();
            return 0;
        case effClose:
            delete arena;
            return 0;
        case effSetProgram:
            arena->loadProgram(static_cast<int>(value));
            return 0;
        case effGetProgram:
            return arena->currentProgram;
        case effSetProgramName:
            if (ptr) {
                std::snprintf(arena->programNames[arena->currentProgram], 24, "%s", static_cast<const char*>(ptr));
            }
            return 0;
        case effGetProgramName:
            if (ptr) {
                std::snprintf(static_cast<char*>(ptr), 24, "%s", arena->programNames[arena->currentProgram]);
            }
            return 0;
        case effGetProgramNameIndexed:
            if (ptr && index >= 0 && index < 4) {
                std::snprintf(static_cast<char*>(ptr), 24, "%s", arena->programNames[index]);
                return 1;
            }
            return 0;
        case effGetParamName:
            if (ptr && index >= 0 && index < kNumParams) {
                std::snprintf(static_cast<char*>(ptr), 16, "%s", kParamMeta[index].name);
            }
            return 0;
        case effGetParamLabel:
            if (ptr && index >= 0 && index < kNumParams) {
                std::snprintf(static_cast<char*>(ptr), 8, "%s", kParamMeta[index].unit);
            }
            return 0;
        case effGetParamDisplay:
            if (ptr && index >= 0 && index < kNumParams) {
                const float phys = normToPhys(index, arena->normParams[index]);
                char* dst = static_cast<char*>(ptr);
                if (index == P_SUB_GUARD_ON || index == P_MASTER_BYPASS) {
                    std::snprintf(dst, 16, "%s", phys > 0.5f ? "ON" : "OFF");
                } else if (index == P_CALP_MODE) {
                    const char* modes[4] = {"-14 Stream", "-8.5 Sov144", "-10.2 QFunk", "-23 EBU"};
                    std::snprintf(dst, 16, "%s", modes[static_cast<int>(phys) & 3]);
                } else {
                    std::snprintf(dst, 16, "%.2f", phys);
                }
            }
            return 0;
        case effSetSampleRate:
            if (opt > 8000.0f) {
                arena->sampleRate  = opt;
                arena->coeffsDirty = true;
            }
            return 0;
        case effSetBlockSize:
            return 0;
        case effMainsChanged:
            if (value == 0) arena->resetStates();
            return 0;
        case effCanBeAutomated:
            return 1;
        case effGetChunk:
            if (ptr) {
                arena->chunkCache.magic        = 0x41433936u; // 'AC96'
                arena->chunkCache.version      = 330u;
                arena->chunkCache.programIndex = arena->currentProgram;
                std::memcpy(arena->chunkCache.normParams, arena->normParams, sizeof(arena->normParams));
                arena->chunkCache.checksum = computeCRC32(
                    reinterpret_cast<const uint8_t*>(&arena->chunkCache),
                    sizeof(BinaryPresetChunk) - sizeof(uint32_t));
                *static_cast<void**>(ptr) = &arena->chunkCache;
                return static_cast<VstIntPtr>(sizeof(BinaryPresetChunk));
            }
            return 0;
        case effSetChunk:
            if (ptr && value == static_cast<VstIntPtr>(sizeof(BinaryPresetChunk))) {
                BinaryPresetChunk incoming{};
                std::memcpy(&incoming, ptr, sizeof(BinaryPresetChunk));
                const uint32_t expected = computeCRC32(
                    reinterpret_cast<const uint8_t*>(&incoming),
                    sizeof(BinaryPresetChunk) - sizeof(uint32_t));
                if (incoming.magic == 0x41433936u && incoming.checksum == expected) {
                    arena->currentProgram = static_cast<int>(clampf(static_cast<float>(incoming.programIndex), 0.0f, 3.0f));
                    for (int i = 0; i < kNumParams; ++i) {
                        arena->normParams[i] = clampf(incoming.normParams[i], 0.0f, 1.0f);
                    }
                    arena->coeffsDirty = true;
                    return 1;
                }
            }
            return 0;
        case effGetEffectName:
            if (ptr) std::snprintf(static_cast<char*>(ptr), 32, "Alchemic Master 967");
            return 1;
        case effGetVendorString:
            if (ptr) std::snprintf(static_cast<char*>(ptr), 32, "Allcorn Systems");
            return 1;
        case effGetProductString:
            if (ptr) std::snprintf(static_cast<char*>(ptr), 32, "Alchemic Master 967");
            return 1;
        case effGetVendorVersion:
            return 3300;
        case effCanDo:
            return 0;
        case effGetTailSize:
            return 2048;
        case effGetVstVersion:
            return 2400;
        default:
            return 0;
    }
}

static void vstSetParameter(AEffect* e, VstInt32 index, float value) {
    auto* arena = static_cast<AlchemicMasteringArena*>(e ? e->object : nullptr);
    if (!arena || index < 0 || index >= kNumParams) return;
    const float clamped = clampf(value, 0.0f, 1.0f);
    if (std::fabs(arena->normParams[index] - clamped) > 1e-6f) {
        arena->normParams[index] = clamped;
        if (index != P_OUT_TRIM_DB) {
            arena->coeffsDirty = true;
        }
    }
}

static float vstGetParameter(AEffect* e, VstInt32 index) {
    auto* arena = static_cast<AlchemicMasteringArena*>(e ? e->object : nullptr);
    if (!arena || index < 0 || index >= kNumParams) return 0.0f;
    return arena->normParams[index];
}

static void vstProcessReplacing(AEffect* e, float** inputs, float** outputs, VstInt32 sampleFrames) {
    auto* arena = static_cast<AlchemicMasteringArena*>(e ? e->object : nullptr);
    if (arena) arena->processBlock(inputs, outputs, sampleFrames, false);
}

static void vstProcessAccumulating(AEffect* e, float** inputs, float** outputs, VstInt32 sampleFrames) {
    auto* arena = static_cast<AlchemicMasteringArena*>(e ? e->object : nullptr);
    if (arena) arena->processBlock(inputs, outputs, sampleFrames, true);
}

extern "C" {
__attribute__((visibility("default"))) AEffect* VSTPluginMain(audioMasterCallback audioMaster) {
    if (audioMaster) {
        audioMaster(nullptr, 1 /* audioMasterVersion */, 0, 0, nullptr, 0.0f);
    }
    auto* arena = new AlchemicMasteringArena();
    arena->init(audioMaster);

    AEffect& fx               = arena->effect;
    std::memset(&fx, 0, sizeof(AEffect));
    fx.magic                  = kEffectMagic;
    fx.dispatcher             = &vstDispatcher;
    fx.process                = &vstProcessAccumulating;
    fx.setParameter           = &vstSetParameter;
    fx.getParameter           = &vstGetParameter;
    fx.numPrograms            = 4;
    fx.numParams              = kNumParams;
    fx.numInputs              = 2;
    fx.numOutputs             = 2;
    fx.flags                  = effFlagsCanReplacing | effFlagsProgramChunks;
    fx.initialDelay           = kLookaheadSamples; // 64 frames PDC reported to MPC OS
    fx.ioRatio                = 1.0f;
    fx.object                 = arena;
    fx.uniqueID               = kPluginUniqueID;   // 'AM96'
    fx.version                = 3300;
    fx.processReplacing       = &vstProcessReplacing;
    fx.processDoubleReplacing = nullptr;
    return &fx;
}

// Legacy Linux VST2 symbol fallback for older OpenMPC 2.x loaders
__attribute__((visibility("default"))) AEffect* main_plugin(audioMasterCallback audioMaster) asm("main");
__attribute__((visibility("default"))) AEffect* main_plugin(audioMasterCallback audioMaster) {
    return VSTPluginMain(audioMaster);
}
}
