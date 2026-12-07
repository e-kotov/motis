// Experimental floorWalks rule: the walking connectors and direct walks of
// src/accessibility/connectors.cc with the exact osr seconds. The loops are
// copies of compute_connectors and compute_direct; the seconds are read from
// the osr searches get_offsets keeps when given a one_to_many_side, so the
// stock functions are unchanged.

#include "motis/accessibility/experimental.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <variant>

#include "geo/latlng.h"

#include "osr/location.h"
#include "osr/routing/route.h"

#include "utl/verify.h"

#include "motis-api/motis-api.h"
#include "motis/endpoints/one_to_many.h"
#include "motis/endpoints/routing.h"
#include "motis/gbfs/routing_data.h"
#include "motis/osr/one_to_many_searches.h"
#include "motis/rental_options.h"

namespace n = nigiri;

namespace motis::accessibility {

std::vector<std::vector<point_connector_seconds>> compute_connector_seconds(
    ep::routing const& r,
    std::span<place_t const> points,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& params,
    unsigned const n_threads,
    std::chrono::steady_clock::time_point const deadline) {
  auto out = std::vector<std::vector<point_connector_seconds>>(points.size());
  auto next = std::atomic_size_t{0U};
  auto done = std::atomic_size_t{0U};
  auto late = std::atomic_bool{false};
  auto const check = deadline != std::chrono::steady_clock::time_point::max();
  auto worker = [&]() {
    auto gbfs_rd = gbfs::gbfs_routing_data{r.w_, r.l_, std::atomic_load(&r.gbfs_)};
    auto stats = std::map<std::string, std::uint64_t>{};
    for (auto i = next++; i < points.size(); i = next++) {
      if (check && std::chrono::steady_clock::now() >= deadline) {
        late = true;
        break;
      }
      if (check) {
        ++done;
      }
      // Only coordinates: a stop place adds zero-cost equivalent stops that
      // have no osr walk.
      utl::verify(std::holds_alternative<osr::location>(points[i]),
                  "connector seconds need coordinate points");
      auto side = one_to_many_side{};
      auto const offsets = r.get_offsets(
          nullptr, points[i], dir, {api::ModeEnum::WALK}, rental_options{},
          params, api::PedestrianProfileEnum::FOOT,
          api::ElevationCostsEnum::NONE, max, max_matching_distance, gbfs_rd,
          stats, &side);
      auto& c = out[i];
      c.reserve(offsets.size());
      for (auto const& o : offsets) {
        auto seconds = std::int64_t{-1};
        for (auto const& s : side.searches_) {
          if (auto const it = s.dest_idx_.find(o.target());
              it != end(s.dest_idx_)) {
            auto const& p = s.state_->results()[it->second];
            utl::verify(p.has_value(), "kept walk without a path");
            seconds = static_cast<std::int64_t>(p->duration_.count());
            break;
          }
        }
        utl::verify(seconds >= 0, "no kept walk for an offset");
        utl::verify(static_cast<std::int64_t>(o.duration().count()) ==
                        (seconds + 59) / 60,
                    "walk minutes != ceil(seconds / 60)");
        c.push_back({to_idx(o.target()), seconds});
      }
      // per location the shortest walk (its rounded-up minutes are those
      // compute_connectors keeps)
      std::sort(begin(c), end(c), [](auto const& x, auto const& y) {
        return std::pair{x.stop_, x.seconds_} < std::pair{y.stop_, y.seconds_};
      });
      c.erase(std::unique(begin(c), end(c),
                          [](auto const& x, auto const& y) {
                            return x.stop_ == y.stop_;
                          }),
              end(c));
    }
  };
  if (n_threads <= 1U) {
    worker();
  } else {
    auto threads = std::vector<std::thread>{};
    for (auto i = 0U; i != n_threads; ++i) {
      threads.emplace_back(worker);
    }
    for (auto& th : threads) {
      th.join();
    }
  }
  if (late) {
    throw deadline_exceeded{done.load(), points.size()};
  }
  return out;
}

std::vector<std::pair<std::uint32_t, std::int64_t>> compute_direct_seconds(
    ep::routing const& r,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    double const max_seconds,
    double const radius_m,
    double const max_matching_distance,
    osr_parameters const& params) {
  auto out = std::vector<std::pair<std::uint32_t, std::int64_t>>{};
  auto cand = std::vector<std::uint32_t>{};
  auto many = std::vector<osr::location>{};
  for (auto j = 0U; j != dests.size(); ++j) {
    if (geo::distance(origin, dests[j]) <= radius_m) {
      cand.push_back(j);
      many.push_back(osr::location{dests[j], osr::kNoLevel});
    }
  }
  if (many.empty()) {
    return out;
  }
  auto const res = ep::one_to_many_direct(
      r.config_, *r.w_, *r.l_, api::ModeEnum::WALK,
      osr::location{origin, osr::kNoLevel}, many, max_seconds,
      max_matching_distance, osr::direction::kForward, params,
      api::PedestrianProfileEnum::FOOT, api::ElevationCostsEnum::NONE,
      r.elevations_, false);
  for (auto k = 0U; k != res.size(); ++k) {
    if (res[k].duration_.has_value()) {
      out.emplace_back(cand[k], static_cast<std::int64_t>(*res[k].duration_));
    }
  }
  return out;
}

}  // namespace motis::accessibility
