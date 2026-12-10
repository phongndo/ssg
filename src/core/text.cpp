#include "core/text.hpp"

#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include <cstdint>
#include <cstring>

namespace ssg {
namespace {

// Returns the length (1..4) of the valid UTF-8 sequence at data[i], or 0 if invalid.
inline std::size_t utf8_multibyte_len(const unsigned char* data, std::size_t size, std::size_t i) noexcept {
  unsigned char c = data[i];
  if (c < 0xC2) return 0;  // 0x80..0xBF stray continuation, 0xC0..0xC1 overlong
  if (c < 0xE0) {
    if (i + 2 > size || (data[i + 1] & 0xC0) != 0x80) return 0;
    return 2;
  }
  if (c < 0xF0) {
    if (i + 3 > size) return 0;
    unsigned char c1 = data[i + 1];
    unsigned char c2 = data[i + 2];
    if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return 0;
    if (c == 0xE0 && c1 < 0xA0) return 0;   // overlong
    if (c == 0xED && c1 >= 0xA0) return 0;  // UTF-16 surrogates U+D800..U+DFFF
    return 3;
  }
  if (c <= 0xF4) {
    if (i + 4 > size) return 0;
    unsigned char c1 = data[i + 1];
    unsigned char c2 = data[i + 2];
    unsigned char c3 = data[i + 3];
    if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return 0;
    if (c == 0xF0 && c1 < 0x90) return 0;   // overlong
    if (c == 0xF4 && c1 >= 0x90) return 0;  // > U+10FFFF
    return 4;
  }
  return 0;
}

inline std::size_t skip_ascii(const unsigned char* data, std::size_t size, std::size_t i) noexcept {
#ifdef __aarch64__
  while (i + 64 <= size) {
    uint8x16_t v0 = vld1q_u8(data + i);
    uint8x16_t v1 = vld1q_u8(data + i + 16);
    uint8x16_t v2 = vld1q_u8(data + i + 32);
    uint8x16_t v3 = vld1q_u8(data + i + 48);
    uint8x16_t o = vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3));
    if (vmaxvq_u8(o) >= 0x80) break;
    i += 64;
  }
  while (i + 16 <= size) {
    uint8x16_t v = vld1q_u8(data + i);
    if (vmaxvq_u8(v) >= 0x80) break;
    i += 16;
  }
#endif
  while (i + 8 <= size) {
    std::uint64_t word = 0;
    std::memcpy(&word, data + i, sizeof word);
    if ((word & 0x8080808080808080ULL) != 0) break;
    i += 8;
  }
  while (i < size && data[i] < 0x80) ++i;
  return i;
}

// Returns the byte offset of the first invalid UTF-8 byte, or text.size() if all valid.
std::size_t first_invalid_utf8(std::string_view text) noexcept {
  const auto* data = reinterpret_cast<const unsigned char*>(text.data());
  const std::size_t size = text.size();
  std::size_t i = skip_ascii(data, size, 0);
  while (i < size) {
    unsigned char c = data[i];
    if (c < 0x80) {
      ++i;
      // Avoid NEON/SWAR setup for 1-3 byte ASCII gaps between multi-byte chars.
      if (i + 3 < size && (data[i] | data[i + 1] | data[i + 2]) < 0x80) {
        i = skip_ascii(data, size, i + 3);
      } else {
        while (i < size && data[i] < 0x80) ++i;
      }
      continue;
    }
    std::size_t len = utf8_multibyte_len(data, size, i);
    if (len == 0) return i;
    i += len;
  }
  return size;
}

std::string fix_from(std::string_view text, std::size_t first_bad) {
  constexpr std::string_view kReplacement = "\xEF\xBF\xBD";
  const auto* data = reinterpret_cast<const unsigned char*>(text.data());
  const std::size_t size = text.size();
  std::string out;
  out.reserve(size + 16);
  out.append(text.substr(0, first_bad));
  out.append(kReplacement);
  std::size_t i = first_bad + 1;
  std::size_t chunk_start = i;
  while (i < size) {
    if (data[i] < 0x80) {
      i = skip_ascii(data, size, i);
      continue;
    }
    std::size_t len = utf8_multibyte_len(data, size, i);
    if (len != 0) {
      i += len;
    } else {
      if (i > chunk_start) out.append(text.data() + chunk_start, i - chunk_start);
      out.append(kReplacement);
      ++i;
      chunk_start = i;
    }
  }
  if (size > chunk_start) out.append(text.data() + chunk_start, size - chunk_start);
  return out;
}

}  // namespace

std::string valid_utf8(std::string_view text) {
  std::size_t bad = first_invalid_utf8(text);
  if (bad == text.size()) return std::string(text);
  return fix_from(text, bad);
}

void ensure_valid_utf8(std::string& text) {
  std::size_t bad = first_invalid_utf8(text);
  if (bad != text.size()) text = fix_from(text, bad);
}

bool is_valid_utf8(std::string_view text) noexcept {
  return first_invalid_utf8(text) == text.size();
}

}  // namespace ssg
