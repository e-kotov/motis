#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

// r5r-style travel time percentiles and accessibility. Ports of Conveyal R5
// (github.com/conveyal/r5, dev 500ce263, 2026-11-11):
// analyst/TravelTimeReducer.java (percentiles, accessibility accumulation) and
// analyst/decay/*.java. Inputs here are whole minutes (Nigiri resolution)
// passed to the R5 formulas as seconds (60 * minutes). R5 evaluates exp/log
// with FastMath; std::exp / std::log may differ in the last bit.
namespace motis::accessibility {

namespace r5 {

constexpr auto kUnreached = std::numeric_limits<std::int32_t>::max();
constexpr auto kTwoHours = 2 * 60 * 60;
constexpr auto kZeroEpsilon = 0.001;

// TravelTimeReducer.findPercentileIndex, (int) ceil(p / 100 * n) - 1: the
// smallest value such that no more than p % of the sorted list is below it
// (non-interpolated). Percentiles are integers 1..100 (R5's task.percentiles
// is an int[]); the rank is computed in exact integer arithmetic,
// ceil(p * n / 100) = (p * n + 99) / 100, so that it cannot drift on exact
// boundaries (in doubles 7 / 100.0 * 100 > 7).
inline int percentile_index(int const n, int const p) {
  return (p * n + 99) / 100 - 1;
}

struct decay {
  enum class kind {
    kStep,
    kLinear,
    kExponential,
    kFixedExponential,
    kLogistic
  } kind_;
  int width_seconds_{}, half_width_seconds_{};
  std::vector<double> linear_table_;
  double decay_constant_{};
  double sd_seconds_{};

  static decay parse(std::string const& spec);
  double weight(int cutoff, int t) const;
  // DecayFunction.reachesZeroAt (step / linear override; others bisect).
  int reaches_zero_at(int cutoff) const;
};

}  // namespace r5

// Strictly increasing, unique integers in [lo, hi] from a comma-separated
// list; errors name the option `--<name>`.
std::vector<int> parse_strictly_increasing(std::string const& spec,
                                           int lo,
                                           int hi,
                                           std::string_view name);

// The same check for an already parsed list.
void check_strictly_increasing(std::vector<int> const&,
                               int lo,
                               int hi,
                               std::string_view name);

// r5r-style outputs of one departure window, per origin. For each destination
// its per-departure travel times (seconds, unreached last) are sorted, the
// percentiles taken, then opportunities accumulated with the decay function in
// destination order (as TravelTimeReducer does). Stateless after
// construction: one reducer may serve many threads.
struct r5r_reducer {
  r5r_reducer(std::uint32_t n_dests,
              std::uint32_t n_deps,
              std::vector<int> percentiles,
              std::vector<int> cutoffs_min,
              std::string const& decay_spec,
              std::vector<std::vector<double>> opportunities,
              std::vector<std::string> opportunity_names);

  std::size_t n_percentiles() const { return percentiles_.size(); }
  std::size_t n_acc_values() const {
    return opportunities_.size() * percentiles_.size() * cutoffs_min_.size();
  }

  // buf: n_deps x n_dests travel minutes (departure-major), `unreachable` =
  // none. ttm: [dest][percentile] minutes, 65535 = not reached within the cap
  // at that percentile. acc: [opportunity][percentile][cutoff].
  template <typename T>
  void reduce(T const* buf,
              T const unreachable,
              std::vector<std::uint16_t>& ttm,
              std::vector<double>& acc) const {
    auto const n_p = percentiles_.size();
    ttm.assign(static_cast<std::size_t>(n_dests_) * n_p, 0U);
    acc.assign(opportunities_.size() * n_p * cutoffs_min_.size(), 0.0);
    auto times = std::vector<std::int32_t>(n_deps_);
    auto pt = std::vector<std::int32_t>(n_p);
    for (auto d = 0U; d != n_dests_; ++d) {
      for (auto di = 0U; di != n_deps_; ++di) {
        auto const v = buf[static_cast<std::size_t>(di) * n_dests_ + d];
        times[di] = v == unreachable ? r5::kUnreached
                                     : static_cast<std::int32_t>(v) * 60;
      }
      std::sort(begin(times), end(times));
      for (auto pi = 0U; pi != n_p; ++pi) {
        pt[pi] = times[static_cast<std::size_t>(pct_idx_[pi])];
        ttm[static_cast<std::size_t>(d) * n_p + pi] =
            pt[pi] == r5::kUnreached ? std::uint16_t{0xFFFFU}
                                     : static_cast<std::uint16_t>(pt[pi] / 60);
      }
      for (auto oi = 0U; oi != opportunities_.size(); ++oi) {
        auto const count = opportunities_[oi][d];
        if (!(count > 0)) {
          continue;
        }
        for (auto pi = 0U; pi != n_p; ++pi) {
          auto const t = pt[pi];
          if (t == r5::kUnreached) {
            continue;  // this percentile only; the others are independent
          }
          for (auto ci = static_cast<int>(cutoffs_min_.size()) - 1; ci >= 0;
               --ci) {
            if (t >= zero_points_[static_cast<std::size_t>(ci)]) {
              break;
            }
            auto const w = decay_.weight(
                cutoffs_min_[static_cast<std::size_t>(ci)] * 60, t);
            if (w > 0) {
              acc[(oi * n_p + pi) * cutoffs_min_.size() +
                  static_cast<std::size_t>(ci)] += count * w;
            }
          }
        }
      }
    }
  }

  std::uint32_t n_dests_, n_deps_;
  std::vector<int> percentiles_, cutoffs_min_;
  r5::decay decay_;
  std::vector<std::vector<double>> opportunities_;
  std::vector<std::string> opportunity_names_;
  std::vector<int> pct_idx_, zero_points_;
};

}  // namespace motis::accessibility
