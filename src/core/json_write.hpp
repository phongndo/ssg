#pragma once

// Fast, cursor-based JSON writer that escapes all control characters (< 0x20)
// and uses integer fast-paths + NEON scanning for long strings.

#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "core/text.hpp"

namespace ssg {

class JsonWriter {
 public:
  explicit JsonWriter(std::size_t reserve_bytes = 128) {
    out_.resize(reserve_bytes > 0 ? reserve_bytes : 128);
    p_ = out_.data();
    end_ = p_ + out_.size();
  }

  bool has_invalid_utf8() const noexcept { return invalid_utf8_; }

  std::string take() noexcept {
    out_.resize(static_cast<std::size_t>(p_ - out_.data()));
    return std::move(out_);
  }

  void ensure(std::size_t need) {
    if (static_cast<std::size_t>(end_ - p_) >= need) [[likely]]
      return;
    grow(need);
  }

  void raw(std::string_view sv) {
    ensure(sv.size());
    std::memcpy(p_, sv.data(), sv.size());
    p_ += sv.size();
  }

  void raw_checked(std::string_view sv) {
    raw(sv);
    if (!invalid_utf8_) {
      unsigned char or_acc = 0;
      for (char c : sv) or_acc |= static_cast<unsigned char>(c);
      if (or_acc >= 0x80 && !is_valid_utf8(sv)) [[unlikely]]
        invalid_utf8_ = true;
    }
  }

  // Write a known-ASCII unescaped string wrapped in JSON quotes.
  void ascii_string(std::string_view sv) {
    ensure(sv.size() + 2);
    *p_++ = '"';
    std::memcpy(p_, sv.data(), sv.size());
    p_ += sv.size();
    *p_++ = '"';
  }

  template <std::size_t N>
  void lit(const char (&s)[N]) {
    ensure(N - 1);
    std::memcpy(p_, s, N - 1);
    p_ += N - 1;
  }

  void ch(char c) {
    ensure(1);
    *p_++ = c;
  }

  void boolean(bool b) {
    if (b) {
      lit("true");
    } else {
      lit("false");
    }
  }

  template <class Int>
  void integer(Int value) {
    ensure(24);
    if constexpr (std::is_signed_v<Int>) {
      using U = std::make_unsigned_t<Int>;
      U u = 0;
      if (value < 0) {
        *p_++ = '-';
        u = U{0} - static_cast<U>(value);
      } else {
        u = static_cast<U>(value);
      }
      write_uint(u);
    } else {
      write_uint(value);
    }
  }

  void number(double value) {
    if (!std::isfinite(value)) [[unlikely]] {
      lit("null");
      return;
    }
    // Fast path for exact integer-valued doubles (the common case for window frames).
    if (value >= -9007199254740992.0 && value <= 9007199254740992.0) {
      auto iv = static_cast<std::int64_t>(value);
      if (static_cast<double>(iv) == value) {
        integer(iv);
        return;
      }
    }
    ensure(48);
    auto [ptr, ec] = std::to_chars(p_, p_ + 48, value);
    if (ec == std::errc{}) p_ = ptr;
  }

  void string(std::string_view sv) {
    const char* data = sv.data();
    const std::size_t size = sv.size();
    ensure(size + 2);
    *p_++ = '"';

    bool has_high = false;
    std::size_t i = 0;
    while (i < size) {
      std::size_t start = i;
#ifdef __aarch64__
      if (size - i >= 16) {
        const uint8x16_t v20 = vdupq_n_u8(0x20);
        const uint8x16_t vquot = vdupq_n_u8('"');
        const uint8x16_t vbs = vdupq_n_u8('\\');
        uint8x16_t high = vdupq_n_u8(0);
        while (i + 16 <= size) {
          uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + i));
          uint8x16_t bad = vorrq_u8(vcltq_u8(v, v20), vorrq_u8(vceqq_u8(v, vquot), vceqq_u8(v, vbs)));
          if (vmaxvq_u8(bad) != 0) break;
          high = vorrq_u8(high, v);
          i += 16;
        }
        if (vmaxvq_u8(high) >= 0x80) has_high = true;
      }
#endif
      unsigned char or_acc = 0;
      while (i < size) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (c < 0x20 || c == '"' || c == '\\') break;
        or_acc |= c;
        ++i;
      }
      if (or_acc >= 0x80) has_high = true;
      std::size_t clean = i - start;
      if (clean == size) {
        std::memcpy(p_, data, size);
        p_ += size;
        *p_++ = '"';
        if (has_high && !invalid_utf8_ && !is_valid_utf8(sv)) [[unlikely]]
          invalid_utf8_ = true;
        return;
      }
      if (clean > 0) {
        ensure(clean + 8);
        std::memcpy(p_, data + start, clean);
        p_ += clean;
      }
      if (i >= size) break;

      ensure(8);
      unsigned char c = static_cast<unsigned char>(data[i++]);
      switch (c) {
        case '"':
          *p_++ = '\\';
          *p_++ = '"';
          break;
        case '\\':
          *p_++ = '\\';
          *p_++ = '\\';
          break;
        case '\b':
          *p_++ = '\\';
          *p_++ = 'b';
          break;
        case '\f':
          *p_++ = '\\';
          *p_++ = 'f';
          break;
        case '\n':
          *p_++ = '\\';
          *p_++ = 'n';
          break;
        case '\r':
          *p_++ = '\\';
          *p_++ = 'r';
          break;
        case '\t':
          *p_++ = '\\';
          *p_++ = 't';
          break;
        default: {
          static constexpr char kHex[] = "0123456789abcdef";
          p_[0] = '\\';
          p_[1] = 'u';
          p_[2] = '0';
          p_[3] = '0';
          p_[4] = kHex[(c >> 4) & 0xF];
          p_[5] = kHex[c & 0xF];
          p_ += 6;
          break;
        }
      }
    }
    ensure(1);
    *p_++ = '"';
    if (has_high && !invalid_utf8_ && !is_valid_utf8(sv)) [[unlikely]]
      invalid_utf8_ = true;
  }

 private:
  template <class U>
  void write_uint(U v) noexcept {
    static constexpr char kDigits[201] =
        "0001020304050607080910111213141516171819"
        "2021222324252627282930313233343536373839"
        "4041424344454647484950515253545556575859"
        "6061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    if (v < 10) {
      *p_++ = static_cast<char>('0' + v);
      return;
    }
    if (v < 100) {
      std::memcpy(p_, kDigits + v * 2, 2);
      p_ += 2;
      return;
    }
    char tmp[24];
    char* t = tmp + sizeof tmp;
    while (v >= 100) {
      auto rem = static_cast<std::size_t>(v % 100) * 2;
      v /= 100;
      t -= 2;
      t[0] = kDigits[rem];
      t[1] = kDigits[rem + 1];
    }
    if (v < 10) {
      *--t = static_cast<char>('0' + v);
    } else {
      t -= 2;
      t[0] = kDigits[v * 2];
      t[1] = kDigits[v * 2 + 1];
    }
    std::size_t len = static_cast<std::size_t>((tmp + sizeof tmp) - t);
    std::memcpy(p_, t, len);
    p_ += len;
  }

  [[gnu::noinline]] void grow(std::size_t need) {
    std::size_t used = static_cast<std::size_t>(p_ - out_.data());
    std::size_t cap = std::max(out_.size() * 2, used + need + 64);
    out_.resize(cap);
    p_ = out_.data() + used;
    end_ = out_.data() + out_.size();
  }

  std::string out_;
  char* p_ = nullptr;
  char* end_ = nullptr;
  bool invalid_utf8_ = false;
};

}  // namespace ssg
