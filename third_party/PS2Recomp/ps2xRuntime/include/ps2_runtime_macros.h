#ifndef PS2_RUNTIME_MACROS_H
#define PS2_RUNTIME_MACROS_H
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <bit>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX intrinsics
#endif

#include "ps2_runtime.h"

static inline int32_t Ps2ExtractEpi32(__m128i v, int index)
{
    switch (index & 3)
    {
    case 0:
        return _mm_extract_epi32(v, 0);
    case 1:
        return _mm_extract_epi32(v, 1);
    case 2:
        return _mm_extract_epi32(v, 2);
    default:
        return _mm_extract_epi32(v, 3);
    }
}

static inline int64_t Ps2ExtractEpi64(__m128i v, int index)
{
    if ((index & 1) == 0)
    {
        return _mm_cvtsi128_si64(v);
    }
    else
    {
        return _mm_extract_epi64(v, 1);
    }
}

static inline uint32_t ps2_clz32(uint32_t x)
{
    return static_cast<uint32_t>(std::countl_zero(x));
}

static inline uint64_t Ps2HiLoToU64(uint64_t hi, uint64_t lo)
{
    return ((hi & 0xFFFFFFFFull) << 32) | (lo & 0xFFFFFFFFull);
}

static inline uint64_t Ps2SignExt32ToU64(uint32_t v)
{
    return (uint64_t)(int64_t)(int32_t)v;
}

// PLZCW: Count leading bits that match the sign bit, minus 1.
// For positive values: count leading zeros minus 1 (excludes sign bit).
// For negative values: count leading ones minus 1 (excludes sign bit).
// Special cases: 0x00000000 -> 31, 0xFFFFFFFF -> 31.
static inline uint32_t ps2_plzcw32(uint32_t x)
{
    if (x == 0 || x == 0xFFFFFFFF)
        return 31;
    if (x & 0x80000000u)
        x = ~x; // If sign bit set, invert to count leading ones as zeros
    return static_cast<uint32_t>(std::countl_zero(x)) - 1;
}

#define PS2_BLENDV_PS(a, b, mask) _mm_blendv_ps((a), (b), (mask))
#define PS2_MIN_EPI32(a, b) _mm_min_epi32((a), (b))
#define PS2_MAX_EPI32(a, b) _mm_max_epi32((a), (b))
#define PS2_SHUFFLE_EPI8(v, mask) _mm_shuffle_epi8((v), (mask))

#define PS2_EXTRACT_EPI32(v, i) Ps2ExtractEpi32((v), (i))
#define PS2_EXTRACT_EPI64(v, i) Ps2ExtractEpi64((v), (i))

#define PS2_EXTRACT_EPI32_0(v) Ps2ExtractEpi32((v), 0)
#define PS2_EXTRACT_EPI32_1(v) Ps2ExtractEpi32((v), 1)
#define PS2_EXTRACT_EPI32_2(v) Ps2ExtractEpi32((v), 2)
#define PS2_EXTRACT_EPI32_3(v) Ps2ExtractEpi32((v), 3)

#define PS2_EXTRACT_EPI64_0(v) Ps2ExtractEpi64((v), 0)
#define PS2_EXTRACT_EPI64_1(v) Ps2ExtractEpi64((v), 1)

// Basic MIPS arithmetic operations
#define ADD32(a, b) ((uint32_t)((a) + (b)))
#define ADD32_OV(rs, rt, result32, overflow)              \
    do                                                    \
    {                                                     \
        int32_t _a = (int32_t)(rs);                       \
        int32_t _b = (int32_t)(rt);                       \
        int32_t _r = _a + _b;                             \
        overflow = (((_a ^ _b) >= 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                          \
    } while (0);
#define SUB32(a, b) ((uint32_t)((a) - (b)))
#define SUB32_OV(rs, rt, result32, overflow)             \
    do                                                   \
    {                                                    \
        int32_t _a = (int32_t)(rs);                      \
        int32_t _b = (int32_t)(rt);                      \
        int32_t _r = _a - _b;                            \
        overflow = (((_a ^ _b) < 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                         \
    } while (0);
#define MUL32(a, b) ((uint32_t)((a) * (b)))
#define DIV32(a, b) ((uint32_t)((a) / (b)))
#define AND32(a, b) ((uint32_t)((a) & (b)))
#define OR32(a, b) ((uint32_t)((a) | (b)))
#define XOR32(a, b) ((uint32_t)((a) ^ (b)))
#define NOR32(a, b) ((uint32_t)(~((a) | (b))))
#define SLL32(a, b) ((uint32_t)((a) << (b)))
#define SRL32(a, b) ((uint32_t)((a) >> (b)))
#define SRA32(a, b) ((uint32_t)((int32_t)(a) >> (b)))
#define SLT32(a, b) ((uint32_t)((int32_t)(a) < (int32_t)(b) ? 1 : 0))
#define SLTU32(a, b) ((uint32_t)((a) < (b) ? 1 : 0))

// PS2-specific 128-bit MMI operations
#define PS2_PEXTLW(a, b) _mm_unpacklo_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUW(a, b) _mm_unpackhi_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLH(a, b) _mm_unpacklo_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUH(a, b) _mm_unpackhi_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLB(a, b) _mm_unpacklo_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUB(a, b) _mm_unpackhi_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PADDW(a, b) _mm_add_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSUBW(a, b) _mm_sub_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PMAXW(a, b) PS2_MAX_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PMINW(a, b) PS2_MIN_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PADDH(a, b) _mm_add_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PSUBH(a, b) _mm_sub_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMAXH(a, b) _mm_max_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMINH(a, b) _mm_min_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PADDB(a, b) _mm_add_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PSUBB(a, b) _mm_sub_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PAND(a, b) _mm_and_si128((__m128i)(a), (__m128i)(b))
#define PS2_POR(a, b) _mm_or_si128((__m128i)(a), (__m128i)(b))
#define PS2_PXOR(a, b) _mm_xor_si128((__m128i)(a), (__m128i)(b))
#define PS2_PNOR(a, b) _mm_xor_si128(_mm_or_si128((__m128i)(a), (__m128i)(b)), _mm_set1_epi32(0xFFFFFFFF))

// PS2 float semantics (EE FPU and VU0 macro mode). The PS2 format has no Inf, NaN or denormals:
//   - exponent 255 is an ordinary exponent, so 0x7F800000 is 2^128 and the largest value is 0x7FFFFFFF;
//   - exponent 0 is zero whatever the mantissa holds;
//   - a result of 2^129 or more saturates to +-0x7FFFFFFF, one below 2^-126 becomes +-0;
//   - x/0 gives +-0x7FFFFFFF.
// A host float cannot hold the exponent-255 values, so anything that touches them is computed in double.
// That path is rare and kept out of line; the inline part is the host operation and a range check.
// One case is left to the host: ADD.S/SUB.S/MUL.S and the vector operations do not look for an operand with
// exponent 0 and a non-zero mantissa, so it takes part with its tiny host value instead of as zero.
// Checked against the hardware results in ps2autotests (tests/cpu/ee_fpu).
#if defined(_MSC_VER)
#define PS2_FLOAT_NOINLINE __declspec(noinline)
#else
#define PS2_FLOAT_NOINLINE __attribute__((noinline))
#endif

constexpr uint32_t PS2_FLOAT_MAX_BITS = 0x7FFFFFFFu;
constexpr uint32_t PS2_FLOAT_EXP_MASK = 0x7F800000u;
constexpr uint32_t PS2_FLOAT_SIGN_MASK = 0x80000000u;

// True when a host float operation cannot be trusted with x: exponent 255, or exponent 0 with a mantissa.
inline bool ps2_fspecial(float x)
{
    const uint32_t t = std::bit_cast<uint32_t>(x) & 0x7FFFFFFFu;
    return t != 0u && (t - 0x00800000u) >= 0x7F000000u;
}

inline double ps2_to_double(float x)
{
    uint32_t b = std::bit_cast<uint32_t>(x);
    const uint32_t exponent = b & PS2_FLOAT_EXP_MASK;
    if (exponent == 0u)
        return static_cast<double>(std::bit_cast<float>(b & PS2_FLOAT_SIGN_MASK));
    if (exponent == PS2_FLOAT_EXP_MASK)
        return static_cast<double>(std::bit_cast<float>(b - 0x00800000u)) * 2.0;
    return static_cast<double>(x);
}

inline float ps2_from_double(double d)
{
    const double magnitude = std::fabs(d);
    const uint32_t sign = std::signbit(d) ? PS2_FLOAT_SIGN_MASK : 0u;
    if (magnitude >= 0x1p129)
        return std::bit_cast<float>(sign | PS2_FLOAT_MAX_BITS);
    if (magnitude < 0x1p-126)
        return std::bit_cast<float>(sign);
    if (magnitude >= 0x1p128)
    {
        // Convert one exponent lower, then put the exponent back as 255.
        const uint32_t b = std::bit_cast<uint32_t>(static_cast<float>(d * 0.5));
        if ((b & PS2_FLOAT_EXP_MASK) == PS2_FLOAT_EXP_MASK)
            return std::bit_cast<float>(sign | PS2_FLOAT_MAX_BITS);
        return std::bit_cast<float>(b + 0x00800000u);
    }
    // A value that rounds up to 2^128 comes out as the host's Inf pattern, which is 2^128 on the PS2.
    return static_cast<float>(d);
}

PS2_FLOAT_NOINLINE inline float ps2_fadd_slow(float a, float b)
{
    // Zero operands and results end up here too; the host result is right for them.
    const float r = a + b;
    if (!(ps2_fspecial(a) | ps2_fspecial(b) | ps2_fspecial(r)))
        return r;
    return ps2_from_double(ps2_to_double(a) + ps2_to_double(b));
}

PS2_FLOAT_NOINLINE inline float ps2_fsub_slow(float a, float b)
{
    // Zero operands and results end up here too; the host result is right for them.
    const float r = a - b;
    if (!(ps2_fspecial(a) | ps2_fspecial(b) | ps2_fspecial(r)))
        return r;
    return ps2_from_double(ps2_to_double(a) - ps2_to_double(b));
}

PS2_FLOAT_NOINLINE inline float ps2_fmul_slow(float a, float b)
{
    // Zero operands and results end up here too; the host result is right for them.
    const float r = a * b;
    if (!(ps2_fspecial(a) | ps2_fspecial(b) | ps2_fspecial(r)))
        return r;
    return ps2_from_double(ps2_to_double(a) * ps2_to_double(b));
}

// A zero divisor gives +-max with the sign of fs xor ft.
PS2_FLOAT_NOINLINE inline float ps2_fdiv_slow(float a, float b)
{
    const uint32_t ua = std::bit_cast<uint32_t>(a);
    const uint32_t ub = std::bit_cast<uint32_t>(b);
    if ((ub & PS2_FLOAT_EXP_MASK) == 0u)
        return std::bit_cast<float>(((ua ^ ub) & PS2_FLOAT_SIGN_MASK) | PS2_FLOAT_MAX_BITS);
    const float r = a / b;
    if (!(ps2_fspecial(a) | ps2_fspecial(b) | ps2_fspecial(r)))
        return r;
    return ps2_from_double(ps2_to_double(a) / ps2_to_double(b));
}

// sqrt(|ft|); the result is never negative, sqrt(-0) is +0.
PS2_FLOAT_NOINLINE inline float ps2_fsqrt_slow(float a)
{
    if ((std::bit_cast<uint32_t>(a) & PS2_FLOAT_EXP_MASK) == 0u)
        return 0.0f;
    return ps2_from_double(std::sqrt(std::fabs(ps2_to_double(a))));
}

// fs / sqrt(|ft|). The sign of ft is ignored everywhere, so a zero ft gives +-max with the sign of fs alone.
PS2_FLOAT_NOINLINE inline float ps2_frsqrt_slow(float a, float b)
{
    if ((std::bit_cast<uint32_t>(b) & PS2_FLOAT_EXP_MASK) == 0u)
        return std::bit_cast<float>((std::bit_cast<uint32_t>(a) & PS2_FLOAT_SIGN_MASK) | PS2_FLOAT_MAX_BITS);
    // The root is rounded to a float before the division, as on the hardware.
    const float root = ps2_from_double(std::sqrt(std::fabs(ps2_to_double(b))));
    return ps2_from_double(ps2_to_double(a) / static_cast<double>(root));
}

// True when a, b and the host result r are all normal numbers, so r is also the PS2 result.
inline bool ps2_fall_normal(float a, float b, float r)
{
    // Doubling drops the sign; adding one exponent step wraps exponent 255 round to 0 next to exponent 0.
    const uint32_t sa = std::bit_cast<uint32_t>(a) * 2u + 0x01000000u;
    const uint32_t sb = std::bit_cast<uint32_t>(b) * 2u + 0x01000000u;
    const uint32_t sr = std::bit_cast<uint32_t>(r) * 2u + 0x01000000u;
    uint32_t lowest = sa < sb ? sa : sb;
    lowest = lowest < sr ? lowest : sr;
    return lowest >= 0x02000000u;
}

// The same test on the result alone. An exponent-255 operand always leaves exponent 255 in the host result
// of an addition, subtraction or multiplication (Inf or NaN), so this finds those operands as well.
inline bool ps2_fnormal(float r)
{
    return (std::bit_cast<uint32_t>(r) * 2u + 0x01000000u) >= 0x02000000u;
}

inline float ps2_fadd(float a, float b)
{
    const float r = a + b;
    if (ps2_fnormal(r)) [[likely]]
        return r;
    return ps2_fadd_slow(a, b);
}

inline float ps2_fsub(float a, float b)
{
    const float r = a - b;
    if (ps2_fnormal(r)) [[likely]]
        return r;
    return ps2_fsub_slow(a, b);
}

inline float ps2_fmul(float a, float b)
{
    const float r = a * b;
    // [gta-recomp] an exact +-0 product is the PS2's too (a zero operand, or an underflow the PS2 flushes; inf / NaN
    // never give 0): no slow path for it - multiplying by 0 is common (vector components)
    if (ps2_fnormal(r) || r == 0.0f) [[likely]]
        return r;
    return ps2_fmul_slow(a, b);
}

inline float ps2_fdiv(float a, float b)
{
    const float r = a / b;
    if (ps2_fall_normal(a, b, r)) [[likely]]
        return r;
    return ps2_fdiv_slow(a, b);
}

inline float ps2_fsqrt(float a)
{
    const float r = std::sqrt(a);
    if (ps2_fall_normal(a, a, r)) [[likely]]
        return r;
    return ps2_fsqrt_slow(a);
}

inline float ps2_frsqrt(float a, float b)
{
    const float r = a / std::sqrt(b);
    if (ps2_fall_normal(a, b, r)) [[likely]]
        return r;
    return ps2_frsqrt_slow(a, b);
}

enum class Ps2VecOp
{
    Add,
    Sub,
    Mul
};

// Lane by lane through the scalar helpers; only reached when a result lane has exponent 255.
PS2_FLOAT_NOINLINE inline __m128 ps2_vslow(__m128 a, __m128 b, Ps2VecOp op)
{
    alignas(16) float la[4], lb[4], lr[4];
    _mm_store_ps(la, a);
    _mm_store_ps(lb, b);
    for (int i = 0; i < 4; ++i)
    {
        switch (op)
        {
        case Ps2VecOp::Add:
            lr[i] = ps2_fadd_slow(la[i], lb[i]);
            break;
        case Ps2VecOp::Sub:
            lr[i] = ps2_fsub_slow(la[i], lb[i]);
            break;
        default:
            lr[i] = ps2_fmul_slow(la[i], lb[i]);
            break;
        }
    }
    return _mm_load_ps(lr);
}

// r is the host result of a op b. As in ps2_fnormal, testing r alone finds every lane that needs the double
// path. Results with exponent 0 are flushed to +-0.
inline __m128 ps2_vfinish(__m128 a, __m128 b, __m128 r, Ps2VecOp op)
{
    const __m128i expMask = _mm_set1_epi32(0x7F800000);
    const __m128i rexp = _mm_and_si128(_mm_castps_si128(r), expMask);
    if (_mm_movemask_epi8(_mm_cmpeq_epi32(rexp, expMask)) != 0)
        return ps2_vslow(a, b, op);
    const __m128i flush = _mm_and_si128(_mm_cmpeq_epi32(rexp, _mm_setzero_si128()), _mm_set1_epi32(0x7FFFFFFF));
    return _mm_castsi128_ps(_mm_andnot_si128(flush, _mm_castps_si128(r)));
}

inline __m128 ps2_vadd(__m128 a, __m128 b)
{
    return ps2_vfinish(a, b, _mm_add_ps(a, b), Ps2VecOp::Add);
}

inline __m128 ps2_vsub(__m128 a, __m128 b)
{
    return ps2_vfinish(a, b, _mm_sub_ps(a, b), Ps2VecOp::Sub);
}

inline __m128 ps2_vmul(__m128 a, __m128 b)
{
    return ps2_vfinish(a, b, _mm_mul_ps(a, b), Ps2VecOp::Mul);
}

// PS2 VU (Vector Unit) operations
#define PS2_VADD(a, b) ps2_vadd((__m128)(a), (__m128)(b))
#define PS2_VSUB(a, b) ps2_vsub((__m128)(a), (__m128)(b))
#define PS2_VMUL(a, b) ps2_vmul((__m128)(a), (__m128)(b))
#define PS2_VDIV(a, b) _mm_div_ps((__m128)(a), (__m128)(b))
#define PS2_VMULQ(a, q) _mm_mul_ps((__m128)(a), _mm_set1_ps(q))
#define PS2_VBLEND(a, b, mask) PS2_BLENDV_PS((__m128)(a), (__m128)(b), (__m128)(mask))

// Memory access helpers - Hybrid Fast/Slow Path
// Fast path: Direct RDRAM access (masked).
// Slow path: Full runtime->Load/Store

static inline bool Ps2FastRangeIsContiguous(uint32_t offset, uint32_t bytes)
{
    return offset <= (PS2_RAM_SIZE - bytes);
}

static inline uint8_t Ps2FastRead8(const uint8_t *rdram, uint32_t addr)
{
    return rdram[addr & PS2_RAM_MASK];
}

static inline uint16_t Ps2FastRead16(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint16_t)))
    {
        uint8_t wrapped[sizeof(uint16_t)];
        for (uint32_t i = 0; i < sizeof(uint16_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint16_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint16_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline uint32_t Ps2FastRead32(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint32_t)))
    {
        uint8_t wrapped[sizeof(uint32_t)];
        for (uint32_t i = 0; i < sizeof(uint32_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint32_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint32_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline uint64_t Ps2FastRead64(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint64_t)))
    {
        uint8_t wrapped[sizeof(uint64_t)];
        for (uint32_t i = 0; i < sizeof(uint64_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint64_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint64_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline __m128i Ps2FastRead128(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(__m128i)))
    {
        alignas(16) uint8_t wrapped[sizeof(__m128i)];
        for (uint32_t i = 0; i < sizeof(__m128i); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        __m128i value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    __m128i value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static inline void Ps2FastWrite8(uint8_t *rdram, uint32_t addr, uint8_t value)
{
    rdram[addr & PS2_RAM_MASK] = value;
}

static inline void Ps2FastWrite16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint16_t)))
    {
        uint8_t wrapped[sizeof(uint16_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint16_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static inline void Ps2FastWrite32(uint8_t *rdram, uint32_t addr, uint32_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint32_t)))
    {
        uint8_t wrapped[sizeof(uint32_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint32_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static inline void Ps2FastWrite64(uint8_t *rdram, uint32_t addr, uint64_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint64_t)))
    {
        uint8_t wrapped[sizeof(uint64_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint64_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static inline void Ps2FastWrite128(uint8_t *rdram, uint32_t addr, __m128i value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(__m128i)))
    {
        alignas(16) uint8_t wrapped[sizeof(__m128i)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(__m128i); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

#define FAST_READ8(addr) Ps2FastRead8(rdram, (uint32_t)(addr))
#define FAST_READ16(addr) Ps2FastRead16(rdram, (uint32_t)(addr))
#define FAST_READ32(addr) Ps2FastRead32(rdram, (uint32_t)(addr))
#define FAST_READ64(addr) Ps2FastRead64(rdram, (uint32_t)(addr))
#define FAST_READ128(addr) Ps2FastRead128(rdram, (uint32_t)(addr))

#define FAST_WRITE8(addr, val) Ps2FastWrite8(rdram, (uint32_t)(addr), (uint8_t)(val))
#define FAST_WRITE16(addr, val) Ps2FastWrite16(rdram, (uint32_t)(addr), (uint16_t)(val))
#define FAST_WRITE32(addr, val) Ps2FastWrite32(rdram, (uint32_t)(addr), (uint32_t)(val))
#define FAST_WRITE64(addr, val) Ps2FastWrite64(rdram, (uint32_t)(addr), (uint64_t)(val))
#define FAST_WRITE128(addr, val) Ps2FastWrite128(rdram, (uint32_t)(addr), (val))

// [gta-recomp] Guest loads / stores. Main RAM below g_ps2FastReadLimit / g_ps2FastWriteLimit (ps2_runtime.h) is read
// and written in place with one compare; everything else - scratchpad, I/O, the top 16 bytes of RAM (wrap-around),
// mirrors, and every access while a debug watch is armed - goes through the out-of-line checked path below, which is
// what every access did before (trace hooks, then the runtime's Load / Store for special addresses).
//
// The checked path also stores the access's guest pc: the recompiler no longer stores ctx->pc before RAM / scratchpad
// accesses ("lean pc", ps2xRecomp pc_observation.h) but declares a constant ps2AccessPc next to each one. Code that
// has none (the runtime's own uses of READn / WRITEn) sees this one: ~0u, ctx->pc left as it is.
inline constexpr uint32_t ps2AccessPc = ~0u;

template <typename T>
[[gnu::noinline]] inline T ps2ReadChecked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint32_t pc)
{
    if (pc != ~0u)
        ctx->pc = pc;
    ps2TraceGuestRead(addr, sizeof(T), ctx);
    if (PS2Runtime::isSpecialAddress(addr))
    {
        if constexpr (sizeof(T) == 1)
            return runtime->Load8(rdram, ctx, addr);
        else if constexpr (sizeof(T) == 2)
            return runtime->Load16(rdram, ctx, addr);
        else if constexpr (sizeof(T) == 4)
            return runtime->Load32(rdram, ctx, addr);
        else if constexpr (sizeof(T) == 8)
            return runtime->Load64(rdram, ctx, addr);
        else
            return runtime->Load128(rdram, ctx, addr);
    }
    if constexpr (sizeof(T) == 1)
        return FAST_READ8(addr);
    else if constexpr (sizeof(T) == 2)
        return FAST_READ16(addr);
    else if constexpr (sizeof(T) == 4)
        return FAST_READ32(addr);
    else if constexpr (sizeof(T) == 8)
        return FAST_READ64(addr);
    else
        return FAST_READ128(addr);
}

template <typename T>
[[gnu::noinline]] inline void ps2WriteChecked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, T val, uint32_t pc)
{
    if (pc != ~0u)
        ctx->pc = pc;
    if (PS2Runtime::isSpecialAddress(addr))
    {
        if constexpr (sizeof(T) == 1)
            runtime->Store8(rdram, ctx, addr, val);
        else if constexpr (sizeof(T) == 2)
            runtime->Store16(rdram, ctx, addr, val);
        else if constexpr (sizeof(T) == 4)
            runtime->Store32(rdram, ctx, addr, val);
        else if constexpr (sizeof(T) == 8)
            runtime->Store64(rdram, ctx, addr, val);
        else
            runtime->Store128(rdram, ctx, addr, val);
        return;
    }
    if constexpr (sizeof(T) == 16)
    {
        ps2TraceGuestWrite(rdram, addr, 16u, static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(val)),
                           static_cast<uint64_t>(PS2_EXTRACT_EPI64_1(val)), "WRITE128", ctx);
        FAST_WRITE128(addr, val);
    }
    else
    {
        static constexpr const char *kOp[] = {"", "WRITE8", "WRITE16", "", "WRITE32", "", "", "", "WRITE64"};
        ps2TraceGuestWrite(rdram, addr, sizeof(T), static_cast<uint64_t>(val), 0u, kOp[sizeof(T)], ctx);
        if constexpr (sizeof(T) == 1)
            FAST_WRITE8(addr, val);
        else if constexpr (sizeof(T) == 2)
            FAST_WRITE16(addr, val);
        else if constexpr (sizeof(T) == 4)
            FAST_WRITE32(addr, val);
        else
            FAST_WRITE64(addr, val);
    }
}

template <typename T>
inline T ps2Read(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint32_t pc)
{
    if (addr < g_ps2FastReadLimit) [[likely]]
    {
        T value;
        std::memcpy(&value, rdram + addr, sizeof(T));
        return value;
    }
    return ps2ReadChecked<T>(rdram, ctx, runtime, addr, pc);
}

template <typename T>
inline void ps2Write(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, T val, uint32_t pc)
{
    if (addr < g_ps2FastWriteLimit) [[likely]]
        std::memcpy(rdram + addr, &val, sizeof(T));
    else
        ps2WriteChecked<T>(rdram, ctx, runtime, addr, val, pc);
}

#if PS2X_DIRECT_ARENA && !defined(_MSC_VER) || (PS2X_DIRECT_ARENA && defined(__clang__))
// [gta-recomp] Direct 4 GiB virtual arena: single unbranched x86-64 MOV (MMIO / mirrors / top-16B wrap /
// watchpoints trap to ps2_direct_arena's VEH/SIGSEGV handler; ps2pc$m maps fault RIP -> guest pc).
#ifdef __AVX__
#define PS2X_ASM_MOV128 "vmovdqu"
#else
#define PS2X_ASM_MOV128 "movdqu"
#endif

#if defined(_WIN32)
#define PS2X_PC_TABLE_ENTRY(pcSym) \
    ".pushsection ps2pc$m,\"dr\"\n" \
    ".p2align 3\n" \
    ".rva .Lps2_%=\n" \
    ".long %c[" #pcSym "]\n" \
    ".popsection\n"
#elif defined(__linux__)
#define PS2X_PC_TABLE_ENTRY(pcSym) \
    ".pushsection ps2pc,\"a\",@progbits\n" \
    ".p2align 3\n" \
    ".long .Lps2_%= - .\n" \
    ".long %c[" #pcSym "]\n" \
    ".popsection\n"
#else
#define PS2X_PC_TABLE_ENTRY(pcSym) ""
#endif

using ps2_u8_ua = uint8_t __attribute__((aligned(1), may_alias));
using ps2_u16_ua = uint16_t __attribute__((aligned(1), may_alias));
using ps2_u32_ua = uint32_t __attribute__((aligned(1), may_alias));
using ps2_u64_ua = uint64_t __attribute__((aligned(1), may_alias));
using ps2_m128_ua = __m128i __attribute__((aligned(1), may_alias));

template <typename T, uint32_t Pc = ~0u>
__attribute__((always_inline)) inline T ps2ReadDirect(uint8_t *rdram, uint32_t addr)
{
    // Collapse uncached/KSEG0/KSEG1 RDRAM mirrors (0x20/0x80/0xA0 -> 0x00) and Scratchpad (0x70/0xF0 -> 0x50)
    // with one AND while preserving I/O/GS/BIOS (0x10/0x90/0xB0 -> 0x10) so traps only fire on special spaces.
    uint8_t *ptr = rdram + static_cast<size_t>(addr & 0x5FFFFFFFu);
    if constexpr (sizeof(T) == 1)
    {
        uint32_t v;
        if constexpr (Pc == ~0u)
            asm("movzbl %[mem], %k[val]" : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u8_ua *>(ptr)));
        else
            asm(".Lps2_%=: movzbl %[mem], %k[val]\n" PS2X_PC_TABLE_ENTRY(pc)
                : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u8_ua *>(ptr)), [pc] "i"(Pc));
        return static_cast<T>(v);
    }
    else if constexpr (sizeof(T) == 2)
    {
        uint32_t v;
        if constexpr (Pc == ~0u)
            asm("movzwl %[mem], %k[val]" : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u16_ua *>(ptr)));
        else
            asm(".Lps2_%=: movzwl %[mem], %k[val]\n" PS2X_PC_TABLE_ENTRY(pc)
                : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u16_ua *>(ptr)), [pc] "i"(Pc));
        return static_cast<T>(v);
    }
    else if constexpr (sizeof(T) == 4)
    {
        uint32_t v;
        if constexpr (Pc == ~0u)
            asm("movl %[mem], %[val]" : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u32_ua *>(ptr)));
        else
            asm(".Lps2_%=: movl %[mem], %[val]\n" PS2X_PC_TABLE_ENTRY(pc)
                : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u32_ua *>(ptr)), [pc] "i"(Pc));
        return static_cast<T>(v);
    }
    else if constexpr (sizeof(T) == 8)
    {
        uint64_t v;
        if constexpr (Pc == ~0u)
            asm("movq %[mem], %[val]" : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u64_ua *>(ptr)));
        else
            asm(".Lps2_%=: movq %[mem], %[val]\n" PS2X_PC_TABLE_ENTRY(pc)
                : [val] "=r"(v) : [mem] "m"(*reinterpret_cast<const ps2_u64_ua *>(ptr)), [pc] "i"(Pc));
        return static_cast<T>(v);
    }
    else
    {
        __m128i v;
        if constexpr (Pc == ~0u)
            asm(PS2X_ASM_MOV128 " %[mem], %[val]" : [val] "=x"(v) : [mem] "m"(*reinterpret_cast<const ps2_m128_ua *>(ptr)));
        else
            asm(".Lps2_%=: " PS2X_ASM_MOV128 " %[mem], %[val]\n" PS2X_PC_TABLE_ENTRY(pc)
                : [val] "=x"(v) : [mem] "m"(*reinterpret_cast<const ps2_m128_ua *>(ptr)), [pc] "i"(Pc));
        return v;
    }
}

template <typename T, uint32_t Pc = ~0u>
__attribute__((always_inline)) inline void ps2WriteDirect(uint8_t *rdram, uint32_t addr, T val)
{
    uint8_t *ptr = rdram + static_cast<size_t>(addr & 0x5FFFFFFFu);
    if constexpr (sizeof(T) == 1)
    {
        const uint32_t v = static_cast<uint32_t>(val);
        if constexpr (Pc == ~0u)
            asm volatile("movb %b[val], %[mem]" : [mem] "=m"(*reinterpret_cast<ps2_u8_ua *>(ptr)) : [val] "r"(v));
        else
            asm volatile(".Lps2_%=: movb %b[val], %[mem]\n" PS2X_PC_TABLE_ENTRY(pc)
                         : [mem] "=m"(*reinterpret_cast<ps2_u8_ua *>(ptr)) : [val] "r"(v), [pc] "i"(Pc));
    }
    else if constexpr (sizeof(T) == 2)
    {
        const uint32_t v = static_cast<uint32_t>(val);
        if constexpr (Pc == ~0u)
            asm volatile("movw %w[val], %[mem]" : [mem] "=m"(*reinterpret_cast<ps2_u16_ua *>(ptr)) : [val] "r"(v));
        else
            asm volatile(".Lps2_%=: movw %w[val], %[mem]\n" PS2X_PC_TABLE_ENTRY(pc)
                         : [mem] "=m"(*reinterpret_cast<ps2_u16_ua *>(ptr)) : [val] "r"(v), [pc] "i"(Pc));
    }
    else if constexpr (sizeof(T) == 4)
    {
        if constexpr (Pc == ~0u)
            asm volatile("movl %[val], %[mem]" : [mem] "=m"(*reinterpret_cast<ps2_u32_ua *>(ptr)) : [val] "r"(val));
        else
            asm volatile(".Lps2_%=: movl %[val], %[mem]\n" PS2X_PC_TABLE_ENTRY(pc)
                         : [mem] "=m"(*reinterpret_cast<ps2_u32_ua *>(ptr)) : [val] "r"(val), [pc] "i"(Pc));
    }
    else if constexpr (sizeof(T) == 8)
    {
        if constexpr (Pc == ~0u)
            asm volatile("movq %[val], %[mem]" : [mem] "=m"(*reinterpret_cast<ps2_u64_ua *>(ptr)) : [val] "r"(val));
        else
            asm volatile(".Lps2_%=: movq %[val], %[mem]\n" PS2X_PC_TABLE_ENTRY(pc)
                         : [mem] "=m"(*reinterpret_cast<ps2_u64_ua *>(ptr)) : [val] "r"(val), [pc] "i"(Pc));
    }
    else
    {
        if constexpr (Pc == ~0u)
            asm volatile(PS2X_ASM_MOV128 " %[val], %[mem]" : [mem] "=m"(*reinterpret_cast<ps2_m128_ua *>(ptr)) : [val] "x"(val));
        else
            asm volatile(".Lps2_%=: " PS2X_ASM_MOV128 " %[val], %[mem]\n" PS2X_PC_TABLE_ENTRY(pc)
                         : [mem] "=m"(*reinterpret_cast<ps2_m128_ua *>(ptr)) : [val] "x"(val), [pc] "i"(Pc));
    }
}

#define READ8(addr) ps2ReadDirect<uint8_t, ps2AccessPc>(rdram, (uint32_t)(addr))
#define READ16(addr) ps2ReadDirect<uint16_t, ps2AccessPc>(rdram, (uint32_t)(addr))
#define READ32(addr) ps2ReadDirect<uint32_t, ps2AccessPc>(rdram, (uint32_t)(addr))
#define READ64(addr) ps2ReadDirect<uint64_t, ps2AccessPc>(rdram, (uint32_t)(addr))
#define READ128(addr) ps2ReadDirect<__m128i, ps2AccessPc>(rdram, (uint32_t)(addr))

#define WRITE8(addr, val) ps2WriteDirect<uint8_t, ps2AccessPc>(rdram, (uint32_t)(addr), (uint8_t)(val))
#define WRITE16(addr, val) ps2WriteDirect<uint16_t, ps2AccessPc>(rdram, (uint32_t)(addr), (uint16_t)(val))
#define WRITE32(addr, val) ps2WriteDirect<uint32_t, ps2AccessPc>(rdram, (uint32_t)(addr), (uint32_t)(val))
#define WRITE64(addr, val) ps2WriteDirect<uint64_t, ps2AccessPc>(rdram, (uint32_t)(addr), (uint64_t)(val))
#define WRITE128(addr, val) ps2WriteDirect<__m128i, ps2AccessPc>(rdram, (uint32_t)(addr), (val))
#else
#define READ8(addr) ps2Read<uint8_t>(rdram, ctx, runtime, (uint32_t)(addr), ps2AccessPc)
#define READ16(addr) ps2Read<uint16_t>(rdram, ctx, runtime, (uint32_t)(addr), ps2AccessPc)
#define READ32(addr) ps2Read<uint32_t>(rdram, ctx, runtime, (uint32_t)(addr), ps2AccessPc)
#define READ64(addr) ps2Read<uint64_t>(rdram, ctx, runtime, (uint32_t)(addr), ps2AccessPc)
#define READ128(addr) ps2Read<__m128i>(rdram, ctx, runtime, (uint32_t)(addr), ps2AccessPc)

#define WRITE8(addr, val) ps2Write<uint8_t>(rdram, ctx, runtime, (uint32_t)(addr), (uint8_t)(val), ps2AccessPc)
#define WRITE16(addr, val) ps2Write<uint16_t>(rdram, ctx, runtime, (uint32_t)(addr), (uint16_t)(val), ps2AccessPc)
#define WRITE32(addr, val) ps2Write<uint32_t>(rdram, ctx, runtime, (uint32_t)(addr), (uint32_t)(val), ps2AccessPc)
#define WRITE64(addr, val) ps2Write<uint64_t>(rdram, ctx, runtime, (uint32_t)(addr), (uint64_t)(val), ps2AccessPc)
#define WRITE128(addr, val) ps2Write<__m128i>(rdram, ctx, runtime, (uint32_t)(addr), (val), ps2AccessPc)
#endif

// Packed Compare Greater Than (PCGT)
#define PS2_PCGTW(a, b) _mm_cmpgt_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCGTH(a, b) _mm_cmpgt_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCGTB(a, b) _mm_cmpgt_epi8((__m128i)(a), (__m128i)(b))

// Packed Add with Signed Saturation Word (PADDSW)
inline __m128i ps2_paddsw(__m128i a, __m128i b)
{

    __m128i sum = _mm_add_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, sum),
                                     _mm_xor_si128(b, sum));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(sum, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, sum));
    #endif
}
#define PS2_PADDSW(a, b) ps2_paddsw((__m128i)(a), (__m128i)(b))

// Packed Subtract with Signed Saturation Word (PSUBSW)
inline __m128i ps2_psubsw(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, b),
                                     _mm_xor_si128(a, diff));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(diff, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, diff));
    #endif

}
#define PS2_PSUBSW(a, b) ps2_psubsw((__m128i)(a), (__m128i)(b))

// Packed Compare Equal (PCEQ)
#define PS2_PCEQW(a, b) _mm_cmpeq_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCEQH(a, b) _mm_cmpeq_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCEQB(a, b) _mm_cmpeq_epi8((__m128i)(a), (__m128i)(b))

// Packed Absolute (PABS)
// [gta-recomp] PABSW / PABSH saturate: |0x80000000| is 0x7FFFFFFF and |0x8000| is 0x7FFF on the EE (the SSE abs leaves
// them negative). The translator passes rt, the operand; rs is 0 in the encoding (GitHub issue 80).
#define PS2_PABSW(a) _mm_min_epu32(_mm_abs_epi32((__m128i)(a)), _mm_set1_epi32(0x7FFFFFFF))
#define PS2_PABSH(a) _mm_min_epu16(_mm_abs_epi16((__m128i)(a)), _mm_set1_epi16(0x7FFF))
// [gta-recomp] PADDUH / PSUBUH: unsigned halfwords that saturate at 0xFFFF / 0 (GitHub issue 80)
#define PS2_PADDUH(a, b) _mm_adds_epu16((__m128i)(a), (__m128i)(b))
#define PS2_PSUBUH(a, b) _mm_subs_epu16((__m128i)(a), (__m128i)(b))
#define PS2_PABSB(a) _mm_abs_epi8((__m128i)(a))

// Packed Pack (PPAC) - Packs larger elements into smaller ones
inline __m128i ps2_paddu32(__m128i a, __m128i b)
{
    __m128i sum = _mm_add_epi32(a, b);
    __m128i overflow = _mm_cmpgt_epi32(_mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)),
                                       _mm_xor_si128(sum, _mm_set1_epi32(INT32_MIN)));
    return _mm_or_si128(sum, overflow); // overflow lanes become all-1s
}
inline __m128i ps2_psubu32(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Underflow if a < b (unsigned). Clamp to 0.
    __m128i underflow = _mm_cmpgt_epi32(_mm_xor_si128(b, _mm_set1_epi32(INT32_MIN)),
                                        _mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)));
    return _mm_andnot_si128(underflow, diff); // underflow lanes become 0
}

inline __m128i ps2_ppacw(__m128i rs, __m128i rt)
{
    // rs = [rs3 rs2 rs1 rs0], rt = [rt3 rt2 rt1 rt0]
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(rt), _mm_castsi128_ps(rs), _MM_SHUFFLE(2, 0, 2, 0)));
}
#define PS2_PPACW(a, b) ps2_ppacw((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppach(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 1, 4, 5, 8, 9, 12, 13,  // from rt: halfwords 0,2,4,6
        0, 1, 4, 5, 8, 9, 12, 13); // from rs: halfwords 0,2,4,6
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACH(a, b) ps2_ppach((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppacb(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 2, 4, 6, 8, 10, 12, 14,  // from rt: bytes 0,2,4,6,8,10,12,14
        0, 2, 4, 6, 8, 10, 12, 14); // from rs
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACB(a, b) ps2_ppacb((__m128i)(a), (__m128i)(b))

// Packed Interleave (PINT)
#define PS2_PINTH(a, b) _mm_unpacklo_epi16(_mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)))
#define PS2_PINTEH(a, b) _mm_unpackhi_epi16(_mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)))

// Packed Multiply-Add (PMADD)
#define PS2_PMADDW(a, b) _mm_add_epi32(_mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(1, 0, 3, 2)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(1, 0, 3, 2))), _mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0))))

// Packed Variable Shifts
// [gta-recomp] PSLLVW / PSRLVW / PSRAVW rd, rt, rs: words 0 and 2 of rt (the value) shifted by the low 5 bits of
// words 0 and 2 of rs, each 32-bit result sign-extended into its doubleword (words 1 and 3 are not shifted lanes of
// their own). Upstream shifted rs by rt in four independent words (GitHub issue 80). Arguments: (value rt, amount rs).
#define PS2_PSLLVW(rt, rs) ps2_pshiftvw<0>((__m128i)(rt), (__m128i)(rs))
#define PS2_PSRLVW(rt, rs) ps2_pshiftvw<1>((__m128i)(rt), (__m128i)(rs))
#define PS2_PSRAVW(rt, rs) ps2_pshiftvw<2>((__m128i)(rt), (__m128i)(rs))

template <int Kind> // 0 left logical, 1 right logical, 2 right arithmetic
inline __m128i ps2_pshiftvw(__m128i rt, __m128i rs)
{
    uint32_t value[4], amount[4];
    std::memcpy(value, &rt, sizeof(value));
    std::memcpy(amount, &rs, sizeof(amount));
    int64_t out[2];
    for (int i = 0; i < 2; i++)
    {
        const uint32_t v = value[i * 2];
        const uint32_t n = amount[i * 2] & 0x1Fu;
        uint32_t r;
        if constexpr (Kind == 0)
            r = v << n;
        else if constexpr (Kind == 1)
            r = v >> n;
        else
            r = static_cast<uint32_t>(static_cast<int32_t>(v) >> n);
        out[i] = static_cast<int64_t>(static_cast<int32_t>(r));
    }
    return _mm_set_epi64x(out[1], out[0]);
}

// PMFHL function implementations
inline __m128i ps2_u64_to_epi64_pair(uint64_t value)
{
    return _mm_set1_epi64x(static_cast<long long>(value));
}

#define PS2_PMFHL_LW(hi, lo) _mm_unpacklo_epi64(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_UW(hi, lo) _mm_unpackhi_epi64(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_SLW(hi, lo) _mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_LH(hi, lo) _mm_shuffle_epi32(_mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi)), _MM_SHUFFLE(3, 1, 2, 0))
#define PS2_PMFHL_SH(hi, lo) _mm_shufflehi_epi16(_mm_shufflelo_epi16(_mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi)), _MM_SHUFFLE(3, 1, 2, 0)), _MM_SHUFFLE(3, 1, 2, 0))

// FPU (COP1) operations
#define FPU_SET_ACC(ctx, res) (ctx->f_acc = res)
#define FPU_ADD_S(a, b) ps2_fadd((float)(a), (float)(b))
#define FPU_SUB_S(a, b) ps2_fsub((float)(a), (float)(b))
#define FPU_MUL_S(a, b) ps2_fmul((float)(a), (float)(b))
#define FPU_DIV_S(a, b) ps2_fdiv((float)(a), (float)(b))
#define FPU_RSQRT_S(a, b) ps2_frsqrt((float)(a), (float)(b))
#define FPU_SQRT_S(a) ps2_fsqrt((float)(a))
#define FPU_ABS_S(a) fabsf((float)(a))
#define FPU_MOV_S(a) ((float)(a))
#define FPU_NEG_S(a) (-(float)(a))
#define FPU_ROUND_L_S(a) ((int64_t)roundf((float)(a)))
#define FPU_TRUNC_L_S(a) ((int64_t)(float)(a))
#define FPU_CEIL_L_S(a) ((int64_t)ceilf((float)(a)))
#define FPU_FLOOR_L_S(a) ((int64_t)floorf((float)(a)))
#define FPU_ROUND_W_S(a) ((int32_t)nearbyintf((float)(a)))
#define FPU_TRUNC_W_S(a) ((int32_t)(float)(a))
#define FPU_CEIL_W_S(a) ((int32_t)ceilf((float)(a)))
#define FPU_FLOOR_W_S(a) ((int32_t)floorf((float)(a)))
// [gta-recomp] CVT.S.W rounds toward zero like the EE (upstream 4a2fad2, checked there against ps2autotests): an integer
// with more than 24 significant bits loses its low bits instead of rounding to the nearest float. The game's random
// numbers are 31-bit integers scaled to 0..1: rounded to nearest, the largest ones came out as exactly 1.
inline float ps2_cvt_s_w(int32_t value)
{
    if (static_cast<uint32_t>(value) + 0x01000000u <= 0x02000000u) [[likely]] // exact below 2^24 in magnitude
        return static_cast<float>(value);
    uint32_t magnitude = value < 0 ? 0u - static_cast<uint32_t>(value) : static_cast<uint32_t>(value);
    const int dropped = std::bit_width(magnitude) - 24;
    magnitude &= ~((1u << dropped) - 1u);
    const float truncated = static_cast<float>(magnitude);
    return value < 0 ? -truncated : truncated;
}
#define FPU_CVT_S_W(a) ps2_cvt_s_w((int32_t)(a))
#define FPU_CVT_S_L(a) ((float)(int64_t)(a))
// [gta-recomp] The EE FPU's CVT.W.S always truncates (rounds toward zero) and saturates: it has no rounding-mode
// control and no NaN / infinity (exponent 255 is just a large number). nearbyintf rounded to nearest, so every
// float -> int conversion in the game could come out one higher - VCS picked the wrong world-streaming cell
// (hex grid) at places, loading another cell's geometry and collision: the player fell through the world there.
static inline int32_t ps2FpuCvtWS(float f)
{
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent >= 158u) // |f| >= 2^31 (and exponent 255): saturate by sign
        return (bits & 0x80000000u) ? INT32_MIN : INT32_MAX;
    return static_cast<int32_t>(f); // C++ float -> int truncates toward zero
}
#define FPU_CVT_W_S(a) (ps2FpuCvtWS((float)(a)))
// [gta-recomp] R5900 COP1 (FPU) comparisons treat exponent 255 as an ordinary finite float (up to +-0x7FFFFFFF)
// and flush exponent 0 (any mantissa) to +-0 (+0 == -0); unordered never occurs. Without this, saturated 0/0 or
// overflow results (0x7FFFFFFF) look like host NaN, turning e.g. C.LT.S 1.0, +MAX false in CCollision::TestLineSphere
// (#103: Hunter's rockets self-detonate at spawn). PS2X_EE_FCMP=0 restores host IEEE comparisons on the slow path.
PS2_FLOAT_NOINLINE inline int ps2_fcmp_slow(float a, float b)
{
    static const bool rawHost = [] {
        const char *e = std::getenv("PS2X_EE_FCMP");
        return e && e[0] == '0' && e[1] == '\0';
    }();
    if (rawHost)
    {
        if (a == b)
            return 0;
        if (a < b)
            return -1;
        if (a > b)
            return 1;
        return 2; // host NaN (unordered)
    }
    auto key = [](float x) -> int32_t {
        const uint32_t u = std::bit_cast<uint32_t>(x);
        const uint32_t mag = ((u & PS2_FLOAT_EXP_MASK) == 0u) ? 0u : (u & 0x7FFFFFFFu);
        return (u & PS2_FLOAT_SIGN_MASK) ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);
    };
    const int32_t ka = key(a);
    const int32_t kb = key(b);
    return (ka > kb) - (ka < kb);
}

inline bool ps2_feq(float a, float b)
{
    if (!(ps2_fspecial(a) | ps2_fspecial(b))) [[likely]]
        return a == b;
    return ps2_fcmp_slow(a, b) == 0;
}

inline bool ps2_flt(float a, float b)
{
    if (!(ps2_fspecial(a) | ps2_fspecial(b))) [[likely]]
        return a < b;
    return ps2_fcmp_slow(a, b) < 0;
}

inline bool ps2_fle(float a, float b)
{
    if (!(ps2_fspecial(a) | ps2_fspecial(b))) [[likely]]
        return a <= b;
    return ps2_fcmp_slow(a, b) <= 0;
}

inline bool ps2_fun(float a, float b)
{
    if (!(ps2_fspecial(a) | ps2_fspecial(b))) [[likely]]
        return false;
    return ps2_fcmp_slow(a, b) == 2;
}

inline float ps2_fmax(float a, float b)
{
    if (!(ps2_fspecial(a) | ps2_fspecial(b))) [[likely]]
        return (a < b) ? b : a;
    return (ps2_fcmp_slow(a, b) < 0) ? b : a;
}

inline float ps2_fmin(float a, float b)
{
    if (!(ps2_fspecial(a) | ps2_fspecial(b))) [[likely]]
        return (b < a) ? b : a;
    return (ps2_fcmp_slow(b, a) < 0) ? b : a;
}

#define FPU_MAX_S(a, b) ps2_fmax((float)(a), (float)(b))
#define FPU_MIN_S(a, b) ps2_fmin((float)(a), (float)(b))
#define FPU_CVT_L_S(a) ((int64_t)(float)(a))
#define FPU_C_F_S(a, b) (0)
#define FPU_C_UN_S(a, b) ps2_fun((float)(a), (float)(b))
#define FPU_C_EQ_S(a, b) ps2_feq((float)(a), (float)(b))
#define FPU_C_UEQ_S(a, b) (ps2_feq((float)(a), (float)(b)) || ps2_fun((float)(a), (float)(b)))
#define FPU_C_OLT_S(a, b) ps2_flt((float)(a), (float)(b))
#define FPU_C_ULT_S(a, b) (ps2_flt((float)(a), (float)(b)) || ps2_fun((float)(a), (float)(b)))
#define FPU_C_OLE_S(a, b) ps2_fle((float)(a), (float)(b))
#define FPU_C_ULE_S(a, b) (ps2_fle((float)(a), (float)(b)) || ps2_fun((float)(a), (float)(b)))
#define FPU_C_SF_S(a, b) (0)
#define FPU_C_NGLE_S(a, b) ps2_fun((float)(a), (float)(b))
#define FPU_C_SEQ_S(a, b) ps2_feq((float)(a), (float)(b))
#define FPU_C_NGL_S(a, b) (ps2_feq((float)(a), (float)(b)) || ps2_fun((float)(a), (float)(b)))
#define FPU_C_LT_S(a, b) ps2_flt((float)(a), (float)(b))
#define FPU_C_NGE_S(a, b) (ps2_flt((float)(a), (float)(b)) || ps2_fun((float)(a), (float)(b)))
#define FPU_C_LE_S(a, b) ps2_fle((float)(a), (float)(b))
#define FPU_C_NGT_S(a, b) (ps2_fle((float)(a), (float)(b)) || ps2_fun((float)(a), (float)(b)))

// QFSRV: Quadword Funnel Shift Right Variable
// Concatenates rs || rt (256 bits) and right-shifts by SA bits, taking lower 128 bits.
inline __m128i ps2_qfsrv(__m128i rs, __m128i rt, uint32_t sa)
{
    if (sa == 0)
        return rt;
    if (sa >= 128)
    {
        if (sa >= 256)
            return _mm_setzero_si128();
        uint32_t shift = sa - 128;
        if (shift == 0)
            return rs;
        // Shift rs right by (sa-128) bits
        uint32_t byteShift = shift / 8;
        uint32_t bitShift = shift % 8;
        // Byte shift rs right
        alignas(16) uint8_t buf[16] = {};
        alignas(16) uint8_t src[16];
        _mm_store_si128((__m128i *)src, rs);
        for (uint32_t i = 0; i + byteShift < 16; i++)
            buf[i] = src[i + byteShift];
        __m128i result = _mm_load_si128((__m128i *)buf);
        if (bitShift > 0)
            result = _mm_or_si128(_mm_srli_epi64(result, bitShift),
                                  _mm_slli_epi64(_mm_bsrli_si128(result, 8), 64 - bitShift));
        return result;
    }
    // sa is 1..127: result = (rs || rt) >> sa, lower 128 bits
    uint32_t byteShift = sa / 8;
    uint32_t bitShift = sa % 8;
    alignas(16) uint8_t combined[32];
    _mm_store_si128((__m128i *)(combined), rt);      // low 128 bits
    _mm_store_si128((__m128i *)(combined + 16), rs); // high 128 bits
    // Shift right by byteShift bytes
    alignas(16) uint8_t shifted[16];
    for (uint32_t i = 0; i < 16; i++)
        shifted[i] = (i + byteShift < 32) ? combined[i + byteShift] : 0;
    __m128i result = _mm_load_si128((__m128i *)shifted);
    if (bitShift > 0)
    {
        uint8_t extra = (byteShift + 16 < 32) ? combined[byteShift + 16] : 0;
        __m128i hi_byte = _mm_insert_epi8(_mm_setzero_si128(), extra, 15);
        alignas(16) uint8_t src32[32];
        for (uint32_t i = 0; i < 32; i++)
            src32[i] = combined[i];
        uint64_t lo0, lo1, hi0, hi1;
        std::memcpy(&lo0, src32, 8);
        std::memcpy(&lo1, src32 + 8, 8);
        std::memcpy(&hi0, src32 + 16, 8);
        std::memcpy(&hi1, src32 + 24, 8);
        // 256-bit right shift by sa bits
        uint64_t r0, r1;
        if (sa < 64)
        {
            r0 = (lo0 >> sa) | (lo1 << (64 - sa));
            r1 = (lo1 >> sa) | (hi0 << (64 - sa));
        }
        else if (sa < 128)
        {
            uint32_t s = sa - 64;
            if (s == 0)
            {
                r0 = lo1;
                r1 = hi0;
            }
            else
            {
                r0 = (lo1 >> s) | (hi0 << (64 - s));
                r1 = (hi0 >> s) | (hi1 << (64 - s));
            }
        }
        else
        {
            r0 = 0;
            r1 = 0; // handled above
        }
        result = _mm_set_epi64x((long long)r1, (long long)r0);
    }
    return result;
}
#define PS2_QFSRV(rs, rt, sa) ps2_qfsrv((__m128i)(rs), (__m128i)(rt), (uint32_t)(sa))
#define PS2_PCPYLD(rs, rt) _mm_unpacklo_epi64(rt, rs)
#define PS2_PEXEH(rs) _mm_shufflelo_epi16(_mm_shufflehi_epi16(rs, _MM_SHUFFLE(2, 3, 0, 1)), _MM_SHUFFLE(2, 3, 0, 1))
// [gta-recomp] [sa] PEXEW swaps word 0 <-> word 2 keeping 1 and 3: [w3, w0, w1, w2].
// Compile with -DPS2X_PEXEW_LEGACY=1 to restore the previous shuffle for A/B testing.
#if defined(PS2X_PEXEW_LEGACY) && PS2X_PEXEW_LEGACY
#define PS2_PEXEW(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(2, 3, 0, 1))
#else
#define PS2_PEXEW(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(3, 0, 1, 2))
#endif
#define PS2_PROT3W(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(0, 3, 2, 1))

// Additional VU0 operations
#define PS2_VSQRT(x) sqrtf(x)
#define PS2_VRSQRT(x) (1.0f / sqrtf(x))

#define GPR_U32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0U : static_cast<uint32_t>(PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx])))
#define GPR_S32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0 : PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx]))
#define GPR_U64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0ULL : static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx])))
#define GPR_S64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0LL : PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx]))
#define GPR_VEC(ctx_ptr, reg_idx) ((reg_idx == 0) ? _mm_setzero_si128() : ctx_ptr->r[reg_idx])

static inline void Ps2SetGprLow64(R5900Context *ctx, int reg, __m128i new_low)
{
    if (reg != 0)
    {
        // [gta-recomp] a 64-bit store of the low half (the upper half untouched), not a 128-bit read-blend-write:
        // no dependency on the register's previous value
        const int64_t low = _mm_cvtsi128_si64(new_low);
        std::memcpy(&ctx->r[reg], &low, sizeof(low));
    }
}

#define SET_GPR_U32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(int32_t)(val)); \
                                                                          \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)


#define SET_GPR_ZE32(ctx_ptr, reg_idx, val)                               \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(uint32_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)

#define SET_GPR_S32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(int32_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)

#define SET_GPR_U64(ctx_ptr, reg_idx, val)                       \
    do                                                           \
    {                                                            \
        if ((reg_idx) != 0)                                      \
        {                                                        \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);           \
        }                                                        \
    } while (0)

#define SET_GPR_S64(ctx_ptr, reg_idx, val) SET_GPR_U64(ctx_ptr, reg_idx, val)

#define SET_GPR_VEC(ctx_ptr, reg_idx, val) \
    do                                     \
    {                                      \
        if (reg_idx != 0)                  \
            ctx_ptr->r[reg_idx] = (val);   \
    } while (0)

// [gta-recomp] Local basic-block cached register write helpers (avoid XMM round-trip on scalar GPRs).
#define PS2_LSET_S32(dst_var, val)  do { (dst_var) = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(val))); } while (0)
#define PS2_LSET_ZE32(dst_var, val) do { (dst_var) = static_cast<uint64_t>(static_cast<uint32_t>(val)); } while (0)
#define PS2_LSET_U64(dst_var, val)  do { (dst_var) = static_cast<uint64_t>(val); } while (0)

#endif // PS2_RUNTIME_MACROS_H
