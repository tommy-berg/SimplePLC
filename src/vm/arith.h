#pragma once
// Arithmetic shared by the compiler's constant folding and the virtual machine, so
// a constant expression and the same expression computed at run time can never
// disagree. Every function reports failure instead of wrapping.

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <system_error>

#include "st/types.h"

namespace simpleplc::vm {

using st::TypeKind;

/// Run-time faults. Stable numbers: they are stored in images and logs.
enum class Fault : uint8_t {
    None = 0,
    Overflow,        ///< F_OVERFLOW
    DivZero,         ///< F_DIV_ZERO
    Real,            ///< F_REAL: ±inf or NaN from finite operands
    Domain,          ///< F_DOMAIN: SQRT(-1), LN(0), shift by a negative count …
    Index,           ///< F_INDEX
    Subrange,        ///< F_SUBRANGE
    StringLength,    ///< F_STRING_LENGTH
    StringPosition,  ///< F_STRING_POSITION
    Conversion,      ///< F_CONVERSION
    ForStep,         ///< F_FOR_STEP
    Watchdog,        ///< F_WATCHDOG
    Binding,         ///< F_BINDING
    Reference,       ///< internal: a reference outside the data block (cannot happen in a verified image)
    Budget,          ///< F_BUDGET: the cycle's instruction budget is spent (deterministic watchdog)
};

const char* faultCode(Fault f);
const char* faultText(Fault f);

/// Signed integer result of `kind` (SINT … LINT, TIME, LTIME): in range?
inline bool fitsSigned(TypeKind kind, int64_t v) {
    if (st::isDuration(kind)) return true;
    return v >= st::minValue(kind) && v <= static_cast<int64_t>(st::maxValue(kind));
}
/// Unsigned integer or bit-string result of `kind`: in range?
inline bool fitsUnsigned(TypeKind kind, uint64_t v) { return v <= st::maxValue(kind); }

/// Integer arithmetic on signed kinds (incl. durations); returns Fault::None or the fault.
inline Fault signedOp(char op, TypeKind kind, int64_t a, int64_t b, int64_t& out) {
    switch (op) {
        case '+': if (__builtin_add_overflow(a, b, &out)) return Fault::Overflow; break;
        case '-': if (__builtin_sub_overflow(a, b, &out)) return Fault::Overflow; break;
        case '*': if (__builtin_mul_overflow(a, b, &out)) return Fault::Overflow; break;
        case '/':
            if (b == 0) return Fault::DivZero;
            if (a == std::numeric_limits<int64_t>::min() && b == -1) return Fault::Overflow;
            out = a / b;  // C++ truncates toward zero, as IEC 61131-3 requires
            break;
        case '%':
            // MOD: IN1 - (IN1 / IN2) * IN2; MOD by zero yields 0
            if (b == 0) { out = 0; return Fault::None; }
            if (b == -1) { out = 0; return Fault::None; }
            out = a % b;
            break;
        default: return Fault::Overflow;
    }
    return fitsSigned(kind, out) ? Fault::None : Fault::Overflow;
}

inline Fault unsignedOp(char op, TypeKind kind, uint64_t a, uint64_t b, uint64_t& out) {
    switch (op) {
        case '+': if (__builtin_add_overflow(a, b, &out)) return Fault::Overflow; break;
        case '-': if (__builtin_sub_overflow(a, b, &out)) return Fault::Overflow; break;
        case '*': if (__builtin_mul_overflow(a, b, &out)) return Fault::Overflow; break;
        case '/':
            if (b == 0) return Fault::DivZero;
            out = a / b;
            break;
        case '%':
            out = b == 0 ? 0 : a % b;
            break;
        default: return Fault::Overflow;
    }
    return fitsUnsigned(kind, out) ? Fault::None : Fault::Overflow;
}

/// REAL arithmetic in float, LREAL in double. Results ±inf or NaN are faults.
template <typename F>
inline Fault realOp(char op, F a, F b, F& out) {
    switch (op) {
        case '+': out = a + b; break;
        case '-': out = a - b; break;
        case '*': out = a * b; break;
        case '/':
            if (b == F(0)) return Fault::DivZero;
            out = a / b;
            break;
        default: return Fault::Real;
    }
    return std::isfinite(out) ? Fault::None : Fault::Real;
}

// Exact integer helpers for the conversions below: 128-bit values as two 64-bit halves (32-bit ARM
// has no __int128, and long double is a plain double on Apple arm64 and 32-bit ARM).
namespace exact {

struct U128 {
    uint64_t hi = 0, lo = 0;
};

inline int bitLength(uint64_t x) { return 64 - std::countl_zero(x); }
inline int bitLength(U128 x) { return x.hi ? 64 + bitLength(x.hi) : bitLength(x.lo); }
inline bool less(U128 a, U128 b) { return a.hi != b.hi ? a.hi < b.hi : a.lo < b.lo; }
inline bool bitAt(U128 x, int n) { return n >= 128 ? false : n >= 64 ? (x.hi >> (n - 64)) & 1 : (x.lo >> n) & 1; }

inline U128 mul(uint64_t a, uint64_t b) {
    uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
    return {p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32), (p00 & 0xFFFFFFFFu) | (mid << 32)};
}
inline U128 shl(U128 x, int n) {  // 0 <= n < 128, no bit shifted out
    if (n == 0) return x;
    if (n >= 64) return {x.lo << (n - 64), 0};
    return {(x.hi << n) | (x.lo >> (64 - n)), x.lo << n};
}
inline U128 shr(U128 x, int n) {  // 0 <= n < 128
    if (n == 0) return x;
    if (n >= 64) return {0, x.hi >> (n - 64)};
    return {x.hi >> n, (x.lo >> n) | (x.hi << (64 - n))};
}
/// Any of the bits below position n set?
inline bool lowBits(U128 x, int n) {
    if (n <= 0) return false;
    if (n >= 128) return x.hi || x.lo;
    if (n >= 64) return x.lo || (x.hi & ((uint64_t{1} << (n - 64)) - 1));
    return (x.lo & ((uint64_t{1} << n) - 1)) != 0;
}
/// x / 2^n rounded to nearest, ties to even (n >= 0).
inline U128 roundShr(U128 x, int n) {
    if (n == 0) return x;
    if (n > 128) return {};
    U128 q = n == 128 ? U128{} : shr(x, n);
    bool half = bitAt(x, n - 1), rest = lowBits(x, n - 1);
    if (half && (rest || (q.lo & 1))) {
        if (++q.lo == 0) q.hi++;
    }
    return q;
}
/// x / d and its remainder, d > 0 and below 2^63.
inline U128 divmod(U128 x, uint64_t d, uint64_t& rem) {
    U128 q;
    uint64_t r = 0;
    for (int i = bitLength(x) - 1; i >= 0; i--) {
        r = (r << 1) | (bitAt(x, i) ? 1 : 0);
        if (r >= d) {
            r -= d;
            if (i >= 64) q.hi |= uint64_t{1} << (i - 64);
            else q.lo |= uint64_t{1} << i;
        }
    }
    rem = r;
    return q;
}

/// 2^e as F, exactly (|e| within F's normal range).
template <typename F> F pow2(int e) {
    F p = 1;
    for (; e >= 32; e -= 32) p *= F(4294967296.0);
    for (; e <= -32; e += 32) p /= F(4294967296.0);
    return e >= 0 ? p * static_cast<F>(uint64_t{1} << e) : p / static_cast<F>(uint64_t{1} << -e);
}

/// a / d rounded once to the nearest F (`bits` significant bits), ties to even; d is 1…2^32-1. Every
/// result is in F's normal range for the arguments used here (a < 2^64, d <= 10^6).
template <typename F, int bits> F ratioToReal(uint64_t a, uint32_t d) {
    if (a == 0) return F(0);
    if (d == 1 && bitLength(a) <= bits) return static_cast<F>(a);  // exact
    // q = floor(a · 2^s / d) with bits + 2 or bits + 3 significant bits; the remainder is the sticky bit
    int s = bits + 2 + bitLength(uint64_t{d}) - bitLength(a);
    uint64_t q = 0;
    bool sticky = false;
    if (s < 0) {
        uint64_t dd = uint64_t{d} << -s;  // below 2^62
        q = a / dd;
        sticky = a % dd != 0;
    } else {
        uint64_t rem = 0;
        U128 n = shl(U128{0, a}, s);  // at most bits + 3 + 32 bits
        q = divmod(n, d, rem).lo;
        sticky = rem != 0;
    }
    int extra = bitLength(q) - bits;
    uint64_t kept = q >> extra, dropped = q & ((uint64_t{1} << extra) - 1), half = uint64_t{1} << (extra - 1);
    if (dropped > half || (dropped == half && (sticky || (kept & 1)))) kept++;
    return static_cast<F>(kept) * pow2<F>(extra - s);  // kept <= 2^bits: exact
}

}  // namespace exact

/// Duration arithmetic with a number: TIME * n, TIME / n. The exact product or quotient of the
/// nanoseconds and n (a REAL widens to LREAL exactly) rounded to the nearest nanosecond, ties to even
/// (`truncate`: toward zero).
inline Fault durationScale(char op, int64_t t, double n, int64_t& out, bool truncate = false) {
    if (op == '/' && n == 0.0) return Fault::DivZero;
    if (std::isnan(n)) return Fault::Overflow;
    if (std::isinf(n)) {
        if (op == '*') return Fault::Overflow;  // infinite, or not a number for 0 * inf
        out = 0;
        return Fault::None;
    }
    uint64_t nb = 0;
    std::memcpy(&nb, &n, 8);
    int biased = static_cast<int>((nb >> 52) & 0x7FF);
    uint64_t m = nb & ((uint64_t{1} << 52) - 1);  // n = ±m · 2^e exactly
    int e = biased == 0 ? -1074 : biased - 1075;
    if (biased != 0) m |= uint64_t{1} << 52;
    bool negative = (t < 0) != ((nb >> 63) != 0);
    uint64_t a = t < 0 ? static_cast<uint64_t>(-(t + 1)) + 1 : static_cast<uint64_t>(t);
    exact::U128 r;
    if (a == 0 || m == 0) {
        r = {};  // 0 · n, 0 / n
    } else if (op == '*') {
        exact::U128 p = exact::mul(a, m);
        if (e >= 0) {
            if (exact::bitLength(p) + e > 64) return Fault::Overflow;
            r = exact::shl(p, e);
        } else {
            r = truncate ? (-e >= 128 ? exact::U128{} : exact::shr(p, -e)) : exact::roundShr(p, -e);
        }
    } else {
        // a / (m · 2^e) = a · 2^s / m with s = -e
        int s = -e;
        if (s >= 0) {
            if (exact::bitLength(a) + s - exact::bitLength(m) >= 65) return Fault::Overflow;
            uint64_t rem = 0;
            r = exact::divmod(exact::shl(exact::U128{0, a}, s), m, rem);
            if (!truncate && (rem > m - rem || (rem == m - rem && (r.lo & 1)))) {
                if (++r.lo == 0) r.hi++;
            }
        } else if (exact::bitLength(m) - s > 65) {
            r = {};  // the divisor is more than twice a: rounds to 0
        } else {
            exact::U128 d = exact::shl(exact::U128{0, m}, -s);
            uint64_t q = 0, rem = a;
            if (d.hi == 0) {
                q = a / d.lo;
                rem = a % d.lo;
            }
            exact::U128 twice = exact::shl(exact::U128{0, rem}, 1);
            if (!truncate && (exact::less(d, twice) || (!exact::less(twice, d) && (q & 1)))) q++;
            r = {0, q};
        }
    }
    constexpr uint64_t kLimit = uint64_t{1} << 63;
    if (r.hi != 0 || r.lo > kLimit || (r.lo == kLimit && !negative)) return Fault::Overflow;
    out = negative ? static_cast<int64_t>(0 - r.lo) : static_cast<int64_t>(r.lo);
    return Fault::None;
}

/**
 * Decimal text (digits, a point, an exponent; a sign of its own: '-' only, no '_') to the nearest F
 * (float: REAL, double: LREAL), rounded once from the exact decimal value (IEC 60559: to nearest, ties
 * to even). A value too small for F becomes zero, with its sign (IEC 60559 underflow). False when the
 * text is not such a number, or when it rounds to infinity.
 */
template <typename F> bool decimalToBinary(std::string_view text, F& out) {
    const char* b = text.data();
    const char* e = b + text.size();
    F f = 0;
    std::from_chars_result r = std::from_chars(b, e, f, std::chars_format::general);
    if (text.empty() || r.ptr != e) return false;
    if (r.ec == std::errc()) {
        if (!std::isfinite(f)) return false;  // "inf", "nan"
        out = f;
        return true;
    }
    if (r.ec != std::errc::result_out_of_range) return false;
    // Too large or too small: the power of ten of the first non-zero digit (plus the exponent) decides
    const char* digits = b + (*b == '-' ? 1 : 0);
    int64_t before = 0, zeros = 0, exponent = 0;  // digits before the point; zeros ahead of the first other digit
    bool nonZero = false;
    const char* x = digits;
    for (; x < e && *x != 'e' && *x != 'E'; x++) {
        if (*x == '.') continue;
        if (!nonZero && *x == '0') zeros++;
        else nonZero = true;
    }
    for (const char* y = digits; y < e && *y >= '0' && *y <= '9'; y++) before++;
    if (x < e) {  // the exponent; its size only matters up to the type's range
        const char* y = x + 1;
        bool minus = y < e && *y == '-';
        if (y < e && (*y == '-' || *y == '+')) y++;
        for (; y < e && exponent < 1000000; y++) exponent = exponent * 10 + (*y - '0');
        if (minus) exponent = -exponent;
    }
    if (!nonZero) return false;
    if (before - 1 - zeros + exponent >= 0) return false;  // 1 or more: it overflowed
    out = *b == '-' ? -F(0) : F(0);
    return true;
}

inline bool decimalToReal(std::string_view text, float& out) { return decimalToBinary(text, out); }

/// The text of a decimal integer: an optional sign, digits, '_' only between two digits (as in ST
/// literals). False when it is not one or its magnitude does not fit 64 bits.
inline bool integerFromText(std::string_view text, bool& negative, uint64_t& magnitude) {
    size_t i = 0, n = text.size();
    negative = false;
    if (i < n && (text[i] == '+' || text[i] == '-')) negative = text[i++] == '-';
    auto digit = [&](size_t j) { return j < n && text[j] >= '0' && text[j] <= '9'; };
    if (!digit(i)) return false;
    uint64_t v = 0;
    for (; i < n; i++) {
        if (text[i] == '_' && digit(i + 1) && i > 0 && digit(i - 1)) continue;
        if (!digit(i)) return false;
        uint64_t d = static_cast<uint64_t>(text[i] - '0');
        if (v > (UINT64_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    magnitude = v;
    return true;
}

/**
 * The text of a real number, read as REAL (`k` Real) or LREAL: an optional sign, digits, optionally a
 * point and digits, optionally an exponent (E or e, an optional sign, digits), '_' only between two
 * digits: the digits of ST literals (which also need a point before an exponent) and the text
 * REAL_TO_STRING writes ('1e+20'). The value is the nearest of the type, rounded once from the exact
 * decimal value; a number too small for the type becomes zero with its sign. False when the text is
 * not such a number or rounds to infinity. Allocates nothing.
 */
inline bool realFromText(std::string_view text, TypeKind k, double& out) {
    const size_t n = text.size();
    auto digit = [&](size_t j) { return j < n && text[j] >= '0' && text[j] <= '9'; };
    bool underscore = false;
    auto run = [&](size_t& j) {  // digits, '_' between two of them
        if (!digit(j)) return false;
        while (digit(j) || (j < n && text[j] == '_' && digit(j + 1))) {
            underscore = underscore || text[j] == '_';
            j++;
        }
        return true;
    };
    size_t i = 0;
    if (i < n && (text[i] == '+' || text[i] == '-')) i++;
    if (!run(i)) return false;
    if (i < n && text[i] == '.') {
        i++;
        if (!run(i)) return false;
    }
    if (i < n && (text[i] == 'e' || text[i] == 'E')) {
        i++;
        if (i < n && (text[i] == '+' || text[i] == '-')) i++;
        if (!run(i)) return false;
    }
    if (i != n) return false;
    // What from_chars reads: no '+', no '_'
    std::string_view number = text[0] == '+' ? text.substr(1) : text;
    char clean[1024];
    if (underscore) {
        size_t len = 0;
        for (char c : number) {
            if (c == '_') continue;
            if (len == sizeof clean) return false;  // a number this long with '_' in it is no number anyone writes
            clean[len++] = c;
        }
        number = std::string_view(clean, len);
    }
    if (k == TypeKind::Real) {
        float f = 0;
        if (!decimalToBinary(number, f)) return false;
        out = static_cast<double>(f);
        return true;
    }
    double d = 0;
    if (!decimalToBinary(number, d)) return false;
    out = d;
    return true;
}

/// REAL/LREAL → integer: round to nearest, ties to even (IEC 60559); NaN/∞/out of range fault.
inline Fault realToInteger(double v, TypeKind to, bool truncate, uint64_t& bits) {
    if (!std::isfinite(v)) return Fault::Conversion;
    double r = truncate ? std::trunc(v) : std::nearbyint(v);
    if (st::isSigned(to) || st::isDuration(to)) {
        if (r < -9.2233720368547758e18 || r >= 9.2233720368547758e18) return Fault::Conversion;
        int64_t i = static_cast<int64_t>(r);
        if (!fitsSigned(to, i)) return Fault::Conversion;
        bits = static_cast<uint64_t>(i);
    } else {
        if (r < 0 || r >= 1.8446744073709552e19) return Fault::Conversion;
        uint64_t u = static_cast<uint64_t>(r);
        if (!fitsUnsigned(to, u)) return Fault::Conversion;
        bits = u;
    }
    return Fault::None;
}

/// Shifts and rotates of a `width`-bit value; count must be ≥ 0 (checked by the caller).
inline uint64_t shiftOp(char op, uint32_t width, uint64_t v, uint64_t n) {
    uint64_t mask = width == 64 ? ~uint64_t{0} : ((uint64_t{1} << width) - 1);
    v &= mask;
    switch (op) {
        case 'l': return n >= width ? 0 : (v << n) & mask;
        case 'r': return n >= width ? 0 : (v >> n);
        case 'L': {  // rotate left
            n %= width;
            if (n == 0) return v;
            return ((v << n) | (v >> (width - n))) & mask;
        }
        default: {  // rotate right
            n %= width;
            if (n == 0) return v;
            return ((v >> n) | (v << (width - n))) & mask;
        }
    }
}

/// A scalar in transit: integers, bit strings, BOOL and durations as a 64-bit pattern
/// (signed values sign-extended), reals as double.
struct Scalar {
    uint64_t bits = 0;
    double real = 0;
};

/**
 * Elementary conversion, shared by constant folding and the VM: integers convert
 * by value with a range check; bit strings convert by bit pattern (narrowing keeps
 * the low bits, widening fills with zeros, the same width into a signed type
 * sign-extends); reals round to nearest, ties to even (or truncate); TIME converts
 * to and from milliseconds, LTIME nanoseconds; BOOL is 0/1 and anything non-zero is TRUE.
 */
inline Fault convertScalar(TypeKind from, Scalar in, TypeKind to, bool truncate, Scalar& out) {
    using st::isBitString;
    using st::isDuration;
    using st::isReal;
    using st::isSigned;
    using st::isUnsigned;
    out = Scalar{};
    if (from == to) {
        out = in;
        return Fault::None;
    }
    if (isDuration(from) && isDuration(to)) {  // TIME and LTIME both count nanoseconds
        out.bits = in.bits;
        return Fault::None;
    }
    // To BOOL
    if (to == TypeKind::Bool) {
        out.bits = isReal(from) ? (in.real != 0.0) : (in.bits != 0);
        return Fault::None;
    }
    // To a real
    if (isReal(to)) {
        if (!isReal(from)) {
            // Integers, bit strings and durations: the exact value rounded once to the target (a 64-bit
            // value through double and then float would round twice); TIME counts milliseconds
            bool negative = (isSigned(from) || isDuration(from)) && static_cast<int64_t>(in.bits) < 0;
            uint64_t magnitude = negative ? static_cast<uint64_t>(-(static_cast<int64_t>(in.bits) + 1)) + 1 : in.bits;
            uint32_t divisor = from == TypeKind::Time ? 1000000 : 1;
            double d = to == TypeKind::Real
                           ? static_cast<double>(exact::ratioToReal<float, 24>(magnitude, divisor))
                           : exact::ratioToReal<double, 53>(magnitude, divisor);
            out.real = negative ? -d : d;
            return Fault::None;
        }
        double d = in.real;
        if (to == TypeKind::Real) {
            float f = static_cast<float>(d);
            if (!std::isfinite(f)) return Fault::Conversion;
            out.real = static_cast<double>(f);
        } else {
            out.real = d;
        }
        return Fault::None;
    }
    // From a real to an integer, bit string or duration
    if (isReal(from)) {
        if (isBitString(to)) return Fault::Conversion;
        if (to == TypeKind::Time) {
            // Milliseconds to nanoseconds: the exact product, rounded once (through a double product it rounds twice)
            int64_t ns = 0;
            if (durationScale('*', 1000000, in.real, ns, truncate) != Fault::None) return Fault::Conversion;
            out.bits = static_cast<uint64_t>(ns);
            return Fault::None;
        }
        return realToInteger(in.real, isDuration(to) ? TypeKind::LInt : to, truncate, out.bits);
    }
    // Bit strings take part by bit pattern: narrowing keeps the low bits, widening fills with
    // zeros, and a bit string read as a signed type is sign-extended from its width
    if ((isBitString(from) || isBitString(to)) && !isDuration(from) && !isDuration(to) && from != TypeKind::Bool) {
        uint32_t wf = st::bitWidth(from), wt = st::bitWidth(to);
        if (isSigned(from) && !isBitString(from) && wt > wf) return Fault::Conversion;  // refused by the compiler
        uint64_t m = in.bits & (wf == 64 ? ~uint64_t{0} : ((uint64_t{1} << wf) - 1));
        if (wt < 64) m &= (uint64_t{1} << wt) - 1;
        if (isSigned(to) && wt < 64 && (m >> (wt - 1)) & 1) m |= ~((uint64_t{1} << wt) - 1);
        if (isSigned(to) || isUnsigned(to) || isBitString(to)) {
            // An integer target narrower than the source keeps the low bits as a pattern only when the
            // source is a bit string; integer to integer stays value-preserving (below)
            out.bits = m;
            return Fault::None;
        }
    }
    // Integer-like to integer-like: the value as a signed or unsigned 64-bit number
    bool srcSigned = isSigned(from) || isDuration(from);
    int64_t sv = static_cast<int64_t>(in.bits);
    uint64_t uv = in.bits;
    if (from == TypeKind::Time) {
        sv = sv / 1000000;  // whole milliseconds, toward zero
        uv = static_cast<uint64_t>(sv);
    }
    if (srcSigned && sv < 0 && (isUnsigned(to) || isBitString(to))) {
        // Negative into an unsigned type: only the same-width bit pattern rule allows it
        if (isBitString(to) && st::bitWidth(to) == st::bitWidth(from)) {
            out.bits = in.bits & st::maxValue(to);
            return Fault::None;
        }
        return Fault::Conversion;
    }
    if (isBitString(from) && isSigned(to) && st::bitWidth(from) == st::bitWidth(to)) {
        // Same width: the pattern, sign-extended
        uint32_t w = st::bitWidth(to);
        uint64_t m = in.bits & st::maxValue(from);
        if (w < 64 && (m >> (w - 1)) & 1) m |= ~((uint64_t{1} << w) - 1);
        out.bits = m;
        return Fault::None;
    }
    if (isDuration(to)) {
        int64_t v = 0;
        if (srcSigned) v = sv;
        else if (uv > static_cast<uint64_t>(INT64_MAX)) return Fault::Conversion;
        else v = static_cast<int64_t>(uv);
        if (to == TypeKind::Time && __builtin_mul_overflow(v, int64_t{1000000}, &v)) return Fault::Conversion;
        out.bits = static_cast<uint64_t>(v);
        return Fault::None;
    }
    if (isSigned(to)) {
        if (srcSigned) {
            if (!fitsSigned(to, sv)) return Fault::Conversion;
            out.bits = static_cast<uint64_t>(sv);
        } else {
            if (uv > st::maxValue(to)) return Fault::Conversion;
            out.bits = uv;
        }
        return Fault::None;
    }
    // to unsigned or bit string
    if (srcSigned && sv < 0) return Fault::Conversion;
    uint64_t v = srcSigned ? static_cast<uint64_t>(sv) : uv;
    if (v > st::maxValue(to)) return Fault::Conversion;
    out.bits = v;
    return Fault::None;
}

}  // namespace simpleplc::vm
