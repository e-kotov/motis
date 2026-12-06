#pragma once

// Per-destination travel-time histograms over the departure iterations of one
// origin (route --histograms). Standard library only, so that a small driver
// can test the encoding without the routing dependencies.
//
// Semantics (cf. Conveyal R5 TravelTimeResult.recordHistogramIfEnabled): every
// iteration's travel time to a destination is counted in the bin of its whole
// minute, before any percentile is taken; unreached iterations are not counted.
// Reached times lie in 0..cap (the cap is inclusive), so there are cap + 1
// bins.
//
// File (little-endian, no padding):
//   header, 32 bytes: char[8] "VRHISTO1", u32 version 1, u32 n_dests,
//     u32 n_iterations, u32 cap_minutes, u32 n_bins (= cap + 1), u32 reserved 0
//   per origin, in completion order:
//     u32 origin, u32 n_iterations (the denominator), u32 n_dests,
//     u32 n_rows, then n_rows rows in ascending destination order:
//       u32 dest, u16 first_bin, u16 n_counts, u16 counts[n_counts]
//   A row covers the bins first_bin .. first_bin + n_counts - 1; its first and
//   last counts are non-zero. Only destinations reached in at least one
//   iteration have a row. Unreached iterations of a destination =
//   n_iterations - sum(counts); a destination without a row was never reached.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace histograms {

constexpr auto kMagic =
    std::array<char, 8>{'V', 'R', 'H', 'I', 'S', 'T', 'O', '1'};
constexpr auto kVersion = std::uint32_t{1U};
constexpr auto kHeaderBytes = std::size_t{32U};
constexpr auto kMaxIterations =
    std::uint32_t{std::numeric_limits<std::uint16_t>::max()};

inline void put_u32(std::string& out, std::uint32_t const v) {
  char b[4];
  std::memcpy(b, &v, 4U);
  out.append(b, 4U);
}

inline void put_u16(std::string& out, std::uint16_t const v) {
  char b[2];
  std::memcpy(b, &v, 2U);
  out.append(b, 2U);
}

inline std::string file_header(std::uint32_t const n_dests,
                               std::uint32_t const n_iterations,
                               std::uint32_t const cap) {
  auto h = std::string{kMagic.data(), kMagic.size()};
  put_u32(h, kVersion);
  put_u32(h, n_dests);
  put_u32(h, n_iterations);
  put_u32(h, cap);
  put_u32(h, cap + 1U);
  put_u32(h, 0U);
  return h;
}

// Reusable per-thread buffer: one count per bin, zero between destinations.
struct scratch {
  std::vector<std::uint32_t> counts_;
};

// Appends the record of one origin to `out`. buf holds n_iterations x n_dests
// travel minutes, iteration-major; `unreachable` marks an unreached iteration.
// Every other value must be at most `cap`.
template <typename T>
void encode_origin(std::uint32_t const origin,
                   T const* buf,
                   std::uint32_t const n_iterations,
                   std::uint32_t const n_dests,
                   T const unreachable,
                   std::uint32_t const cap,
                   scratch& s,
                   std::string& out) {
  if (n_iterations > kMaxIterations) {
    throw std::runtime_error("histograms: more than 65535 iterations");
  }
  s.counts_.assign(static_cast<std::size_t>(cap) + 1U, 0U);
  auto const start = out.size();
  put_u32(out, origin);
  put_u32(out, n_iterations);
  put_u32(out, n_dests);
  put_u32(out, 0U);  // n_rows, patched below
  auto n_rows = std::uint32_t{0U};
  for (auto d = 0U; d != n_dests; ++d) {
    auto lo = std::numeric_limits<std::uint32_t>::max();
    auto hi = std::uint32_t{0U};
    for (auto i = 0U; i != n_iterations; ++i) {
      auto const v = buf[static_cast<std::size_t>(i) * n_dests + d];
      if (v == unreachable) {
        continue;
      }
      auto const m = static_cast<std::uint32_t>(v);
      if (m > cap) {
        throw std::runtime_error("histograms: travel time above the cap");
      }
      ++s.counts_[m];
      lo = std::min(lo, m);
      hi = std::max(hi, m);
    }
    if (lo > hi) {
      continue;  // never reached: no row
    }
    put_u32(out, d);
    put_u16(out, static_cast<std::uint16_t>(lo));
    put_u16(out, static_cast<std::uint16_t>(hi - lo + 1U));
    for (auto m = lo; m <= hi; ++m) {
      put_u16(out, static_cast<std::uint16_t>(s.counts_[m]));
      s.counts_[m] = 0U;
    }
    ++n_rows;
  }
  std::memcpy(out.data() + start + 12U, &n_rows, 4U);
}

// Fixture input for `histogram-fixture` (tests): whitespace-separated tokens
//   cap C  iterations I  dests D  ("#" starts a comment)
//   then per origin: origin O, followed by lines "d t_0 .. t_{I-1}" with
//   whole minutes 0..C or "-" for an unreached iteration.
// Destinations without a line are unreached in every iteration. Each origin
// goes through encode_origin with the buffer type `route` uses for the cap
// (u8 for C <= 253, else u16). Returns the complete file.
inline std::string encode_fixture(std::string const& text) {
  auto stripped = std::string{};  // "#" starts a comment up to the line end
  for (auto comment = false; auto const c : text) {
    comment = c == '#' || (comment && c != '\n');
    stripped += comment ? ' ' : c;
  }
  auto in = std::istringstream{stripped};
  auto tok = std::string{};
  auto const expect = [&](char const* name) {
    if (!(in >> tok) || tok != name) {
      throw std::runtime_error(std::string{"fixture: expected "} + name);
    }
    auto v = std::int64_t{};
    if (!(in >> v) || v < 0 || v > std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error(std::string{"fixture: bad "} + name);
    }
    return static_cast<std::uint32_t>(v);
  };
  auto const cap = expect("cap");
  auto const n_it = expect("iterations");
  auto const n_dests = expect("dests");
  if (cap > 1440U || n_it == 0U || n_it > kMaxIterations) {
    throw std::runtime_error(
        "fixture: cap must be <= 1440, iterations in 1..65535");
  }
  auto out = file_header(n_dests, n_it, cap);
  auto s = scratch{};
  auto const run = [&](auto const type_tag) {
    using T = std::decay_t<decltype(type_tag)>;
    constexpr auto kUnreachable = std::numeric_limits<T>::max();
    auto buf = std::vector<T>{};
    auto origin = std::int64_t{-1};
    auto const flush = [&]() {
      if (origin >= 0) {
        encode_origin(static_cast<std::uint32_t>(origin), buf.data(), n_it,
                      n_dests, kUnreachable, cap, s, out);
      }
    };
    while (in >> tok) {
      if (tok == "origin") {
        flush();
        if (!(in >> origin) || origin < 0 ||
            origin > std::numeric_limits<std::uint32_t>::max()) {
          throw std::runtime_error("fixture: origin must be in 0..2^32-1");
        }
        buf.assign(static_cast<std::size_t>(n_it) * n_dests, kUnreachable);
        continue;
      }
      if (origin < 0) {
        throw std::runtime_error("fixture: destination before origin");
      }
      auto const d = std::stoll(tok);
      if (d < 0 || d >= static_cast<std::int64_t>(n_dests)) {
        throw std::runtime_error("fixture: destination out of range");
      }
      for (auto i = 0U; i != n_it; ++i) {
        if (!(in >> tok)) {
          throw std::runtime_error("fixture: short destination line");
        }
        if (tok == "-") {
          continue;
        }
        auto const m = std::stoll(tok);
        if (m < 0 || m > static_cast<std::int64_t>(cap)) {
          throw std::runtime_error("fixture: minutes outside 0..cap");
        }
        buf[static_cast<std::size_t>(i) * n_dests +
            static_cast<std::size_t>(d)] = static_cast<T>(m);
      }
    }
    flush();
  };
  if (cap > 253U) {
    run(std::uint16_t{});
  } else {
    run(std::uint8_t{});
  }
  return out;
}

}  // namespace histograms
