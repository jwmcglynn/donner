#include "donner/base/parser/NumberParser.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"

namespace donner::parser {

namespace {

/// Table of exact powers of 10 up to 22. Values are exactly representable in an IEEE-754 double.
constexpr double kExactPowersOf10[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};
constexpr int kMaxExactExp = 22;
constexpr uint64_t kMaxExactDoubleInt = (uint64_t{1} << 53) - 1;
constexpr int kMinDecimalPoint = -324;  ///< Below 10^-325, every value rounds to 0.
constexpr int kMaxDecimalPoint = 309;   ///< Above 10^309, every value overflows to infinity.
constexpr int kMinSubnormalBinExp = -1074;
constexpr int kMaxNormalBinExp = 971;  ///< 1023 - 52, LSB weight of DBL_MAX.

/// Fixed-capacity unsigned big integer for exact decimal-to-binary64 rounding.
/// 128 32-bit limbs (4096 bits) comfortably hold all intermediate products for up to 769
/// significant decimal digits and exponents in [-324, 309].
class BigInt {
public:
  static constexpr size_t kMaxLimbs = 128;

  void setU32(uint32_t value) {
    if (value == 0) {
      size_ = 0;
    } else {
      limbs_[0] = value;
      size_ = 1;
    }
  }

  /// Parses decimal digits (values 0..9) in 9-digit chunks.
  void fromDecimalDigits(std::span<const uint8_t> digits) {
    size_ = 0;
    size_t i = 0;
    while (i < digits.size()) {
      const size_t chunk = std::min<size_t>(9, digits.size() - i);
      uint32_t mul = 1;
      uint32_t val = 0;
      for (size_t j = 0; j < chunk; ++j) {
        mul *= 10;
        val = val * 10 + digits[i + j];
      }
      mulAdd(mul, val);
      i += chunk;
    }
  }

  /// Replaces `*this` with `*this * mul + add`.
  void mulAdd(uint32_t mul, uint32_t add) {
    uint64_t carry = add;
    for (size_t i = 0; i < size_; ++i) {
      const uint64_t prod = static_cast<uint64_t>(limbs_[i]) * mul + carry;
      limbs_[i] = static_cast<uint32_t>(prod);
      carry = prod >> 32;
    }
    if (carry != 0) {
      assert(size_ < kMaxLimbs);
      limbs_[size_++] = static_cast<uint32_t>(carry);
    }
  }

  /// Multiplies `*this` by 5^exponent for exponent >= 0.
  void mulPow5(int exponent) {
    static constexpr uint32_t kSmallPow5[] = {
        1,     5,      25,      125,     625,      3125,      15625,
        78125, 390625, 1953125, 9765625, 48828125, 244140625, 1220703125,
    };
    while (exponent >= 13) {
      mulAdd(kSmallPow5[13], 0);
      exponent -= 13;
    }
    if (exponent > 0) {
      mulAdd(kSmallPow5[exponent], 0);
    }
  }

  /// Shifts `*this` left by `bits` bits (bits >= 0).
  void shiftLeft(int bits) {
    if (size_ == 0 || bits == 0) {
      return;
    }
    const size_t wordShift = static_cast<size_t>(bits / 32);
    const int bitShift = bits % 32;
    if (bitShift == 0) {
      assert(size_ + wordShift <= kMaxLimbs);
      for (size_t i = size_; i > 0; --i) {
        limbs_[i - 1 + wordShift] = limbs_[i - 1];
      }
      for (size_t i = 0; i < wordShift; ++i) {
        limbs_[i] = 0;
      }
      size_ += wordShift;
      return;
    }
    const uint32_t topCarry = limbs_[size_ - 1] >> (32 - bitShift);
    const size_t newSize = size_ + wordShift + (topCarry != 0 ? 1 : 0);
    assert(newSize <= kMaxLimbs);
    if (topCarry != 0) {
      limbs_[size_ + wordShift] = topCarry;
    }
    for (size_t i = size_ - 1; i > 0; --i) {
      limbs_[i + wordShift] = (limbs_[i] << bitShift) | (limbs_[i - 1] >> (32 - bitShift));
    }
    limbs_[wordShift] = limbs_[0] << bitShift;
    for (size_t i = 0; i < wordShift; ++i) {
      limbs_[i] = 0;
    }
    size_ = newSize;
  }

  /// Shifts `*this` right by 1 bit.
  void shiftRight1() {
    uint32_t carry = 0;
    for (size_t i = size_; i > 0; --i) {
      const uint32_t nextCarry = limbs_[i - 1] << 31;
      limbs_[i - 1] = (limbs_[i - 1] >> 1) | carry;
      carry = nextCarry;
    }
    trim();
  }

  /// Returns the number of bits needed to represent `*this` (0 for zero).
  int bitLength() const {
    if (size_ == 0) {
      return 0;
    }
    return static_cast<int>((size_ - 1) * 32) + std::bit_width(limbs_[size_ - 1]);
  }

  /// Three-way comparison: -1 if `*this < other`, 0 if equal, +1 if `*this > other`.
  int compare(const BigInt& other) const {
    if (size_ != other.size_) {
      return size_ < other.size_ ? -1 : 1;
    }
    for (size_t i = size_; i > 0; --i) {
      if (limbs_[i - 1] != other.limbs_[i - 1]) {
        return limbs_[i - 1] < other.limbs_[i - 1] ? -1 : 1;
      }
    }
    return 0;
  }

  /// Subtracts `other` from `*this` in place. Requires `*this >= other`.
  void sub(const BigInt& other) {
    uint64_t borrow = 0;
    for (size_t i = 0; i < other.size_; ++i) {
      const uint64_t diff =
          static_cast<uint64_t>(limbs_[i]) - static_cast<uint64_t>(other.limbs_[i]) - borrow;
      limbs_[i] = static_cast<uint32_t>(diff);
      borrow = (diff >> 63) & 1ULL;
    }
    for (size_t i = other.size_; borrow != 0 && i < size_; ++i) {
      const uint64_t diff = static_cast<uint64_t>(limbs_[i]) - borrow;
      limbs_[i] = static_cast<uint32_t>(diff);
      borrow = (diff >> 63) & 1ULL;
    }
    assert(borrow == 0);
    trim();
  }

private:
  void trim() {
    while (size_ > 0 && limbs_[size_ - 1] == 0) {
      --size_;
    }
  }

  std::array<uint32_t, kMaxLimbs> limbs_{};
  size_t size_ = 0;
};

/// Packs a rounded binary64 significand `sig` and LSB exponent `binExp` into an IEEE-754 double.
double PackDouble(bool negative, int binExp, uint64_t sig) {
  if (sig == 0) {
    return negative ? -0.0 : 0.0;
  }
  if (binExp > kMaxNormalBinExp) {
    return negative ? -std::numeric_limits<double>::infinity()
                    : std::numeric_limits<double>::infinity();
  }
  const uint64_t signBit = negative ? (uint64_t{1} << 63) : 0;
  uint64_t biasedExp = 0;
  uint64_t mantissaBits = 0;
  if (binExp == kMinSubnormalBinExp && sig < (uint64_t{1} << 52)) {
    biasedExp = 0;
    mantissaBits = sig;
  } else {
    biasedExp = static_cast<uint64_t>(binExp + 52 + 1023);
    mantissaBits = sig & ((uint64_t{1} << 52) - 1);
  }
  const uint64_t bits = signBit | (biasedExp << 52) | mantissaBits;
  double result = 0.0;
  std::memcpy(&result, &bits, sizeof(result));
  return result;
}

/// Computes the 53-bit quotient of `num / den` (requires `num < 2^53 * den`), rounds to nearest
/// even, and packs the IEEE-754 double.
double DivideAndRoundToDouble(BigInt& num, const BigInt& den, int binExp, bool negative) {
  BigInt shiftedDen = den;
  shiftedDen.shiftLeft(52);
  if (binExp > kMinSubnormalBinExp && num.compare(shiftedDen) < 0) {
    --binExp;
    num.shiftLeft(1);
  }

  uint64_t sig = 0;
  for (int bit = 52; bit >= 0; --bit) {
    if (num.compare(shiftedDen) >= 0) {
      num.sub(shiftedDen);
      sig |= (uint64_t{1} << bit);
    }
    shiftedDen.shiftRight1();
  }

  // Round-to-nearest-even using exact remainder `num` vs `den / 2`.
  num.shiftLeft(1);
  const int cmp = num.compare(den);
  if (cmp > 0 || (cmp == 0 && (sig & 1ULL) != 0)) {
    ++sig;
    if (sig == (uint64_t{1} << 53)) {
      sig >>= 1;
      ++binExp;
    }
  }
  return PackDouble(negative, binExp, sig);
}

/// Exact multiprecision decimal-to-binary64 conversion for `digits * 10^(decimalPoint - len)`.
double ConvertDecimalExact(std::span<const uint8_t> digits, int decimalPoint, bool negative) {
  const int exp10 = decimalPoint - static_cast<int>(digits.size());
  BigInt num;
  BigInt den;
  num.fromDecimalDigits(digits);
  den.setU32(1);
  if (exp10 >= 0) {
    num.mulPow5(exp10);
  } else {
    den.mulPow5(-exp10);
  }

  const int estExp = (num.bitLength() - den.bitLength()) + exp10;
  const int binExp = std::max(estExp - 52, kMinSubnormalBinExp);
  const int shift = exp10 - binExp;
  if (shift > 0) {
    num.shiftLeft(shift);
  } else if (shift < 0) {
    den.shiftLeft(-shift);
  }

  return DivideAndRoundToDouble(num, den, binExp, negative);
}

/**
 * Decimal significand digits gathered from the input string.
 *
 * Leading zeros are excluded from `digits`. Up to 768 significant digits are retained (the longest
 * exact IEEE-754 double midpoint has 752 significant digits); any non-zero digit past that sets
 * `truncated`, which acts as a sticky trailing digit so rounding remains exact for inputs of
 * arbitrary length.
 */
struct DecimalSignificand {
  static constexpr size_t kMaxDigits = 768;

  std::array<uint8_t, kMaxDigits + 1> digits{};
  size_t numDigits = 0;
  bool truncated = false;
  size_t integerSignificantDigits = 0;
  size_t leadingFractionZeros = 0;
};

/// Clinger's fast path: exact when the integer significand fits in 53 bits and |exp10| <= 22.
std::optional<double> TryClingerFastPath(std::span<const uint8_t> digits, int exp10,
                                         bool negative) {
  if (digits.size() > 16 || exp10 < -kMaxExactExp || exp10 > kMaxExactExp) {
    return std::nullopt;
  }
  uint64_t mantissa = 0;
  for (const uint8_t d : digits) {
    mantissa = mantissa * 10ULL + d;
  }
  if (mantissa > kMaxExactDoubleInt) {
    return std::nullopt;
  }
  const double scaled = exp10 >= 0 ? static_cast<double>(mantissa) * kExactPowersOf10[exp10]
                                   : static_cast<double>(mantissa) / kExactPowersOf10[-exp10];
  return negative ? -scaled : scaled;
}

/**
 * Converts a parsed decimal significand and adjusted decimal point into the exact correctly
 * rounded IEEE-754 double matching C-locale `strtod`.
 */
double ConvertDecimalToDouble(DecimalSignificand& sig, int decimalPoint, bool negative) {
  if (sig.numDigits == 0 || decimalPoint < kMinDecimalPoint) {
    return negative ? -0.0 : 0.0;
  }
  if (decimalPoint > kMaxDecimalPoint) {
    return negative ? -std::numeric_limits<double>::infinity()
                    : std::numeric_limits<double>::infinity();
  }

  if (sig.truncated) {
    // Preserve strict inequality past the 768th significant digit without altering any midpoint.
    sig.digits[sig.numDigits++] = 1;
  } else {
    while (sig.numDigits > 0 && sig.digits[sig.numDigits - 1] == 0) {
      --sig.numDigits;
    }
  }

  const std::span<const uint8_t> digits(sig.digits.data(), sig.numDigits);
  const int exp10 = decimalPoint - static_cast<int>(sig.numDigits);
  if (const std::optional<double> fast = TryClingerFastPath(digits, exp10, negative)) {
    return *fast;
  }

  return ConvertDecimalExact(digits, decimalPoint, negative);
}

/**
 * Holds the result of parsing digits from a string.
 */
struct ParseDigitsResult {
  uint64_t value = 0;        ///< Parsed numeric value.
  size_t consumedChars = 0;  ///< The number of characters consumed from the input.
  bool saturated = false;    ///< Further digits exceeded the stored magnitude.
};

/**
 * Helper to parse multiple digits. Saturates if it overflows 64-bit.
 *
 * @param str The string to parse.
 * @return Result structure containing the parsed value and number of characters consumed.
 */
ParseDigitsResult ParseDigitsSaturating(std::string_view str) {
  ParseDigitsResult result;

  // The largest safe place to multiply by 10 without overflow is `UINT64_MAX / 10`.
  static constexpr uint64_t kMaxBeforeMultiply = std::numeric_limits<uint64_t>::max() / 10ULL;
  bool saturated = false;

  for (size_t i = 0; i < str.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(str[i]);
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      break;
    }

    // If about to overflow, saturate the result value
    if (result.value > kMaxBeforeMultiply) {
      saturated = true;
    }

    if (saturated) {
      ++result.consumedChars;
      continue;
    }

    const uint64_t nextVal = result.value * 10ULL + (c - '0');

    // If we detect overflow on addition, saturate
    if (nextVal < result.value) {
      saturated = true;
    } else {
      result.value = nextVal;
    }

    ++result.consumedChars;
  }

  result.saturated = saturated;
  return result;
}

/**
 * Appends the run of decimal digits at the start of \p str to \p significand.
 *
 * @param str The string to parse.
 * @param fraction Whether the digits follow the decimal point.
 * @param significand The significand to extend.
 * @return The number of characters consumed.
 */
size_t AppendDigits(std::string_view str, bool fraction, DecimalSignificand& significand) {
  size_t consumed = 0;
  while (consumed < str.size() && std::isdigit(static_cast<unsigned char>(str[consumed]))) {
    const uint8_t digit = static_cast<uint8_t>(str[consumed] - '0');
    if (significand.numDigits == 0 && digit == 0) {
      if (fraction) {
        ++significand.leadingFractionZeros;
      }
    } else {
      if (!fraction) {
        ++significand.integerSignificantDigits;
      }
      if (significand.numDigits < DecimalSignificand::kMaxDigits) {
        significand.digits[significand.numDigits++] = digit;
      } else if (digit != 0) {
        significand.truncated = true;
      }
    }
    ++consumed;
  }
  return consumed;
}

/// Combines decimal scales before clamping, retaining cancellation for long integer/fraction
/// inputs.
int AdjustExponent(uint64_t magnitude, bool negative, bool overflow, size_t integerDigits,
                   size_t fractionZeros) {
  constexpr uint64_t kLimit = 20000;
  // An exponent beyond uint64_t dominates the digit count of an addressable input string.
  if (overflow) {
    return negative ? -static_cast<int>(kLimit) : static_cast<int>(kLimit);
  }
  const bool adjustmentNegative = fractionZeros > integerDigits;
  const uint64_t adjustment =
      adjustmentNegative ? fractionZeros - integerDigits : integerDigits - fractionZeros;
  if (negative != adjustmentNegative) {
    if (magnitude < adjustment) {
      magnitude = adjustment - magnitude;
      negative = adjustmentNegative;
    } else {
      magnitude -= adjustment;
    }
  } else if (adjustment > std::numeric_limits<uint64_t>::max() - magnitude) {
    magnitude = kLimit;
  } else {
    magnitude += adjustment;
  }
  const int bounded = static_cast<int>(std::min(magnitude, kLimit));
  return negative ? -bounded : bounded;
}

}  // namespace

ParseResult<NumberParser::Result> NumberParser::Parse(std::string_view str, Options options) {
  // Keep an original copy for offset calculations or error messages.
  const std::string_view originalStr = str;

  // If empty => "Unexpected end of string".
  if (str.empty()) {
    return ParseDiagnostic::Error("Failed to parse number: Unexpected end of string",
                                  FileOffset::EndOfString());
  }

  // Short-circuit for "0x" or "0X".
  if (str.size() >= 2 && str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) {
    Result r;
    r.number = 0.0;
    r.consumedChars = 1;  // Only the '0' is consumed
    return r;
  }

  // Detect leading plus or minus. We do *not* finalize that sign consumption unless we find digits,
  // but to match the existing code & partial parse behavior, we'll remove it now and handle empty
  // below.
  const bool foundPlus = (str.front() == '+');
  const bool negative = (str.front() == '-');
  size_t signChars = 0;
  if (foundPlus || negative) {
    signChars = 1;
    str.remove_prefix(1);
  }

  // If we consumed a sign, but there's nothing left => "Unexpected character".
  if (str.empty()) {
    const size_t signPos = originalStr.size() - 1;
    return ParseDiagnostic::Error(
        "Failed to parse number: Unexpected character",
        SourceRange{FileOffset::Offset(signPos), FileOffset::Offset(signPos + 1)});
  }

  // If we removed one sign and now see another => "Invalid sign", e.g. "+-0" or "-+0".
  {
    const bool secondPlus = (str.front() == '+');
    const bool secondMinus = (str.front() == '-');
    if (foundPlus && secondMinus) {
      return ParseDiagnostic::Error("Failed to parse number: Invalid sign",
                                    SourceRange{FileOffset::Offset(0), FileOffset::Offset(2)});
    }
    if (!foundPlus && negative && (secondPlus || secondMinus)) {
      return ParseDiagnostic::Error("Failed to parse number: Invalid sign",
                                    SourceRange{FileOffset::Offset(0), FileOffset::Offset(2)});
    }
  }

  // Check for Inf or NaN (case-insensitive).
  {
    if (StringUtils::StartsWith<StringComparison::IgnoreCase>(str, std::string_view("inf"))) {
      return ParseDiagnostic::Error(
          "Failed to parse number: Not finite",
          SourceRange{FileOffset::Offset(signChars), FileOffset::Offset(signChars + 3)});
    }

    if (StringUtils::StartsWith<StringComparison::IgnoreCase>(str, std::string_view("nan"))) {
      return ParseDiagnostic::Error(
          "Failed to parse number: Not finite",
          SourceRange{FileOffset::Offset(signChars), FileOffset::Offset(signChars + 3)});
    }
  }

  // Parse the integer part
  size_t totalConsumed = signChars;

  // Digits before decimal
  DecimalSignificand significand;
  const size_t integerChars = AppendDigits(str, /*fraction=*/false, significand);
  str.remove_prefix(integerChars);
  totalConsumed += integerChars;

  bool anyDigits = (integerChars > 0);

  // Fraction part, starting with a '.'
  if (!str.empty() && str.front() == '.') {
    // Only consume '.' if there's at least 1 digit after it
    if (str.size() > 1 && std::isdigit(static_cast<unsigned char>(str[1]))) {
      str.remove_prefix(1);
      totalConsumed++;

      const size_t fractionChars = AppendDigits(str, /*fraction=*/true, significand);
      str.remove_prefix(fractionChars);
      totalConsumed += fractionChars;

      assert(fractionChars > 0 && "Fraction parse should consume at least 1 digit");
      anyDigits = true;
    } else {
      // Partial parse => don't consume '.'
    }
  }

  // If no digits at all => error. (Matches tests expecting "Unexpected character" for "+", "-")
  if (!anyDigits) {
    return ParseDiagnostic::Error(
        "Failed to parse number: Unexpected character",
        SourceRange{FileOffset::Offset(signChars), FileOffset::Offset(signChars + 1)});
  }

  // 3) Optionally parse exponent
  // If next char is 'e' or 'E', check if there's a digit after optional sign.
  uint64_t exponentMagnitude = 0;
  bool exponentNegative = false;
  bool exponentOverflow = false;

  if (!str.empty() && (str.front() == 'e' || str.front() == 'E')) {
    // We'll only consume exponent if there's a digit after optional sign.
    if (str.size() > 1) {
      bool expNeg = false;
      bool validExponent = false;
      size_t consumeCount = 1;  // At least consume 'e' if valid

      char nextChar = str[1];
      if (nextChar == '+' || nextChar == '-') {
        // Only accept sign if there's a digit after that
        if (str.size() > 2 && std::isdigit(static_cast<unsigned char>(str[2]))) {
          expNeg = (nextChar == '-');
          consumeCount = 2;  // 'e' + sign
          validExponent = true;
        }
      } else if (std::isdigit(static_cast<unsigned char>(nextChar))) {
        validExponent = true;
      }

      if (validExponent) {
        // Consume 'e' and optional sign
        str.remove_prefix(consumeCount);
        totalConsumed += consumeCount;

        // Parse exponent digits
        const ParseDigitsResult expResult = ParseDigitsSaturating(str);
        str.remove_prefix(expResult.consumedChars);
        totalConsumed += expResult.consumedChars;

        exponentMagnitude = expResult.value;
        exponentNegative = expNeg;
        exponentOverflow = expResult.saturated;
      }
    }
    // else "1e" => partial parse => ignore
  }

  const int decimalPoint =
      AdjustExponent(exponentMagnitude, exponentNegative, exponentOverflow,
                     significand.integerSignificantDigits, significand.leadingFractionZeros);

  // Do the final double computation
  const double finalVal = ConvertDecimalToDouble(significand, decimalPoint, negative);

  assert(!std::isnan(finalVal) && "Final value should not be NaN");

  // If infinite => "Out of range"
  if (!std::isfinite(finalVal)) {
    if (options.forbidOutOfRange) {
      return ParseDiagnostic::Error(
          "Failed to parse number: Out of range",
          SourceRange{FileOffset::Offset(0), FileOffset::Offset(totalConsumed)});
    } else {
      Result r;
      r.number = (finalVal < 0.0) ? -std::numeric_limits<double>::infinity()
                                  : std::numeric_limits<double>::infinity();
      r.consumedChars = totalConsumed;
      return r;
    }
  }

  // Return success
  Result out;
  out.number = finalVal;
  out.consumedChars = totalConsumed;
  return out;
}

}  // namespace donner::parser
