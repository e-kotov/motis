// `motis-accessibility route --histograms`: option parsing, connector tables
// and the routing worker of `route`, plus the per-destination histogram call.
// Kept out of main.cc so that main.cc, and the code the compiler generates for
// its routing worker, are as before the option existed (main.cc dispatches to
// route_with_histograms() from main()). The anonymous namespace below holds
// verbatim copies of main.cc's helpers and of cmd_route's option parsing, so
// options and r5r-style outputs are the same as without --histograms.
// Rejected here: --out, --with-transfers, --with-egress-stop, --target stops,
// --egress-stats, --row-digest and --cutoff-masks.

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>

#include "fmt/core.h"
#include "fmt/ranges.h"

#include "nigiri/for_each_meta.h"
#include "nigiri/routing/limits.h"
#include "nigiri/routing/one_to_all.h"
#include "nigiri/routing/query.h"
#include "nigiri/routing/raptor/raptor.h"
#include "nigiri/timetable.h"
#include "nigiri/types.h"

#include "motis-api/motis-api.h"
#include "motis/config.h"
#include "motis/data.h"
#include "motis/timetable/modes_to_clasz_mask.h"

#include "route_extensions.h"

namespace fs = std::filesystem;
namespace n = nigiri;

namespace motis_accessibility {
int run_with_histograms(histogram_route const&);
}  // namespace motis_accessibility

namespace {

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

using clock_t_ = std::chrono::steady_clock;

double ms_since(clock_t_::time_point const t) {
  return std::chrono::duration<double, std::milli>(clock_t_::now() - t).count();
}

// CPUs this process may run on (the job's cpuset), ascending.
std::vector<int> allowed_cpus() {
  auto set = cpu_set_t{};
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) != 0) {
    throw std::runtime_error("sched_getaffinity failed");
  }
  auto cpus = std::vector<int>{};
  for (auto c = 0; c != CPU_SETSIZE; ++c) {
    if (CPU_ISSET(c, &set)) {
      cpus.push_back(c);
    }
  }
  return cpus;
}

// Pins the calling thread to one CPU (--pin-threads: worker i -> i-th allowed
// CPU).
void pin_current_thread(int const cpu) {
  auto set = cpu_set_t{};
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0) {
    throw std::runtime_error(fmt::format("cannot pin thread to cpu {}", cpu));
  }
}

long peak_rss_kb() {
  auto u = rusage{};
  getrusage(RUSAGE_SELF, &u);
  return u.ru_maxrss;
}


struct args {
  explicit args(int ac, char** av) {
    for (auto i = 2; i < ac; ++i) {
      auto const k = std::string_view{av[i]};
      if (!k.starts_with("--")) {
        throw std::runtime_error(fmt::format("unexpected argument {}", k));
      }
      if (i + 1 < ac && !std::string_view{av[i + 1]}.starts_with("--")) {
        kv_[std::string{k.substr(2)}] = av[i + 1];
        ++i;
      } else {
        kv_[std::string{k.substr(2)}] = "1";
      }
    }
  }
  bool has(std::string const& k) const {
    if (kv_.contains(k)) {
      used_[k] = true;
      return true;
    }
    return false;
  }
  std::string str(std::string const& k) const {
    auto const it = kv_.find(k);
    if (it == end(kv_)) {
      throw std::runtime_error(fmt::format("missing --{}", k));
    }
    used_[k] = true;
    return it->second;
  }
  std::string str(std::string const& k, std::string const& def) const {
    return has(k) ? str(k) : def;
  }
  double num(std::string const& k) const { return std::stod(str(k)); }
  double num(std::string const& k, double const def) const {
    return has(k) ? num(k) : def;
  }
  std::int64_t integer(std::string const& k) const {
    return std::stoll(str(k));
  }
  std::int64_t integer(std::string const& k, std::int64_t const def) const {
    return has(k) ? integer(k) : def;
  }
  std::int64_t checked(std::string const& k,
                       std::int64_t const def,
                       std::int64_t const lo,
                       std::int64_t const hi) const {
    auto const v = integer(k, def);
    if (v < lo || v > hi) {
      throw std::runtime_error(
          fmt::format("--{} must be in [{}, {}], got {}", k, lo, hi, v));
    }
    return v;
  }
  void check_all_used() const {
    for (auto const& [k, v] : kv_) {
      if (!used_.contains(k)) {
        throw std::runtime_error(fmt::format("unknown option --{}", k));
      }
    }
  }
  std::map<std::string, std::string> kv_;
  mutable std::map<std::string, bool> used_;
};

// ---------------------------------------------------------------- csv
std::vector<std::string_view> split(std::string_view s, char const sep) {
  auto out = std::vector<std::string_view>{};
  auto start = std::size_t{0U};
  while (true) {
    auto const p = s.find(sep, start);
    if (p == std::string_view::npos) {
      out.push_back(s.substr(start));
      break;
    }
    out.push_back(s.substr(start, p - start));
    start = p + 1U;
  }
  return out;
}

template <typename T>
T parse_num(std::string_view s) {
  auto v = T{};
  if constexpr (std::is_floating_point_v<T>) {
    v = static_cast<T>(std::stod(std::string{s}));
  } else {
    auto const [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
      throw std::runtime_error(fmt::format("bad number '{}'", s));
    }
  }
  return v;
}

struct csv_table {
  std::vector<std::string> header_;
  std::vector<std::vector<std::string>> rows_;
  std::size_t col(std::string_view name) const {
    auto const it = std::find(begin(header_), end(header_), name);
    if (it == end(header_)) {
      throw std::runtime_error(fmt::format("column {} missing", name));
    }
    return static_cast<std::size_t>(it - begin(header_));
  }
};

std::vector<std::string> parse_csv_line(std::string_view line) {
  auto row = std::vector<std::string>{};
  while (true) {
    auto& field = row.emplace_back();
    if (line.starts_with('"')) {
      line.remove_prefix(1U);
      while (true) {
        auto const quote = line.find('"');
        if (quote == std::string_view::npos) {
          throw std::runtime_error("unclosed quoted CSV field");
        }
        field.append(line.substr(0U, quote));
        line.remove_prefix(quote + 1U);
        if (!line.starts_with('"')) {
          break;
        }
        field.push_back('"');
        line.remove_prefix(1U);
      }
    } else {
      auto const field_view = line.substr(0U, line.find(','));
      if (field_view.find('"') != std::string_view::npos) {
        throw std::runtime_error("quote in unquoted CSV field");
      }
      field = field_view;
      line.remove_prefix(field_view.size());
    }
    if (line.empty()) {
      return row;
    }
    if (!line.starts_with(',')) {
      throw std::runtime_error("expected comma after quoted CSV field");
    }
    line.remove_prefix(1U);
  }
}

csv_table read_csv(fs::path const& p) {
  auto in = std::ifstream{p};
  if (!in) {
    throw std::runtime_error(fmt::format("cannot open {}", p.string()));
  }
  auto t = csv_table{};
  auto line = std::string{};
  auto first = true;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    auto row = parse_csv_line(line);
    if (first) {
      t.header_ = std::move(row);
      first = false;
    } else {
      t.rows_.push_back(std::move(row));
    }
  }
  return t;
}

struct opportunity_data {
  std::vector<std::vector<double>> values_;
  std::vector<std::string> names_;
};

double parse_opportunity_count(std::string const& token) {
  auto const consume_sign = [](std::string_view& s) {
    if (s.starts_with('+') || s.starts_with('-')) {
      s.remove_prefix(1U);
    }
  };
  auto const consume_digits = [](std::string_view& s) {
    auto const n = std::min(s.find_first_not_of("0123456789"), s.size());
    s.remove_prefix(n);
    return n != 0U;
  };
  // ASCII decimal syntax with an optional sign, fraction and exponent.
  auto rest = std::string_view{token};
  consume_sign(rest);
  auto has_digits = consume_digits(rest);
  if (rest.starts_with('.')) {
    rest.remove_prefix(1U);
    has_digits = consume_digits(rest) || has_digits;
  }
  if (rest.starts_with('e') || rest.starts_with('E')) {
    rest.remove_prefix(1U);
    consume_sign(rest);
    has_digits = consume_digits(rest) && has_digits;
  }
  if (!has_digits || !rest.empty()) {
    throw std::runtime_error(fmt::format("bad number '{}'", token));
  }
  auto value = 0.0;
  try {
    value = std::stod(token);
  } catch (std::out_of_range const&) {
    throw std::runtime_error(
        fmt::format("opportunity count out of range '{}'", token));
  }
  if (!std::isfinite(value) || value < 0.0) {
    throw std::runtime_error(
        "opportunity counts must be finite and non-negative");
  }
  return value == 0.0 ? 0.0 : value;
}

opportunity_data read_opportunities(args const& a, std::uint32_t n_dests) {
  auto const cols = a.str("opportunity-columns", "");
  if (cols.empty()) {
    throw std::runtime_error("missing --opportunity-columns");
  }
  auto const table = read_csv(a.str("opportunities"));
  if (table.rows_.size() != n_dests) {
    throw std::runtime_error(
        fmt::format("--opportunities: {} rows, expected {} destinations",
                    table.rows_.size(), n_dests));
  }
  for (auto i = std::size_t{0U}; i < table.rows_.size(); ++i) {
    auto const width = table.rows_[i].size();
    if (width != table.header_.size()) {
      throw std::runtime_error(
          fmt::format("--opportunities: row {}: expected {} columns, got {}",
                      i + 1U, table.header_.size(), width));
    }
  }
  auto out = opportunity_data{};
  for (auto const name : split(cols, ',')) {
    auto const col = table.col(name);
    auto& values = out.values_.emplace_back();
    values.reserve(n_dests);
    for (auto const& row : table.rows_) {
      values.push_back(parse_opportunity_count(row[col]));
    }
    out.names_.emplace_back(name);
  }
  return out;
}

// Points: CSV with lat,lon columns; row order defines the point index.

struct connector {
  std::uint32_t point_;
  std::uint32_t stop_;
  std::uint16_t minutes_;
};

std::vector<connector> read_connectors(fs::path const& p) {
  auto in = std::ifstream{p};
  if (!in) {
    throw std::runtime_error(fmt::format("cannot open {}", p.string()));
  }
  auto line = std::string{};
  std::getline(in, line);
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }
  if (line != "point,stop,minutes") {
    throw std::runtime_error(
        fmt::format("{}: expected header point,stop,minutes", p.string()));
  }
  auto out = std::vector<connector>{};
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    auto const parts = split(line, ',');
    if (parts.size() != 3U) {
      throw std::runtime_error(fmt::format("bad connector line '{}'", line));
    }
    auto const minutes = parse_num<std::uint16_t>(parts[2]);
    // Durations are narrowed to Nigiri's signed 16-bit minutes and added to
    // arrivals; above one day they could wrap negative, which no valid
    // connector needs, so they are rejected.
    if (minutes > kMaxCap) {
      throw std::runtime_error(fmt::format(
          "{}: connector minutes {} > {} in '{}'", p.string(), minutes,
          kMaxCap, line));
    }
    out.push_back({parse_num<std::uint32_t>(parts[0]),
                   parse_num<std::uint32_t>(parts[1]), minutes});
  }
  return out;
}

// CSR index: for each key, list of (value, minutes).
struct csr {
  std::vector<std::uint32_t> begin_;
  std::vector<std::uint32_t> value_;
  std::vector<std::uint16_t> minutes_;

  static csr build(std::vector<connector> const& c,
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

  // Orders each key's entries by minutes, keeping their previous order within
  // one minute (a stable counting sort, linear in the entries). Within one key
  // the order of entries does not change any result of the egress loop: all
  // entries of a stop share its arrival and transfer count, so each
  // destination keeps the minimum over that stop's entries either way. Sorted
  // entries let the loop stop at the first one beyond the travel-time cap.
  void sort_by_minutes() {
    auto count = std::vector<std::uint32_t>{};
    auto tmp_v = std::vector<std::uint32_t>{};
    auto tmp_m = std::vector<std::uint16_t>{};
    for (auto k = std::size_t{0U}; k + 1U < begin_.size(); ++k) {
      auto const b = begin_[k];
      auto const e = begin_[k + 1U];
      if (std::is_sorted(begin(minutes_) + b, begin(minutes_) + e)) {
        continue;
      }
      auto const max_m = *std::max_element(begin(minutes_) + b,
                                           begin(minutes_) + e);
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
};

// ---------------------------------------------------------------- data
struct loaded {
  explicit loaded(fs::path const& data_path)
      : c_{motis::config::read(data_path / "config.yml")} {
    auto const t = clock_t_::now();
    d_ = std::make_unique<motis::data>(data_path, c_);
    if (!d_->tt_) {
      throw std::runtime_error("timetable required");
    }
    load_ms_ = ms_since(t);
  }
  motis::config c_;
  std::unique_ptr<motis::data> d_;
  double load_ms_{};
};


struct reuse_ctx {
  n::routing::raptor_state state_;
  n::bitvec is_dest_;
  std::array<n::bitvec, n::routing::kMaxVias> is_via_;
  std::vector<std::uint16_t> dist_to_dest_;
  std::vector<std::uint16_t> lb_;
  std::uint64_t init_ns_{}, scan_ns_{}, finish_ns_{};
};

// Nigiri versions with `one_to_all(tt, rtt, q, raptor_state&)` run the stock
// one_to_all into a reused state (then only the total is timed, as scan).
template <typename TT>
constexpr bool kHasReusableOneToAll = requires(
    TT const& tt, n::routing::query const& q, n::routing::raptor_state& s) {
  n::routing::one_to_all<n::direction::kForward>(tt, nullptr, q, s);
};

// A template so that the branch for the other Nigiri is discarded.
template <typename TT>
n::routing::raptor_state const& one_to_all_reuse(TT const& tt,
                                                 n::routing::query const& q,
                                                 reuse_ctx& c) {
  namespace r = n::routing;
  constexpr auto kVias = n::via_offset_t{0U};
  auto const ns = [](auto const a, auto const b) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
  };
  auto const t0 = clock_t_::now();
  if constexpr (kHasReusableOneToAll<TT>) {
    r::one_to_all<n::direction::kForward>(tt, nullptr, q, c.state_);
    c.scan_ns_ += ns(t0, clock_t_::now());
    return c.state_;
  }
  auto const start_time = std::get<n::unixtime_t>(q.start_time_);
  if (c.is_dest_.size() != tt.n_locations()) {
    c.is_dest_ = n::bitvec{tt.n_locations()};
    c.lb_.assign(tt.n_locations(), 0U);
  }
  auto const base =
      n::day_idx_t{std::chrono::duration_cast<date::days>(
                       std::chrono::round<std::chrono::days>(start_time) -
                       tt.internal_interval().from_)
                       .count()};
  auto ra =
      r::raptor<n::direction::kForward, false, kVias,
                r::search_mode::kOneToAll>{tt,
                                           nullptr,
                                           c.state_,
                                           c.is_dest_,
                                           c.is_via_,
                                           c.dist_to_dest_,
                                           q.td_dest_,
                                           c.lb_,
                                           q.via_stops_,
                                           base,
                                           q.allowed_claszes_,
                                           q.require_bike_transport_,
                                           q.require_car_transport_,
                                           q.prf_idx_ == n::kWheelchairProfile,
                                           q.no_compulsory_reservation_,
                                           q.transfer_time_settings_,
                                           q.prf_idx_};
  auto const worst_time_at_dest = start_time + q.max_travel_time_;
  auto const worst_at_dest = ra.to_delta(worst_time_at_dest);
  auto const t1 = clock_t_::now();
  auto results = n::pareto_set<r::journey>{};
  ra.next_start_time();
  for (auto const& s : q.start_) {
    auto const t = start_time + s.duration();
    r::for_each_meta(tt, r::rt_virts(nullptr, q.prf_idx_), q.start_match_mode_,
                     s.target(),
                     [&](n::location_idx_t const l) { ra.add_start(l, t); });
  }
  auto worst = std::array<n::unixtime_t, r::kMaxTransfers + 2U>{};
  worst.fill(worst_time_at_dest);
  ra.execute(start_time, q.max_transfers_, worst, results);
  auto const t2 = clock_t_::now();
  // finish_one_to_all (forward)
  constexpr auto kInvalid = n::kInvalidDelta<n::direction::kForward>;
  auto best = c.state_.get_best<kVias>();
  auto& arrivals = c.state_.one_to_all_arrivals_;
  for (auto l = n::location_idx_t{0U}; l != c.state_.n_locations_; ++l) {
    auto& b = best[to_idx(l)][kVias];
    b = kInvalid;
    for (auto k = 0U; k != r::kMaxTransfers + 2U; ++k) {
      auto& t = arrivals[k][to_idx(l)];
      if (t < b && !(worst_at_dest < t)) {
        b = t;
      } else {
        t = kInvalid;
      }
    }
  }
  auto const t3 = clock_t_::now();
  c.init_ns_ += ns(t0, t1);
  c.scan_ns_ += ns(t1, t2);
  c.finish_ns_ += ns(t2, t3);
  return c.state_;
}


// ------------------------------------- r5r-style travel time / accessibility
// Ports of Conveyal R5 (github.com/conveyal/r5, dev 500ce263, 2026-11-11):
// analyst/TravelTimeReducer.java (percentiles, accessibility accumulation) and
// analyst/decay/*.java. Inputs here are whole minutes (Nigiri resolution)
// passed to the R5 formulas as seconds (60 * minutes). R5 evaluates exp/log
// with FastMath; std::exp / std::log may differ in the last bit.
namespace r5 {

constexpr auto kUnreached = std::numeric_limits<std::int32_t>::max();
constexpr auto kTwoHours = 2 * 60 * 60;
constexpr auto kZeroEpsilon = 0.001;

// TravelTimeReducer.findPercentileIndex, (int) ceil(p / 100 * n) - 1: the
// smallest value such that no more than p % of the sorted list is below it
// (non-interpolated). Percentiles are integers 1..100 (R5's task.percentiles is
// an int[]); the rank is computed in exact integer arithmetic,
// ceil(p * n / 100) = (p * n + 99) / 100, so that it cannot drift on exact
// boundaries (in doubles 7 / 100.0 * 100 > 7).
int percentile_index(int const n, int const p) {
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

  static decay parse(std::string const& spec) {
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
        throw std::runtime_error(
            "linear decay width must be in [0, 60) minutes");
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

  double weight(int const cutoff, int const t) const {
    switch (kind_) {
      case kind::kStep: return t < cutoff ? 1 : 0;
      case kind::kLinear: {
        auto const idx = t - (cutoff - half_width_seconds_);
        if (idx < 0) {
          return 1;
        }
        return idx < width_seconds_
                   ? linear_table_[static_cast<std::size_t>(idx)]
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

  // DecayFunction.reachesZeroAt (step / linear override; others bisect).
  int reaches_zero_at(int const cutoff) const {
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
};

}  // namespace r5

// --percentiles / --cutoffs of `route --r5r-out` and `r5r-reduce` (and
// r5r_reference.py): strictly increasing, unique integers in [lo, hi]. Each
// percentile and cutoff is evaluated on its own; the order only fixes the
// output order (and R5's early exit over sorted cutoffs).
std::vector<int> parse_strictly_increasing(std::string const& spec,
                                           int const lo,
                                           int const hi,
                                           std::string_view const name) {
  auto v = std::vector<int>{};
  for (auto const x : split(spec, ',')) {
    auto const i = parse_num<int>(x);
    if (i < lo || i > hi) {
      throw std::runtime_error(fmt::format(
          "--{}: {} is not an integer in [{}, {}]", name, i, lo, hi));
    }
    if (!v.empty() && i <= v.back()) {
      throw std::runtime_error(fmt::format(
          "--{} must be strictly increasing and unique, got {} after {}", name,
          i, v.back()));
    }
    v.push_back(i);
  }
  return v;
}

// r5r-style outputs of one window, shared by `route --r5r-out` and
// `r5r-reduce`. ttm.bin: magic "VRR5TTM1", u32 version 1, u32 n_dests, u32
// n_percentiles, u32 n_departures, f64 percentiles[n_percentiles] (integers),
// then per origin (completion order) u32 origin + u16
// minutes[n_dests][n_percentiles] (65535 = not reached within the cap at that
// percentile). accessibility.csv:
// origin,opportunity,percentile,cutoff,accessibility. Per origin: for each
// destination sort its per-departure travel times (seconds, unreached last),
// take the percentiles, then accumulate opportunities with the decay function
// in destination order (as TravelTimeReducer does).
struct r5r_output {
  r5r_output(fs::path const& dir,
             std::uint32_t const n_dests,
             std::uint32_t const n_deps,
             std::vector<int> percentiles,
             std::vector<int> cutoffs_min,
             std::string const& decay_spec,
             std::vector<std::vector<double>> opportunities,
             std::vector<std::string> opportunity_names,
             bool const write_ttm = true)
      : n_dests_{n_dests},
        n_deps_{n_deps},
        percentiles_{std::move(percentiles)},
        cutoffs_min_{std::move(cutoffs_min)},
        decay_{r5::decay::parse(decay_spec)},
        opportunities_{std::move(opportunities)},
        opportunity_names_{std::move(opportunity_names)},
        write_ttm_{write_ttm} {
    for (auto const pc : percentiles_) {
      pct_idx_.push_back(r5::percentile_index(static_cast<int>(n_deps_), pc));
    }
    for (auto const c : cutoffs_min_) {
      zero_points_.push_back(decay_.reaches_zero_at(c * 60));
    }
    fs::create_directories(dir);
    if (write_ttm_) {
      ttm_.open(dir / "ttm.bin", std::ios::binary);
      ttm_.write("VRR5TTM1", 8);
      auto const hdr = std::array<std::uint32_t, 4>{
          1U, n_dests_, static_cast<std::uint32_t>(percentiles_.size()),
          n_deps_};
      ttm_.write(reinterpret_cast<char const*>(hdr.data()), sizeof(hdr));
      for (auto const pc : percentiles_) {
        auto const d = static_cast<double>(pc);
        ttm_.write(reinterpret_cast<char const*>(&d), sizeof(d));
      }
    }
    acc_.open(dir / "accessibility.csv");
    acc_ << "origin,opportunity,percentile,cutoff,accessibility\n";
  }

  // buf: n_deps x n_dests travel minutes (departure-major), `unreachable` =
  // none
  template <typename T>
  void origin(std::uint32_t const o, T const* buf, T const unreachable) {
    auto const n_p = percentiles_.size();
    auto ttm =
        std::vector<std::uint16_t>(static_cast<std::size_t>(n_dests_) * n_p);
    auto acc = std::vector<double>(
        opportunities_.size() * n_p * cutoffs_min_.size(), 0.0);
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
    auto const lines = rows(o, acc);
    auto const lock = std::lock_guard{mutex_};
    if (write_ttm_) {
      ttm_.write(reinterpret_cast<char const*>(&o), sizeof(o));
      ttm_.write(
          reinterpret_cast<char const*>(ttm.data()),
          static_cast<std::streamsize>(ttm.size() * sizeof(std::uint16_t)));
    }
    acc_ << lines;
  }

  // accessibility.csv rows of one origin; acc[(opportunity * n_percentiles +
  // percentile) * n_cutoffs + cutoff]
  std::string rows(std::uint32_t const o,
                   std::vector<double> const& acc) const {
    auto const n_p = percentiles_.size();
    auto lines = std::string{};
    for (auto oi = 0U; oi != opportunities_.size(); ++oi) {
      for (auto pi = 0U; pi != n_p; ++pi) {
        for (auto ci = 0U; ci != cutoffs_min_.size(); ++ci) {
          lines +=
              fmt::format("{},{},{},{},{:.17g}\n", o, opportunity_names_[oi],
                          percentiles_[pi], cutoffs_min_[ci],
                          acc[(oi * n_p + pi) * cutoffs_min_.size() + ci]);
        }
      }
    }
    return lines;
  }

  // Accessibility computed elsewhere (--cutoff-masks); accessibility.csv only.
  void accessibility_rows(std::uint32_t const o,
                          std::vector<double> const& acc) {
    if (write_ttm_) {
      throw std::runtime_error("accessibility_rows: no travel-time matrix");
    }
    auto const lines = rows(o, acc);
    auto const lock = std::lock_guard{mutex_};
    acc_ << lines;
  }

  void close() {
    if (write_ttm_) {
      ttm_.close();
    }
    acc_.close();
    if ((write_ttm_ && !ttm_) || !acc_) {
      throw std::runtime_error("r5r write failed");
    }
  }

  std::uint32_t n_dests_, n_deps_;
  std::vector<int> percentiles_, cutoffs_min_;
  r5::decay decay_;
  std::vector<std::vector<double>> opportunities_;
  std::vector<std::string> opportunity_names_;
  bool write_ttm_;
  std::vector<int> pct_idx_, zero_points_;
  std::ofstream ttm_, acc_;
  std::mutex mutex_;
};

// --range: per origin, one raptor runs the departures of the window latest
// first, as Nigiri's range search does: between departures only
// next_start_time() resets (best / tmp / marks); round times and the one-to-all
// round arrivals are kept, so a departure's labels start from what later
// departures reached (they stay valid: one can wait). The kept arrival rows
// hold the best over this and all later departures; each departure gets a
// finished copy (strict improvement over earlier rounds, its own cap) in `out`,
// with exactly the layout one_to_all returns, so the readers below are
// unchanged. Requires one Nigiri day base for the whole window (checked by the
// caller).
using range_raptor_t = n::routing::raptor<n::direction::kForward,
                                          false,
                                          n::via_offset_t{0U},
                                          n::routing::search_mode::kOneToAll>;

void make_range_raptor(n::timetable const& tt,
                       n::routing::query const& q,
                       n::day_idx_t const base,
                       reuse_ctx& c,
                       std::optional<range_raptor_t>& ra) {
  if (c.is_dest_.size() != tt.n_locations()) {
    c.is_dest_ = n::bitvec{tt.n_locations()};
    c.lb_.assign(tt.n_locations(), 0U);
  }
  ra.emplace(tt, nullptr, c.state_, c.is_dest_, c.is_via_, c.dist_to_dest_,
             q.td_dest_, c.lb_, q.via_stops_, base, q.allowed_claszes_,
             q.require_bike_transport_, q.require_car_transport_,
             q.prf_idx_ == n::kWheelchairProfile, q.no_compulsory_reservation_,
             q.transfer_time_settings_, q.prf_idx_);
}

void range_step(n::timetable const& tt,
                n::routing::query const& q,
                range_raptor_t& ra,
                reuse_ctx const& c,
                n::routing::raptor_state& out) {
  namespace r = n::routing;
  constexpr auto kInvalid = n::kInvalidDelta<n::direction::kForward>;
  auto const start_time = std::get<n::unixtime_t>(q.start_time_);
  auto results = n::pareto_set<r::journey>{};
  ra.next_start_time();
  for (auto const& s : q.start_) {
    auto const t = start_time + s.duration();
    r::for_each_meta(tt, r::rt_virts(nullptr, q.prf_idx_), q.start_match_mode_,
                     s.target(),
                     [&](n::location_idx_t const l) { ra.add_start(l, t); });
  }
  auto const worst_time_at_dest = start_time + q.max_travel_time_;
  auto worst = std::array<n::unixtime_t, r::kMaxTransfers + 2U>{};
  worst.fill(worst_time_at_dest);
  ra.execute(start_time, q.max_transfers_, worst, results);

  // finished copy for this departure (finish_one_to_all on rows
  // 0..max_transfers+1)
  auto const worst_at_dest = ra.to_delta(worst_time_at_dest);
  auto const n_rows = static_cast<std::size_t>(q.max_transfers_) + 2U;
  auto const n_loc = static_cast<std::size_t>(tt.n_locations());
  auto const& acc = c.state_.one_to_all_arrivals_;
  auto& fin = out.one_to_all_arrivals_;
  if (fin.n_rows_ != r::kMaxTransfers + 2U || fin.n_columns_ != n_loc) {
    fin.resize(r::kMaxTransfers + 2U, n_loc);
    std::fill(begin(fin.entries_), end(fin.entries_), kInvalid);
  }
  std::copy_n(begin(acc.entries_), n_rows * n_loc, begin(fin.entries_));
  for (auto l = std::size_t{0U}; l != n_loc; ++l) {
    auto b = kInvalid;
    for (auto k = std::size_t{0U}; k != n_rows; ++k) {
      auto& t = fin[k][l];
      if (t < b && !(worst_at_dest < t)) {
        b = t;
      } else {
        t = kInvalid;
      }
    }
  }
}

int route_with_histograms_impl(args const& a) {
  auto const l = loaded{a.str("data")};
  auto const& tt = *l.d_->tt_;
  auto const target_stops = a.str("target", "dests") == "stops";
  constexpr auto kMaxPoints = std::int64_t{100'000'000};
  auto const n_origins =
      static_cast<std::uint32_t>(a.checked("n-origins", -1, 0, kMaxPoints));
  auto const n_dests =
      target_stops
          ? static_cast<std::uint32_t>(tt.n_locations())
          : static_cast<std::uint32_t>(a.checked("n-dests", -1, 0, kMaxPoints));
  auto const origin_from =
      static_cast<std::uint32_t>(a.checked("origin-from", 0, 0, n_origins));
  auto const origin_to = static_cast<std::uint32_t>(
      a.checked("origin-to", n_origins, origin_from, n_origins));
  // Optional explicit origin subset (comma-separated indices), else the range.
  auto origin_list = std::vector<std::uint32_t>{};
  if (a.has("origin-list")) {
    auto seen = std::unordered_set<std::uint32_t>{};
    auto const list = a.str("origin-list");  // keep alive: split returns views
    for (auto const x : split(list, ',')) {
      auto const v = parse_num<std::uint32_t>(x);
      if (v >= n_origins) {
        throw std::runtime_error("origin-list entry out of range");
      }
      if (!seen.insert(v).second) {
        throw std::runtime_error(
            fmt::format("duplicate origin-list entry {}", v));
      }
      origin_list.push_back(v);
    }
  } else {
    for (auto o = origin_from; o < origin_to; ++o) {
      origin_list.push_back(o);
    }
  }
  auto const dep_start = a.integer("dep-start-unix-minutes");
  auto const dep_count =
      static_cast<std::uint32_t>(a.checked("dep-count", 1, 1, 100'000));
  auto const dep_step = a.checked("dep-step-minutes", 1, 1, 1440);
  {
    // every departure must lie inside the loaded timetable interval
    auto const ext = tt.external_interval();
    auto const first =
        n::unixtime_t{n::i32_minutes{static_cast<std::int32_t>(dep_start)}};
    auto const last = n::unixtime_t{n::i32_minutes{
        static_cast<std::int32_t>(dep_start + (dep_count - 1) * dep_step)}};
    if (!ext.contains(first) || !ext.contains(last)) {
      throw std::runtime_error(
          "departures outside the loaded timetable interval");
    }
  }
  auto const day_base = [&](std::int64_t const m) {
    auto const t = n::unixtime_t{n::i32_minutes{static_cast<std::int32_t>(m)}};
    return n::day_idx_t{std::chrono::duration_cast<date::days>(
                            std::chrono::round<std::chrono::days>(t) -
                            tt.internal_interval().from_)
                            .count()};
  };
  auto const window_base = day_base(dep_start);
  auto const max_travel_arg = a.integer("max-travel-minutes");
  if (max_travel_arg < 0 ||
      max_travel_arg > static_cast<std::int64_t>(kMaxCap)) {
    throw std::runtime_error("max-travel-minutes must be in [0, 1440]");
  }
  auto const max_travel = static_cast<std::uint16_t>(max_travel_arg);
  auto const tt16 =
      max_travel > 253U;  // lossless u16 records above the u8 code range
  // Validate before narrowing: Nigiri allocates kMaxTransfers + 2 rounds and
  // the one_to_all result readers iterate up to the supplied value + 1.
  auto const max_transfers_arg = a.integer(
      "max-transfers", static_cast<std::int64_t>(n::routing::kMaxTransfers));
  if (max_transfers_arg < 0 ||
      max_transfers_arg >
          static_cast<std::int64_t>(n::routing::kMaxTransfers)) {
    throw std::runtime_error(
        fmt::format("--max-transfers must be in [0, {}], got {}",
                    n::routing::kMaxTransfers, max_transfers_arg));
  }
  auto const max_transfers = static_cast<std::uint8_t>(max_transfers_arg);
  auto const with_transfers = a.has("with-transfers");
  auto const reuse_state =
      a.has("reuse-state");  // experimental, see one_to_all_reuse
  auto const range = a.has("range");  // Range-RAPTOR over the departure window
  if (range) {
    // Nigiri's day base is the departure rounded to the nearest UTC day
    // (std::chrono::round: ties at exactly 12:00 UTC go to the even day
    // number). Name the first departure whose base differs from the start's.
    for (auto i = 0U; i != dep_count; ++i) {
      auto const m = dep_start + static_cast<std::int64_t>(i) * dep_step;
      if (day_base(m) != window_base) {
        auto const t =
            n::unixtime_t{n::i32_minutes{static_cast<std::int32_t>(m)}};
        auto const t0 =
            n::unixtime_t{n::i32_minutes{static_cast<std::int32_t>(dep_start)}};
        throw std::runtime_error(fmt::format(
            "--range: departure {} ({} UTC, unix minute {}) rounds to day {} "
            "but the window start ({} UTC) rounds to day {}; one Range-RAPTOR "
            "window needs one Nigiri day base, so end the window before "
            "departure {}",
            i, date::format("%F %R", t), m,
            date::format("%F", std::chrono::round<std::chrono::days>(t)),
            date::format("%F %R", t0),
            date::format("%F", std::chrono::round<std::chrono::days>(t0)), i));
      }
    }
  }
  // transit (default, = stock one-to-many): egress only from rounds k >= 1.
  // all: also from round 0, i.e. walk origin->stop->destination without a
  // vehicle.
  auto const egress_rounds = a.str("egress-rounds", "transit");
  if (egress_rounds != "transit" && egress_rounds != "all") {
    throw std::runtime_error("--egress-rounds must be transit|all");
  }
  auto const egress_round0 = egress_rounds == "all";
  auto const with_via = a.has("with-egress-stop");
  auto const n_threads =
      static_cast<unsigned>(a.checked("threads", 1, 1, 4096));
  auto const pin_threads = a.has("pin-threads");
  auto const cpus = allowed_cpus();
  if (pin_threads && cpus.size() < n_threads) {
    throw std::runtime_error(
        fmt::format("--pin-threads: {} threads but only {} allowed cpus",
                    n_threads, cpus.size()));
  }
  auto const out_path = a.str("out", "");
  auto const timing_path = a.str("timing-json", "");
  auto const discard =
      a.has("discard");  // timing-only: compute, write no records
  // --egress-stats: count egress work and row occupancy (diagnostics only,
  // outputs unchanged). --row-digest: order-independent digest of the records
  // a stream would hold, also with --discard.
  auto const egress_stats = a.has("egress-stats");
  auto const row_digest = a.has("row-digest");
  // --stream-encoding dense (default): version-1 stream. sparse: version 2,
  // each record dense or bitmap-encoded, whichever is smaller (see
  // encode_bitmap); `stream-decode` turns it back into the version-1 stream.
  auto const stream_encoding = a.str("stream-encoding", "dense");
  if (stream_encoding != "dense" && stream_encoding != "sparse") {
    throw std::runtime_error("--stream-encoding must be dense|sparse");
  }
  auto const sparse_stream = stream_encoding == "sparse";

  // r5r-style outputs (--r5r-out DIR): per origin, over the departures of the
  // window, percentiles of travel time to each destination (ttm.bin) and, with
  // --opportunities, accessibility per percentile and cutoff
  // (accessibility.csv).
  auto const r5r_dir = a.str("r5r-out", "");
  auto const emit_r5r = !r5r_dir.empty();
  auto const histograms_path = a.str("histograms");
  if (dep_count > motis_accessibility::kHistogramMaxIterations) {
    throw std::runtime_error(
        fmt::format("--histograms counts are u16: at most {} departures",
                    motis_accessibility::kHistogramMaxIterations));
  }
  auto percentiles = std::vector<int>{};
  auto cutoffs_min = std::vector<int>{};
  auto opportunities = opportunity_data{};
  auto decay_spec = std::string{"step"};
  // --r5r-no-ttm: accessibility.csv only (full-origin runs where ttm.bin, n
  // origins x n destinations x n percentiles u16, would not fit)
  auto const r5r_no_ttm = a.has("r5r-no-ttm");
  if (r5r_no_ttm && (!emit_r5r || !a.has("opportunities"))) {
    throw std::runtime_error(
        "--r5r-no-ttm requires --r5r-out and --opportunities");
  }
  if (emit_r5r) {
    percentiles = parse_strictly_increasing(a.str("percentiles", "50"), 1, 100,
                                            "percentiles");
    if (a.has("opportunities")) {
      cutoffs_min =
          parse_strictly_increasing(a.str("cutoffs"), 1, 240, "cutoffs");
      decay_spec = a.str("decay", "step");
      opportunities = read_opportunities(a, n_dests);
    }
  }
  if (emit_r5r) {
    r5::decay::parse(decay_spec);  // validate before routing
  }
  // --cutoff-masks: step-decay accessibility totals from departure masks
  // (cutoff_masks::step_accessibility) instead of the departure x destination
  // table and its per-destination sort; same values.
  auto const cutoff_masks_on = a.has("cutoff-masks");
  if (!out_path.empty() || with_transfers || with_via || target_stops ||
      egress_stats || row_digest || cutoff_masks_on) {
    throw std::runtime_error(
        "--histograms cannot be combined with --out, --with-transfers, "
        "--with-egress-stop, --target stops, --egress-stats, --row-digest or "
        "--cutoff-masks");
  }

  auto const t_conn = clock_t_::now();
  auto const access =
      csr::build(read_connectors(a.str("access")), n_origins, false);
  auto egress = csr{};
  auto direct = csr{};
  if (!target_stops) {
    egress =
        csr::build(read_connectors(a.str("egress")), tt.n_locations(), true);
    egress.sort_by_minutes();  // the egress loop stops at the cap
    if (a.has("direct")) {
      direct = csr::build(read_connectors(a.str("direct")), n_origins, false);
    } else {
      direct.begin_.assign(n_origins + 1U, 0U);
    }
  }
  a.check_all_used();
  auto const conn_ms = ms_since(t_conn);
  auto n_egress_stops = std::uint64_t{0U};
  for (auto s = std::size_t{0U};
       egress_stats && s + 1U < egress.begin_.size(); ++s) {
    n_egress_stops += egress.begin_[s] != egress.begin_[s + 1U] ? 1U : 0U;
  }
  for (auto const v : access.value_) {
    if (v >= tt.n_locations()) {
      throw std::runtime_error("access connector stop out of range");
    }
  }
  for (auto const v : egress.value_) {
    if (v >= n_dests) {
      throw std::runtime_error("egress connector destination out of range");
    }
  }
  for (auto const v : direct.value_) {
    if (v >= n_dests) {
      throw std::runtime_error("direct connector destination out of range");
    }
  }

  auto const clasz_mask =
      motis::to_clasz_mask(std::vector{motis::api::ModeEnum::TRANSIT});

  return motis_accessibility::run_with_histograms({
      .tt_ = &tt,
      .access_ = {&access.begin_, &access.value_, &access.minutes_},
      .egress_ = {&egress.begin_, &egress.value_, &egress.minutes_},
      .direct_ = {&direct.begin_, &direct.value_, &direct.minutes_},
      .origin_list_ = &origin_list,
      .n_dests_ = n_dests,
      .origin_from_ = origin_from,
      .origin_to_ = origin_to,
      .dep_start_ = dep_start,
      .dep_count_ = dep_count,
      .dep_step_ = dep_step,
      .max_travel_ = max_travel,
      .max_transfers_ = max_transfers,
      .range_ = range,
      .reuse_state_ = reuse_state,
      .egress_round0_ = egress_round0,
      .egress_rounds_ = egress_rounds,
      .n_threads_ = n_threads,
      .pin_threads_ = pin_threads,
      .cpus_ = cpus,
      .window_base_ = static_cast<std::uint32_t>(to_idx(window_base)),
      .clasz_mask_ = clasz_mask,
      .r5r_dir_ = r5r_dir,
      .percentiles_ = percentiles,
      .cutoffs_min_ = cutoffs_min,
      .decay_spec_ = decay_spec,
      .opportunities_ = &opportunities.values_,
      .opportunity_names_ = &opportunities.names_,
      .write_ttm_ = !r5r_no_ttm,
      .histograms_path_ = histograms_path,
      .timing_path_ = timing_path,
      .load_ms_ = l.load_ms_,
      .connectors_ms_ = conn_ms,
  });
}


}  // namespace
namespace motis_accessibility {

// The routing worker of main.cc's cmd_route (destinations as target, no
// transfers / egress-stop / stats / digest / stream), followed per origin by
// the r5r-style reduction and the histogram of the departure iterations.
int run_with_histograms(histogram_route const& p) {
  auto const& tt = *p.tt_;
  auto const& origin_list = *p.origin_list_;
  auto const n_dests = p.n_dests_;
  auto const dep_count = p.dep_count_;
  auto const dep_start = p.dep_start_;
  auto const dep_step = p.dep_step_;
  auto const max_travel = p.max_travel_;
  auto const max_transfers = p.max_transfers_;
  auto const range = p.range_;
  auto const reuse_state = p.reuse_state_;
  auto const egress_round0 = p.egress_round0_;
  auto const clasz_mask = n::routing::clasz_mask_t{p.clasz_mask_};
  auto const window_base =
      n::day_idx_t{static_cast<n::day_idx_t::value_t>(p.window_base_)};
  auto const tt16 = max_travel > 253U;
  auto const& ab = *p.access_.begin_;
  auto const& av = *p.access_.value_;
  auto const& am = *p.access_.minutes_;
  auto const& eb = *p.egress_.begin_;
  auto const& ev = *p.egress_.value_;
  auto const& em = *p.egress_.minutes_;
  auto const& db = *p.direct_.begin_;
  auto const& dv = *p.direct_.value_;
  auto const& dm = *p.direct_.minutes_;
  auto const emit_r5r = !p.r5r_dir_.empty();

  auto next = std::atomic_size_t{0U};
  auto n_queries = std::atomic_uint64_t{0U};
  auto kernel_ns = std::atomic_uint64_t{0U};
  auto reduce_ns = std::atomic_uint64_t{0U};
  auto write_ns = std::atomic_uint64_t{0U};
  auto init_ns = std::atomic_uint64_t{0U};
  auto reuse_init_ns = std::atomic_uint64_t{0U};
  auto reuse_scan_ns = std::atomic_uint64_t{0U};
  auto reuse_finish_ns = std::atomic_uint64_t{0U};
  auto const t_route = clock_t_::now();

  auto r5r = std::optional<r5r_output>{};
  if (emit_r5r) {
    r5r.emplace(p.r5r_dir_, n_dests, dep_count, p.percentiles_, p.cutoffs_min_,
                p.decay_spec_, *p.opportunities_, *p.opportunity_names_,
                p.write_ttm_);
  }
  auto hist =
      open_histograms(p.histograms_path_, n_dests, dep_count, max_travel);

  auto worker_t = [&](auto const type_tag) {
    using tt_t = std::decay_t<decltype(type_tag)>;
    auto rctx = reuse_ctx{};
    auto range_out = n::routing::raptor_state{};
    constexpr auto kUnreachableT = std::numeric_limits<tt_t>::max();
    auto tt_buf =
        std::vector<tt_t>(static_cast<std::size_t>(dep_count) * n_dests);
    auto my_init_ns = std::uint64_t{0U};
    for (auto oi = next++; oi < origin_list.size(); oi = next++) {
      auto const o = origin_list[oi];
      auto const ti = clock_t_::now();
      std::fill(begin(tt_buf), end(tt_buf), kUnreachableT);
      my_init_ns += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              clock_t_::now() - ti)
              .count());
      auto starts = std::vector<n::routing::offset>{};
      for (auto j = ab[o]; j != ab[o + 1U]; ++j) {
        starts.emplace_back(
            n::location_idx_t{av[j]},
            n::duration_t{static_cast<n::duration_t::rep>(am[j])}, 0U);
      }
      auto ra = std::optional<range_raptor_t>{};
      for (auto ii = 0U; ii != dep_count; ++ii) {
        auto const di = range ? dep_count - 1U - ii : ii;
        auto* row_tt = tt_buf.data() + static_cast<std::size_t>(di) * n_dests;
        for (auto j = db[o]; j != db[o + 1U]; ++j) {
          auto const d = dv[j];
          auto const m = dm[j];
          if (m <= max_travel && m < row_tt[d]) {
            row_tt[d] = static_cast<tt_t>(m);
          }
        }
        if (starts.empty()) {
          continue;
        }
        auto const start_time = n::unixtime_t{n::i32_minutes{
            static_cast<std::int32_t>(dep_start + di * dep_step)}};
        auto q = n::routing::query{
            .start_time_ = start_time,
            .start_match_mode_ = n::routing::location_match_mode::kIntermodal,
            .start_ = starts,
            .max_transfers_ = max_transfers,
            .max_travel_time_ =
                n::duration_t{static_cast<n::duration_t::rep>(max_travel)},
            .prf_idx_ = 0U,
            .allowed_claszes_ = clasz_mask,
        };
        auto const tk = clock_t_::now();
        auto const fresh = (reuse_state || range)
                               ? n::routing::raptor_state{}
                               : n::routing::one_to_all<n::direction::kForward>(
                                     tt, nullptr, q);
        if (range) {
          if (!ra.has_value()) {
            make_range_raptor(tt, q, window_base, rctx, ra);
          }
          range_step(tt, q, *ra, rctx, range_out);
        }
        auto const& state =
            range ? range_out
                  : (reuse_state ? one_to_all_reuse(tt, q, rctx) : fresh);
        auto const tr = clock_t_::now();
        kernel_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(tr - tk)
                .count());
        ++n_queries;
        auto const& arrivals = state.one_to_all_arrivals_;
        auto const base_offset = static_cast<std::int64_t>(
            (std::chrono::time_point_cast<n::i32_minutes>(
                 std::chrono::round<std::chrono::days>(start_time)) -
             start_time)
                .count());
        // egress as in main.cc: earliest arrival over the rounds (k >= 1, or
        // k >= 0 with --egress-rounds all) plus the sorted egress connectors,
        // up to the cap
        for (auto s = 0U; s != tt.n_locations(); ++s) {
          if (eb[s] == eb[s + 1U]) {
            continue;
          }
          auto best = std::numeric_limits<std::int64_t>::max();
          for (auto k = egress_round0 ? 0U : 1U; k <= max_transfers + 1U; ++k) {
            auto const v = arrivals[k][s];
            if (v != n::kInvalidDelta<n::direction::kForward>) {
              best = std::min(best, base_offset + static_cast<std::int64_t>(v));
            }
          }
          if (best == std::numeric_limits<std::int64_t>::max()) {
            continue;
          }
          for (auto j = eb[s]; j != eb[s + 1U]; ++j) {
            auto const total = best + em[j];
            if (total > max_travel) {
              break;
            }
            auto const d = ev[j];
            if (total < row_tt[d]) {
              row_tt[d] = static_cast<tt_t>(total);
            }
          }
        }
        reduce_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                clock_t_::now() - tr)
                .count());
      }
      auto const tw = clock_t_::now();
      if (emit_r5r) {
        r5r->origin(o, tt_buf.data(), kUnreachableT);
      }
      histogram_origin(*hist, o, tt_buf.data(), kUnreachableT);
      write_ns += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(clock_t_::now() -
                                                               tw)
              .count());
    }
    reuse_init_ns += rctx.init_ns_;
    reuse_scan_ns += rctx.scan_ns_;
    reuse_finish_ns += rctx.finish_ns_;
    init_ns += my_init_ns;
  };
  auto threads = std::vector<std::thread>{};
  for (auto i = 0U; i != std::max(1U, p.n_threads_); ++i) {
    threads.emplace_back([&, i]() {
      if (p.pin_threads_) {
        pin_current_thread(p.cpus_[i]);
      }
      if (tt16) {
        worker_t(std::uint16_t{});
      } else {
        worker_t(std::uint8_t{});
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  if (emit_r5r) {
    r5r->close();
  }
  close_histograms(*hist);
  auto const route_ms = ms_since(t_route);
  auto const json = fmt::format(
      "{{\"tool\":\"motis-accessibility\",\"target\":\"dests\","
      "\"egress_rounds\":\"{}\",\"origins\":[{},{}],\"n_dests\":{},"
      "\"n_departures\":{},\"threads\":{},\"max_travel_minutes\":{},"
      "\"max_transfers\":{},\"queries\":{},\"load_ms\":{:.3f},"
      "\"connectors_ms\":{:.3f},\"route_wall_ms\":{:.3f},"
      "\"kernel_thread_ms\":{:.3f},\"reduce_thread_ms\":{:.3f},"
      "\"write_thread_ms\":{:.3f},\"peak_rss_kb\":{},\"n_locations\":{},"
      "\"reuse_state\":{},\"pin_threads\":{},\"allowed_cpus\":\"{}\","
      "\"range\":{},\"reuse_init_thread_ms\":{:.3f},"
      "\"reuse_scan_thread_ms\":{:.3f},\"reuse_finish_thread_ms\":{:.3f},"
      "\"row_init_thread_ms\":{:.3f},\"r5r_no_ttm\":{},"
      "\"histograms\":{{\"bytes\":{},\"thread_ms\":{:.3f}}}}}",
      p.egress_rounds_, p.origin_from_, p.origin_to_, n_dests, dep_count,
      p.n_threads_, max_travel, static_cast<int>(max_transfers),
      n_queries.load(), p.load_ms_, p.connectors_ms_, route_ms,
      kernel_ns.load() / 1e6, reduce_ns.load() / 1e6, write_ns.load() / 1e6,
      peak_rss_kb(), tt.n_locations(), reuse_state, p.pin_threads_,
      fmt::join(p.cpus_, " "), range, reuse_init_ns.load() / 1e6,
      reuse_scan_ns.load() / 1e6, reuse_finish_ns.load() / 1e6,
      init_ns.load() / 1e6, !p.write_ttm_, histogram_bytes(*hist),
      histogram_thread_ms(*hist));
  if (!p.timing_path_.empty()) {
    auto tj = std::ofstream{p.timing_path_};
    tj << json << '\n';
  }
  fmt::println(stderr, "{}", json);
  return 0;
}

}  // namespace motis_accessibility

namespace motis_accessibility {

int route_with_histograms(int const ac, char** const av) {
  auto const a = args{ac, av};
  return route_with_histograms_impl(a);
}

}  // namespace motis_accessibility
