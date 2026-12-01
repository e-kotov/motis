#pragma once

#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "geo/latlng.h"

#include "motis/accessibility/connectors.h"

namespace motis::accessibility {

// An ordered destination set prepared once per walking setting: its egress
// walks as a CSR by timetable location (entries sorted by minutes, ready for
// the egress loop) plus optional opportunity weights.
struct destination_set {
  std::size_t bytes() const;
  // Same destinations, order, effective settings and weights.
  bool same_content(destination_set const&) const;

  std::string id_;
  std::uint64_t hash_{};
  std::vector<geo::latlng> coords_;
  float pedestrian_speed_{};
  double max_matching_distance_{};
  std::int64_t max_post_transit_seconds_{};
  std::vector<std::string> opportunity_names_;
  std::vector<std::vector<double>> opportunities_;

  csr egress_;
  std::uint64_t n_egress_stops_{};
  std::uint32_t without_egress_{};
  double prepare_ms_{};
};

// Content hash of a set (FNV-1a 64 over the destinations, the effective
// walking settings, the weights and the timetable size) as used for its id.
std::uint64_t content_hash(destination_set const&, std::uint64_t data_salt);

// In-memory store of prepared sets, bounded by the number of sets and the
// total number of destinations; the least recently used set is evicted first.
// Thread-safe. A set held by a running request stays alive after eviction.
struct destination_store {
  destination_store(unsigned max_sets, std::uint64_t max_destinations)
      : max_sets_{max_sets}, max_destinations_{max_destinations} {}

  std::shared_ptr<destination_set const> get(std::string const& id);

  // Returns the stored set with the same id and content if there is one
  // (second = true), else stores `s` (evicting as needed) and returns it.
  std::pair<std::shared_ptr<destination_set const>, bool> put(
      std::shared_ptr<destination_set const> s);

  struct listing {
    std::vector<std::shared_ptr<destination_set const>> sets_;
    std::uint64_t stored_destinations_{};
  };
  listing list() const;

  unsigned max_sets_;
  std::uint64_t max_destinations_;

private:
  mutable std::mutex mutex_;
  std::list<std::shared_ptr<destination_set const>> lru_;  // front: newest
  std::uint64_t stored_destinations_{};
};

}  // namespace motis::accessibility
