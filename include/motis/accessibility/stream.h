#pragma once

#include <cstdint>

// Cell codes and the VRTTMATX stream header shared by the motis-accessibility
// CLI and the accessibility server endpoint (see tools/accessibility/README.md).
namespace motis::accessibility {

constexpr auto kFormatVersion = std::uint32_t{1U};
// --stream-encoding sparse: version 2, per record a dense or a bitmap payload.
constexpr auto kSparseFormatVersion = std::uint32_t{2U};
constexpr auto kRecordDense = std::uint8_t{0U};
constexpr auto kRecordBitmap = std::uint8_t{1U};
constexpr auto kUnreachable = std::uint8_t{255U};
constexpr auto kUnreachable16 = std::uint16_t{0xFFFFU};
constexpr auto kMaxCap = 1440U;  // u16 path; one day
constexpr auto kDirectWalk = std::uint8_t{254U};
constexpr auto kWalkViaStop =
    std::uint8_t{253U};  // round-0 egress (no vehicle)
constexpr auto kNoStop = std::uint32_t{0xFFFFFFFFU};

struct stream_header {
  char magic_[8]{'V', 'R', 'T', 'T', 'M', 'A', 'T', 'X'};
  std::uint32_t version_{kFormatVersion};
  std::uint32_t n_origins_total_{};
  std::uint32_t n_dests_{};
  std::uint32_t n_departures_{};
  std::uint32_t origin_from_{};
  std::uint32_t origin_to_{};
  std::uint16_t max_travel_minutes_{};
  std::uint8_t
      flags_{};  // bit0 transfers, bit1 egress-stop, bit2 u16 travel times
  std::uint8_t target_{};  // 0: destinations, 1: stops
  std::uint32_t reserved_[5]{};
};
static_assert(sizeof(stream_header) == 56);

}  // namespace motis::accessibility
