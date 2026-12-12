#ifndef _BS_FAST_REAL_H_
#define _BS_FAST_REAL_H_

// Integer shortcuts for builds where GMLReal is a double but the CPU has no hardware doubles (PSP: every double
// operation is a library call of a few hundred instructions). Most numbers a game compares, adds and stores are
// whole numbers, and for those the answer can be worked out with plain integer instructions, bit for bit the same
// as the double arithmetic would give. Anything that is not a whole number in int32 range (fractions, -0.0, NaN,
// infinities, huge values) is reported as "not handled" and the caller falls back to the ordinary double code.
//
// Enabled with -DFAST_SOFT_DOUBLE; ignored when GMLReal is a float (the FPU does those natively).

#include <stdint.h>
#include <stdbool.h>

#if defined(FAST_SOFT_DOUBLE) && !defined(USE_FLOAT_REALS) && (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define FAST_REAL_ENABLED 1

typedef union {
    double d;
    struct { uint32_t lo, hi; } w;
} FastRealBits;

// Exactly (double) v.
static inline double FastReal_fromInt32(int32_t v) {
    FastRealBits b;
    if (v == 0) { b.w.lo = 0; b.w.hi = 0; return b.d; }
    uint32_t sign = (uint32_t) v & 0x80000000u;
    uint32_t a = sign ? (uint32_t) 0 - (uint32_t) v : (uint32_t) v;
    uint32_t lz = (uint32_t) __builtin_clz(a);
    uint32_t norm = a << lz; // leading one at bit 31
    b.w.hi = sign | ((1023u + 31u - lz) << 20) | ((norm >> 11) & 0xFFFFFu);
    b.w.lo = norm << 21;
    return b.d;
}

// True when d is a whole number with |d| < 2^31 (and not -0.0); *out receives it.
static inline bool FastReal_toExactInt32(double d, int32_t* out) {
    FastRealBits b;
    b.d = d;
    uint32_t hi = b.w.hi, lo = b.w.lo;
    uint32_t exp = (hi >> 20) & 0x7FFu;
    if (1023u > exp) {
        if ((hi | lo) == 0) { *out = 0; return true; }
        return false;
    }
    uint32_t e = exp - 1023u;
    if (e > 30u) return false;
    uint32_t hiMant = (hi & 0xFFFFFu) | 0x100000u;
    uint32_t shift = 52u - e; // 22..52
    uint32_t v;
    if (shift >= 32u) {
        uint32_t s = shift - 32u; // 0..20
        if (lo != 0 || (hiMant & ((1u << s) - 1u)) != 0) return false;
        v = hiMant >> s;
    } else {
        if ((lo & ((1u << shift) - 1u)) != 0) return false;
        v = (hiMant << (32u - shift)) | (lo >> shift);
    }
    *out = (hi & 0x80000000u) ? -(int32_t) v : (int32_t) v;
    return true;
}

// (int32_t) d for |d| < 2^31; false for anything larger, NaN and infinities (caller keeps the plain cast).
static inline bool FastReal_truncToInt32(double d, int32_t* out) {
    FastRealBits b;
    b.d = d;
    uint32_t hi = b.w.hi, lo = b.w.lo;
    uint32_t exp = (hi >> 20) & 0x7FFu;
    if (1023u > exp) { *out = 0; return true; }
    uint32_t e = exp - 1023u;
    if (e > 30u) return false;
    uint32_t hiMant = (hi & 0xFFFFFu) | 0x100000u;
    uint32_t shift = 52u - e;
    uint32_t v = shift >= 32u ? hiMant >> (shift - 32u) : (hiMant << (32u - shift)) | (lo >> shift);
    *out = (hi & 0x80000000u) ? -(int32_t) v : (int32_t) v;
    return true;
}

// d > 0.5
static inline bool FastReal_greaterThanHalf(double d) {
    FastRealBits b;
    b.d = d;
    uint32_t hi = b.w.hi, lo = b.w.lo;
    if (hi & 0x80000000u) return false;
    if (hi > 0x7FF00000u || (hi == 0x7FF00000u && lo != 0)) return false; // NaN
    return hi > 0x3FE00000u || (hi == 0x3FE00000u && lo != 0);
}

// 0 <= d < 1 (what a comparison epsilon has to be for the integer shortcut to be exact)
static inline bool FastReal_isNonNegativeBelowOne(double d) {
    FastRealBits b;
    b.d = d;
    return 0x3FF00000u > b.w.hi;
}

#define GMLReal_fromInt32(v) FastReal_fromInt32(v)

#else

#define GMLReal_fromInt32(v) ((GMLReal) (v))

#endif

#endif /* _BS_FAST_REAL_H_ */
