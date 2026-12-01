#include "motis/accessibility/r5r.h"

#include <charconv>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <system_error>

#include "fmt/core.h"

namespace motis::accessibility {

namespace r5 {

decay decay::parse(std::string const& spec) {
  auto d = decay{};
  auto const colon = spec.find(':');
  auto const name = spec.substr(0, colon);
  auto const param =
      colon == std::string::npos ? std::string{} : spec.substr(colon + 1);
  if (name == "step") {
    d.kind_ = kind::kStep;
  } else if (name == "linear") {  // linear:WIDTH_MINUTES, 0 <= W < 60
    d.kind_ = kind::kLinear;
    auto const w = std::stoi(param);
    if (w < 0 || w >= 60) {
      throw std::runtime_error("linear decay width must be in [0, 60) minutes");
    }
    d.width_seconds_ = w * 60;
    d.half_width_seconds_ = d.width_seconds_ / 2;
    for (auto s = 0; s < d.width_seconds_; ++s) {
      d.linear_table_.push_back(1 - ((s + 0.5) / d.width_seconds_));
    }
  } else if (name == "exponential") {  // half-life = cutoff
    d.kind_ = kind::kExponential;
  } else if (name == "fixed-exponential") {  // fixed-exponential:K, per
                                             // second, 0 < K < 1
    d.kind_ = kind::kFixedExponential;
    d.decay_constant_ = std::stod(param);
    if (!(d.decay_constant_ > 0 && d.decay_constant_ < 1)) {
      throw std::runtime_error(
          "fixed-exponential decay constant must be in (0, 1)");
    }
  } else if (name == "logistic") {  // logistic:SD_MINUTES
    d.kind_ = kind::kLogistic;
    d.sd_seconds_ = std::stod(param) * 60;
    if (!(d.sd_seconds_ > 0 && d.sd_seconds_ < kTwoHours)) {
      throw std::runtime_error(
          "logistic standard deviation must be in (0, 120) minutes");
    }
  } else {
    throw std::runtime_error(fmt::format("unknown decay function {}", spec));
  }
  return d;
}

double decay::weight(int const cutoff, int const t) const {
  switch (kind_) {
    case kind::kStep: return t < cutoff ? 1 : 0;
    case kind::kLinear: {
      auto const idx = t - (cutoff - half_width_seconds_);
      if (idx < 0) {
        return 1;
      }
      return idx < width_seconds_ ? linear_table_[static_cast<std::size_t>(idx)]
                                  : 0;
    }
    case kind::kExponential:
      if (t <= 0) {
        return 1;
      }
      if (t >= kTwoHours) {
        return 0;
      }
      return std::exp(std::log(0.5) / cutoff * t);
    case kind::kFixedExponential:
      if (t <= 0) {
        return 1;
      }
      if (t >= kTwoHours) {
        return 0;
      }
      return std::exp(-decay_constant_ * t);
    case kind::kLogistic: {
      auto const g = [&](int const median, int const tt) {
        return 1 + std::exp(((tt - median) * std::numbers::pi) /
                            (sd_seconds_ * std::numbers::sqrt3));
      };
      return g(cutoff, 0) / g(cutoff, t);
    }
  }
  return 0;
}

int decay::reaches_zero_at(int const cutoff) const {
  if (kind_ == kind::kStep) {
    return cutoff;
  }
  if (kind_ == kind::kLinear) {
    return cutoff + half_width_seconds_;
  }
  auto low = 0;
  auto high = 4 * 60 * 60;
  while (low < high) {
    auto const mid = (low + high) / 2;
    if (weight(cutoff, mid) < kZeroEpsilon) {
      high = mid;
    } else {
      low = mid + 1;
    }
  }
  return low;
}

}  // namespace r5

void check_strictly_increasing(std::vector<int> const& v,
                               int const lo,
                               int const hi,
                               std::string_view const name) {
  for (auto i = 0U; i != v.size(); ++i) {
    if (v[i] < lo || v[i] > hi) {
      throw std::runtime_error(fmt::format(
          "--{}: {} is not an integer in [{}, {}]", name, v[i], lo, hi));
    }
    if (i != 0U && v[i] <= v[i - 1U]) {
      throw std::runtime_error(fmt::format(
          "--{} must be strictly increasing and unique, got {} after {}", name,
          v[i], v[i - 1U]));
    }
  }
}

std::vector<int> parse_strictly_increasing(std::string const& spec,
                                           int const lo,
                                           int const hi,
                                           std::string_view const name) {
  auto v = std::vector<int>{};
  auto rest = std::string_view{spec};
  while (true) {
    auto const p = rest.find(',');
    auto const x = rest.substr(0U, p);
    auto i = 0;
    auto const [ptr, ec] = std::from_chars(x.data(), x.data() + x.size(), i);
    if (ec != std::errc{} || ptr != x.data() + x.size()) {
      throw std::runtime_error(fmt::format("bad number '{}'", x));
    }
    v.push_back(i);
    // Checked element by element, so the first offending entry is named.
    check_strictly_increasing(v, lo, hi, name);
    if (p == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(p + 1U);
  }
  return v;
}

r5r_reducer::r5r_reducer(std::uint32_t const n_dests,
                         std::uint32_t const n_deps,
                         std::vector<int> percentiles,
                         std::vector<int> cutoffs_min,
                         std::string const& decay_spec,
                         std::vector<std::vector<double>> opportunities,
                         std::vector<std::string> opportunity_names)
    : n_dests_{n_dests},
      n_deps_{n_deps},
      percentiles_{std::move(percentiles)},
      cutoffs_min_{std::move(cutoffs_min)},
      decay_{r5::decay::parse(decay_spec)},
      opportunities_{std::move(opportunities)},
      opportunity_names_{std::move(opportunity_names)} {
  for (auto const pc : percentiles_) {
    pct_idx_.push_back(r5::percentile_index(static_cast<int>(n_deps_), pc));
  }
  for (auto const c : cutoffs_min_) {
    zero_points_.push_back(decay_.reaches_zero_at(c * 60));
  }
}

}  // namespace motis::accessibility
