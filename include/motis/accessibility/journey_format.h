#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace motis::accessibility {

// --journeys-format binary (README "Journey file format"): the rows of the
// CSV, each CSV field an integer in the same order, after a one-byte tag that
// stands for the text around them. A header, then the records, then an end
// record that counts them, so a file cut anywhere is detected.
constexpr auto kJourneyMagic = std::string_view{"VRJOURNY"};
constexpr auto kJourneyVersion = std::uint32_t{1U};
constexpr auto kJourneyHeaderBytes = std::size_t{16U};
constexpr auto kJourneyEnd = 'Z';
constexpr auto kJourneyCsvHeader =
    std::string_view{"origin,dest,dep_unix_minutes,minutes,transfers,legs\n"};

// Fixed-width unsigned integer, little-endian.
template <typename U>
void put_le(std::string& out, U const v) {
  static_assert(std::is_unsigned_v<U>);
  for (auto i = 0U; i != sizeof(U); ++i) {
    out.push_back(static_cast<char>((v >> (8U * i)) & 0xFFU));
  }
}

// Zigzag LEB128: v -> (v << 1) ^ (v >> 63), seven bits per byte, least
// significant first, bit 7 set on all but the last byte.
template <typename I>
void put_varint(std::string& out, I const input) {
  static_assert(std::is_integral_v<I> && sizeof(I) <= 8U &&
                !(std::is_unsigned_v<I> && sizeof(I) == 8U));
  auto const v = static_cast<std::int64_t>(input);
  auto u = (static_cast<std::uint64_t>(v) << 1U) ^
           static_cast<std::uint64_t>(v >> 63);
  auto buf = std::array<char, 10>{};
  auto n = 0U;
  while (u >= 0x80U) {
    buf[n++] = static_cast<char>((u & 0x7FU) | 0x80U);
    u >>= 7U;
  }
  buf[n++] = static_cast<char>(u);
  out.append(buf.data(), n);
}

inline std::string journey_file_header() {
  auto h = std::string{kJourneyMagic};
  put_le(h, kJourneyVersion);
  put_le(h, std::uint32_t{0U});  // reserved
  return h;
}

inline std::string journey_file_end(std::uint64_t const rows,
                             std::uint64_t const payload_bytes) {
  auto z = std::string(1U, kJourneyEnd);
  put_le(z, rows);
  put_le(z, payload_bytes);
  return z;
}

}  // namespace motis::accessibility
