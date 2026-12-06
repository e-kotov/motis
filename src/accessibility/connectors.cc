#include "motis/accessibility/connectors.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>

#include "fmt/core.h"

#include "geo/latlng.h"

#include "osr/location.h"

#include "utl/verify.h"

#include "motis-api/motis-api.h"
#include "motis/endpoints/one_to_many.h"
#include "motis/endpoints/routing.h"
#include "motis/gbfs/routing_data.h"
#include "motis/rental_options.h"

namespace n = nigiri;

namespace motis::accessibility {

csr csr::build(std::vector<connector> const& c,
               std::size_t const n_keys,
               bool const key_is_stop) {
  auto r = csr{};
  r.begin_.assign(n_keys + 1U, 0U);
  for (auto const& x : c) {
    auto const k = key_is_stop ? x.stop_ : x.point_;
    if (k >= n_keys) {
      throw std::runtime_error(
          fmt::format("connector key {} >= {}", k, n_keys));
    }
    ++r.begin_[k + 1U];
  }
  for (auto i = 0U; i != n_keys; ++i) {
    r.begin_[i + 1U] += r.begin_[i];
  }
  r.value_.resize(c.size());
  r.minutes_.resize(c.size());
  auto pos = std::vector<std::uint32_t>(r.begin_.begin(), r.begin_.end() - 1);
  for (auto const& x : c) {
    auto const k = key_is_stop ? x.stop_ : x.point_;
    auto const v = key_is_stop ? x.point_ : x.stop_;
    r.value_[pos[k]] = v;
    r.minutes_[pos[k]] = x.minutes_;
    ++pos[k];
  }
  return r;
}

void csr::sort_by_minutes() {
  auto count = std::vector<std::uint32_t>{};
  auto tmp_v = std::vector<std::uint32_t>{};
  auto tmp_m = std::vector<std::uint16_t>{};
  for (auto k = std::size_t{0U}; k + 1U < begin_.size(); ++k) {
    auto const b = begin_[k];
    auto const e = begin_[k + 1U];
    if (std::is_sorted(begin(minutes_) + b, begin(minutes_) + e)) {
      continue;
    }
    auto const max_m =
        *std::max_element(begin(minutes_) + b, begin(minutes_) + e);
    count.assign(static_cast<std::size_t>(max_m) + 2U, 0U);
    for (auto j = b; j != e; ++j) {
      ++count[minutes_[j] + 1U];
    }
    for (auto m = std::size_t{1U}; m < count.size(); ++m) {
      count[m] += count[m - 1U];
    }
    tmp_v.resize(e - b);
    tmp_m.resize(e - b);
    for (auto j = b; j != e; ++j) {
      auto const pos = count[minutes_[j]]++;
      tmp_v[pos] = value_[j];
      tmp_m[pos] = minutes_[j];
    }
    std::copy(begin(tmp_v), end(tmp_v), begin(value_) + b);
    std::copy(begin(tmp_m), end(tmp_m), begin(minutes_) + b);
  }
}

deadline_exceeded::deadline_exceeded(std::size_t const done,
                                     std::size_t const total)
    : std::runtime_error{fmt::format(
          "deadline passed after {} of {} points", done, total)},
      done_{done},
      total_{total} {}

namespace {

// Calls fn(i, gbfs_rd, stats) for every point index i on `n_threads`
// threads (the calling thread when 1). Each thread checks `deadline` before
// each point; if it has passed, no further point is started and
// deadline_exceeded is thrown once the started points are done.
template <typename Fn>
void for_each_point(ep::routing const& r,
                    std::size_t const n_points,
                    unsigned const n_threads,
                    std::chrono::steady_clock::time_point const deadline,
                    Fn&& fn) {
  auto next = std::atomic_size_t{0U};
  auto done = std::atomic_size_t{0U};
  auto late = std::atomic_bool{false};
  auto const check = deadline != std::chrono::steady_clock::time_point::max();
  auto worker = [&]() {
    auto gbfs_rd = gbfs::gbfs_routing_data{r.w_, r.l_, std::atomic_load(&r.gbfs_)};
    auto stats = std::map<std::string, std::uint64_t>{};
    for (auto i = next++; i < n_points; i = next++) {
      if (check && std::chrono::steady_clock::now() >= deadline) {
        late = true;
        break;
      }
      if (check) {
        ++done;
      }
      fn(i, gbfs_rd, stats);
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
    throw deadline_exceeded{done.load(), n_points};
  }
}

}  // namespace

std::vector<std::vector<point_connector>> compute_connectors(
    ep::routing const& r,
    std::span<place_t const> points,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& params,
    unsigned const n_threads,
    std::chrono::steady_clock::time_point const deadline) {
  auto results = std::vector<std::vector<n::routing::offset>>(points.size());
  for_each_point(r, points.size(), n_threads, deadline,
                 [&](std::size_t const i, auto& gbfs_rd, auto& stats) {
                   results[i] = r.get_offsets(
                       nullptr, points[i], dir, {api::ModeEnum::WALK},
                       rental_options{}, params,
                       api::PedestrianProfileEnum::FOOT,
                       api::ElevationCostsEnum::NONE, max,
                       max_matching_distance, gbfs_rd, stats);
                 });
  auto out = std::vector<std::vector<point_connector>>(points.size());
  for (auto i = 0U; i != points.size(); ++i) {
    auto& sorted = results[i];
    std::sort(begin(sorted), end(sorted), [](auto const& x, auto const& y) {
      return std::pair{to_idx(x.target()), x.duration()} <
             std::pair{to_idx(y.target()), y.duration()};
    });
    auto last = std::numeric_limits<std::uint32_t>::max();
    for (auto const& o : sorted) {
      if (to_idx(o.target()) == last) {
        continue;  // keep the fastest duplicate
      }
      last = to_idx(o.target());
      out[i].push_back({to_idx(o.target()),
                        static_cast<std::uint32_t>(o.duration().count())});
    }
  }
  return out;
}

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
  for_each_point(
      r, points.size(), n_threads, deadline,
      [&](std::size_t const i, auto& gbfs_rd, auto& stats) {
        // Only coordinates: a stop place would add zero-cost equivalent
        // stops that have no osr duration.
        utl::verify(std::holds_alternative<osr::location>(points[i]),
                    "connector seconds need coordinate points");
        auto seconds = std::vector<std::int64_t>{};
        ep::walk_offset_seconds_sink = &seconds;
        auto offsets = std::vector<n::routing::offset>{};
        try {
          offsets = r.get_offsets(nullptr, points[i], dir,
                                  {api::ModeEnum::WALK}, rental_options{},
                                  params, api::PedestrianProfileEnum::FOOT,
                                  api::ElevationCostsEnum::NONE, max,
                                  max_matching_distance, gbfs_rd, stats);
        } catch (...) {
          ep::walk_offset_seconds_sink = nullptr;
          throw;
        }
        ep::walk_offset_seconds_sink = nullptr;
        utl::verify(seconds.size() == offsets.size(),
                    "walk seconds not aligned with the offsets ({} != {})",
                    seconds.size(), offsets.size());
        auto& c = out[i];
        c.reserve(offsets.size());
        for (auto k = 0U; k != offsets.size(); ++k) {
          utl::verify(static_cast<std::int64_t>(offsets[k].duration().count()) ==
                          (seconds[k] + 59) / 60,
                      "walk minutes != ceil(seconds / 60)");
          c.push_back({to_idx(offsets[k].target()), seconds[k]});
        }
        // per location the shortest walk (the rounded-up minutes of the kept
        // entry are those compute_connectors keeps)
        std::sort(begin(c), end(c), [](auto const& x, auto const& y) {
          return std::pair{x.stop_, x.seconds_} < std::pair{y.stop_, y.seconds_};
        });
        c.erase(std::unique(begin(c), end(c),
                            [](auto const& x, auto const& y) {
                              return x.stop_ == y.stop_;
                            }),
                end(c));
      });
  return out;
}

namespace {

// Calls fn(destination, osr seconds) for every destination within `radius_m`
// straight-line distance that stock motis::ep::one_to_many_direct (WALK,
// FOOT) reaches within `max_seconds`, in destination order.
template <typename Fn>
void for_each_direct_walk(ep::routing const& r,
                          geo::latlng const& origin,
                          std::span<geo::latlng const> dests,
                          double const max_seconds,
                          double const radius_m,
                          double const max_matching_distance,
                          osr_parameters const& params,
                          Fn&& fn) {
  auto cand = std::vector<std::uint32_t>{};
  auto many = std::vector<osr::location>{};
  for (auto j = 0U; j != dests.size(); ++j) {
    if (geo::distance(origin, dests[j]) <= radius_m) {
      cand.push_back(j);
      many.push_back(osr::location{dests[j], osr::kNoLevel});
    }
  }
  if (many.empty()) {
    return;
  }
  auto const res = ep::one_to_many_direct(
      r.config_, *r.w_, *r.l_, api::ModeEnum::WALK,
      osr::location{origin, osr::kNoLevel}, many, max_seconds,
      max_matching_distance, osr::direction::kForward, params,
      api::PedestrianProfileEnum::FOOT, api::ElevationCostsEnum::NONE,
      r.elevations_, false);
  for (auto k = 0U; k != res.size(); ++k) {
    if (res[k].duration_.has_value()) {
      fn(cand[k], *res[k].duration_);
    }
  }
}

}  // namespace

std::vector<std::pair<std::uint32_t, std::uint16_t>> compute_direct(
    ep::routing const& r,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    double const max_seconds,
    double const radius_m,
    double const max_matching_distance,
    osr_parameters const& params) {
  auto out = std::vector<std::pair<std::uint32_t, std::uint16_t>>{};
  for_each_direct_walk(
      r, origin, dests, max_seconds, radius_m, max_matching_distance, params,
      [&](std::uint32_t const d, double const seconds) {
        out.emplace_back(d,
                         static_cast<std::uint16_t>(std::ceil(seconds / 60.0)));
      });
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
  for_each_direct_walk(
      r, origin, dests, max_seconds, radius_m, max_matching_distance, params,
      [&](std::uint32_t const d, double const seconds) {
        out.emplace_back(d, static_cast<std::int64_t>(seconds));
      });
  return out;
}

}  // namespace motis::accessibility
