// motis-accessibility: offline many-origin accessibility batch on top of stock
// MOTIS/Nigiri. The transit kernel is the unmodified nigiri one_to_all RAPTOR;
// access/egress connectors are either read from a file (e.g. straight-line
// connectors computed by the Rust CLI) or computed once per point with the
// same motis::ep::routing::get_offsets call the stock one-to-many endpoint uses
// per request. Results are streamed as a compact binary travel-time matrix
// (see tools/accessibility/README.md for the format and semantics).

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>

#include "fmt/core.h"
#include "fmt/ranges.h"

#include "cista/hash.h"

#include "utl/init_from.h"

#include "geo/latlng.h"

#include "osr/location.h"
#include "osr/routing/profile.h"

#include "nigiri/for_each_meta.h"
#include "nigiri/location_routes.h"
#include "nigiri/routing/limits.h"
#include "nigiri/routing/one_to_all.h"
#include "nigiri/routing/query.h"
#include "nigiri/routing/raptor/raptor.h"
#include "nigiri/routing/transfer_pruning.h"
#include "nigiri/timetable.h"
#include "nigiri/types.h"

#include "motis-api/motis-api.h"
#include "motis/accessibility/connectors.h"
#include "motis/accessibility/journeys.h"
#include "motis/accessibility/r5r.h"
#include "motis/accessibility/search.h"
#include "motis/accessibility/stream.h"
#include "motis/config.h"
#include "motis/data.h"
#include "motis/endpoints/one_to_many.h"
#include "motis/endpoints/routing.h"
#include "motis/gbfs/routing_data.h"
#include "motis/osr/parameters.h"
#include "motis/place.h"
#include "motis/rental_options.h"
#include "motis/timetable/modes_to_clasz_mask.h"

namespace fs = std::filesystem;
namespace n = nigiri;
namespace macc = motis::accessibility;

namespace {

// The calculation lives in motislib (include/motis/accessibility/); this file
// keeps argument parsing, file formats and timing.
using macc::clock_t_;
using macc::connector;
using macc::csr;
using macc::kDirectWalk;
using macc::kFormatVersion;
using macc::kMaxCap;
using macc::kNoStop;
using macc::kRecordBitmap;
using macc::kRecordDense;
using macc::kSparseFormatVersion;
using macc::kUnreachable;
using macc::kUnreachable16;
using macc::journey_stats;
using macc::kWalkViaStop;
using macc::parse_strictly_increasing;
using macc::stream_header;
namespace r5 = macc::r5;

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

// ---------------------------------------------------------------- args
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
std::vector<geo::latlng> read_points(fs::path const& p) {
  auto const t = read_csv(p);
  auto const lat = t.col("lat");
  auto const lon = t.col("lon");
  auto out = std::vector<geo::latlng>{};
  out.reserve(t.rows_.size());
  for (auto const& r : t.rows_) {
    out.emplace_back(parse_num<double>(r.at(lat)),
                     parse_num<double>(r.at(lon)));
  }
  return out;
}

// Connector CSV: point,stop,minutes (point index, nigiri location index).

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

motis::osr_parameters walk_params(args const& a) {
  auto p = motis::osr_parameters{};
  p.pedestrian_speed_ = static_cast<float>(
      a.num("pedestrian-speed", motis::osr_parameters::kFootSpeed));
  return p;
}

// ---------------------------------------------------------------- stops
int cmd_stops(args const& a) {
  auto const l = loaded{a.str("data")};
  auto const& tt = *l.d_->tt_;
  auto out = std::ofstream{a.str("out")};
  out << "stop,id,src,lat,lon,parent,type,transfer_time,traffic\n";
  for (auto i = 0U; i != tt.n_locations(); ++i) {
    auto const x = n::location_idx_t{i};
    auto const parent = tt.locations_.parents_[x];
    out << i << ',' << std::string_view{tt.locations_.ids_[x].view()} << ','
        << to_idx(tt.locations_.src_[x]) << ','
        << fmt::format("{:.7f},{:.7f}", tt.locations_.coordinates_[x].lat_,
                       tt.locations_.coordinates_[x].lng_)
        << ','
        << (parent == n::location_idx_t::invalid()
                ? std::string{"-1"}
                : std::to_string(to_idx(parent)))
        << ',' << static_cast<int>(tt.locations_.types_[x]) << ','
        << static_cast<int>(tt.locations_.transfer_time_[x].count()) << ','
        << (n::any_route_at(tt, x) ? 1 : 0) << '\n';
  }
  if (a.has("footpaths")) {
    auto fp = std::ofstream{a.str("footpaths")};
    fp << "from,to,minutes\n";
    for (auto i = 0U; i != tt.n_locations(); ++i) {
      auto const x = n::location_idx_t{i};
      for (auto const& f : tt.locations_.footpaths_out_[0][x]) {
        fp << i << ',' << to_idx(f.target()) << ',' << f.duration().count()
           << '\n';
      }
    }
  }
  a.check_all_used();
  fmt::println(stderr, "stops: n_locations={} load_ms={:.1f}", tt.n_locations(),
               l.load_ms_);
  return 0;
}

// --------------------------------------- numeric timetable export, binary
// `export-tt --format bin`: the same tables as the CSV export in one file,
// `timetable.vrtt`, for zero-copy loading (mmap). Little-endian throughout.
//
//   header (64 bytes)
//     char[8]  magic "VRTTEXP1"
//     u32      version (1)
//     u32      n_sections
//     i64      from_unix_minutes, to_unix_minutes
//     i64      internal_interval_days_from, internal_interval_days_to (days
//     since epoch) u64      data_offset (first byte after the section
//     directory) u64      checksum: FNV-1a 64 over bytes [data_offset, end of
//     file)
//   section directory: n_sections x 40 bytes, in file order
//     char[16] name (NUL padded), u32 elem_size, u32 reserved (0),
//     u64 offset (absolute, 8-byte aligned), u64 count (elements)
//   data: each section is a plain array of `count` fixed-width elements at
//   `offset`; gaps between sections are zero padding (covered by the checksum).
//   The section names and element types are listed in the README.
namespace vrtt {

struct header {
  char magic_[8]{'V', 'R', 'T', 'T', 'E', 'X', 'P', '1'};
  std::uint32_t version_{1U};
  std::uint32_t n_sections_{};
  std::int64_t from_{}, to_{};
  std::int64_t days_from_{}, days_to_{};
  std::uint64_t data_offset_{};
  std::uint64_t checksum_{};
};
static_assert(sizeof(header) == 64);

struct section_entry {
  char name_[16]{};
  std::uint32_t elem_size_{};
  std::uint32_t reserved_{};
  std::uint64_t offset_{};
  std::uint64_t count_{};
};
static_assert(sizeof(section_entry) == 40);

struct section {
  std::string name_;
  std::uint32_t elem_size_;
  std::vector<std::uint8_t> bytes_;
};

template <typename T>
section make_section(std::string name, std::vector<T> const& v) {
  static_assert(std::is_trivially_copyable_v<T>);
  auto s = section{std::move(name), static_cast<std::uint32_t>(sizeof(T)), {}};
  s.bytes_.resize(v.size() * sizeof(T));
  if (!v.empty()) {
    std::memcpy(s.bytes_.data(), v.data(), s.bytes_.size());
  }
  return s;
}

constexpr std::uint64_t kFnvOffset = 0xcbf29ce484222325ULL;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ULL;

std::uint64_t fnv1a(std::uint64_t h,
                    std::uint8_t const* p,
                    std::size_t const n) {
  for (auto i = std::size_t{0U}; i != n; ++i) {
    h ^= p[i];
    h *= kFnvPrime;
  }
  return h;
}

}  // namespace vrtt

std::uint64_t export_tt_bin(n::timetable const& tt,
                            std::int64_t const from,
                            std::int64_t const to,
                            fs::path const& file,
                            std::map<std::string, std::uint64_t>& counts) {
  static_assert(std::endian::native == std::endian::little);
  // locations
  auto loc_parent = std::vector<std::int32_t>{};
  auto loc_type = std::vector<std::uint8_t>{};
  auto loc_transfer_time = std::vector<std::uint16_t>{};
  auto loc_base = std::vector<std::uint32_t>{};
  auto loc_traffic = std::vector<std::uint8_t>{};
  auto loc_src = std::vector<std::uint32_t>{};
  auto loc_lat = std::vector<double>{};
  auto loc_lon = std::vector<double>{};
  auto id_offsets = std::vector<std::uint64_t>{0U};
  auto id_bytes = std::vector<char>{};
  for (auto i = 0U; i != tt.n_locations(); ++i) {
    auto const x = n::location_idx_t{i};
    auto const parent = tt.locations_.parents_[x];
    loc_parent.push_back(parent == n::location_idx_t::invalid()
                             ? -1
                             : static_cast<std::int32_t>(to_idx(parent)));
    loc_type.push_back(static_cast<std::uint8_t>(tt.locations_.types_[x]));
    loc_transfer_time.push_back(
        static_cast<std::uint16_t>(tt.locations_.transfer_time_[x].count()));
    loc_base.push_back(
        static_cast<std::uint32_t>(to_idx(tt.locations_.get_base_idx(x))));
    loc_traffic.push_back(n::any_route_at(tt, x) ? 1U : 0U);
    loc_src.push_back(
        static_cast<std::uint32_t>(to_idx(tt.locations_.src_[x])));
    loc_lat.push_back(tt.locations_.coordinates_[x].lat_);
    loc_lon.push_back(tt.locations_.coordinates_[x].lng_);
    auto const id = std::string_view{tt.locations_.ids_[x].view()};
    id_bytes.insert(end(id_bytes), begin(id), end(id));
    id_offsets.push_back(id_bytes.size());
  }
  // footpaths (CSR by source location, profile 0)
  auto fp_begin = std::vector<std::uint32_t>{0U};
  auto fp_to = std::vector<std::uint32_t>{};
  auto fp_minutes = std::vector<std::uint16_t>{};
  for (auto i = 0U; i != tt.n_locations(); ++i) {
    for (auto const& f :
         tt.locations_.footpaths_out_[0][n::location_idx_t{i}]) {
      fp_to.push_back(static_cast<std::uint32_t>(to_idx(f.target())));
      fp_minutes.push_back(static_cast<std::uint16_t>(f.duration().count()));
    }
    fp_begin.push_back(static_cast<std::uint32_t>(fp_to.size()));
  }
  // route stop sequences (CSR by route); flags bit0 in_allowed, bit1
  // out_allowed
  auto rs_begin = std::vector<std::uint32_t>{0U};
  auto rs_loc = std::vector<std::uint32_t>{};
  auto rs_flags = std::vector<std::uint8_t>{};
  for (auto r = 0U; r != tt.n_routes(); ++r) {
    auto const seq = tt.route_location_seq_[n::route_idx_t{r}];
    for (auto i = 0U; i != seq.size(); ++i) {
      auto const st = n::stop{seq[i]};
      rs_loc.push_back(static_cast<std::uint32_t>(to_idx(st.location_idx())));
      rs_flags.push_back(static_cast<std::uint8_t>(
          (st.in_allowed() ? 1U : 0U) | (st.out_allowed() ? 2U : 0U)));
    }
    rs_begin.push_back(static_cast<std::uint32_t>(rs_loc.size()));
  }
  // trip instances overlapping [from, to] and their events (CSR by trip, in
  // route stop order; -1 = no arrival at seq 0 / no departure at the last seq)
  auto trip_route = std::vector<std::uint32_t>{};
  auto trip_transport = std::vector<std::uint32_t>{};
  auto trip_day = std::vector<std::uint32_t>{};
  auto trip_first_dep = std::vector<std::int64_t>{};
  auto trip_last_arr = std::vector<std::int64_t>{};
  auto ev_begin = std::vector<std::uint64_t>{0U};
  auto ev_arr = std::vector<std::int64_t>{};
  auto ev_dep = std::vector<std::int64_t>{};
  auto const n_days = static_cast<std::uint32_t>(
      (tt.internal_interval_days().to_ - tt.internal_interval_days().from_)
          .count());
  auto const minutes = [](n::unixtime_t const t) {
    return static_cast<std::int64_t>(t.time_since_epoch().count());
  };
  for (auto r = 0U; r != tt.n_routes(); ++r) {
    auto const ri = n::route_idx_t{r};
    auto const n_stops =
        static_cast<n::stop_idx_t>(tt.route_location_seq_[ri].size());
    for (auto const t : tt.route_transport_ranges_[ri]) {
      for (auto d = 0U; d != n_days; ++d) {
        auto const day = n::day_idx_t{d};
        if (!tt.is_transport_active(t, day)) {
          continue;
        }
        auto const tr = n::transport{t, day};
        auto const first = minutes(tt.event_time(tr, 0U, n::event_type::kDep));
        auto const last = minutes(tt.event_time(
            tr, static_cast<n::stop_idx_t>(n_stops - 1U), n::event_type::kArr));
        if (last < from || first > to) {
          continue;
        }
        trip_route.push_back(r);
        trip_transport.push_back(static_cast<std::uint32_t>(to_idx(t)));
        trip_day.push_back(d);
        trip_first_dep.push_back(first);
        trip_last_arr.push_back(last);
        for (auto i = n::stop_idx_t{0U}; i != n_stops; ++i) {
          ev_arr.push_back(
              i == 0U ? std::int64_t{-1}
                      : minutes(tt.event_time(tr, i, n::event_type::kArr)));
          ev_dep.push_back(
              i == n_stops - 1U
                  ? std::int64_t{-1}
                  : minutes(tt.event_time(tr, i, n::event_type::kDep)));
        }
        ev_begin.push_back(ev_arr.size());
      }
    }
  }
  auto sections = std::vector<vrtt::section>{};
  sections.push_back(vrtt::make_section("loc_parent", loc_parent));
  sections.push_back(vrtt::make_section("loc_type", loc_type));
  sections.push_back(vrtt::make_section("loc_transfer", loc_transfer_time));
  sections.push_back(vrtt::make_section("loc_base", loc_base));
  sections.push_back(vrtt::make_section("loc_traffic", loc_traffic));
  sections.push_back(vrtt::make_section("loc_src", loc_src));
  sections.push_back(vrtt::make_section("loc_lat", loc_lat));
  sections.push_back(vrtt::make_section("loc_lon", loc_lon));
  sections.push_back(vrtt::make_section("loc_id_offsets", id_offsets));
  sections.push_back(vrtt::make_section("loc_id_bytes", id_bytes));
  sections.push_back(vrtt::make_section("fp_begin", fp_begin));
  sections.push_back(vrtt::make_section("fp_to", fp_to));
  sections.push_back(vrtt::make_section("fp_minutes", fp_minutes));
  sections.push_back(vrtt::make_section("rs_begin", rs_begin));
  sections.push_back(vrtt::make_section("rs_loc", rs_loc));
  sections.push_back(vrtt::make_section("rs_flags", rs_flags));
  sections.push_back(vrtt::make_section("trip_route", trip_route));
  sections.push_back(vrtt::make_section("trip_transport", trip_transport));
  sections.push_back(vrtt::make_section("trip_day", trip_day));
  sections.push_back(vrtt::make_section("trip_first_dep", trip_first_dep));
  sections.push_back(vrtt::make_section("trip_last_arr", trip_last_arr));
  sections.push_back(vrtt::make_section("ev_begin", ev_begin));
  sections.push_back(vrtt::make_section("ev_arr", ev_arr));
  sections.push_back(vrtt::make_section("ev_dep", ev_dep));

  auto const align8 = [](std::uint64_t const x) {
    return (x + 7U) & ~std::uint64_t{7U};
  };
  auto h = vrtt::header{};
  h.n_sections_ = static_cast<std::uint32_t>(sections.size());
  h.from_ = from;
  h.to_ = to;
  h.days_from_ = tt.internal_interval_days().from_.time_since_epoch().count();
  h.days_to_ = tt.internal_interval_days().to_.time_since_epoch().count();
  h.data_offset_ =
      sizeof(vrtt::header) + sections.size() * sizeof(vrtt::section_entry);
  auto dir = std::vector<vrtt::section_entry>{};
  auto offset = align8(h.data_offset_);
  for (auto const& sec : sections) {
    auto e = vrtt::section_entry{};
    if (sec.name_.size() >= sizeof(e.name_)) {
      throw std::runtime_error("section name too long");
    }
    std::memcpy(e.name_, sec.name_.data(), sec.name_.size());
    e.elem_size_ = sec.elem_size_;
    e.offset_ = offset;
    e.count_ = sec.bytes_.size() / sec.elem_size_;
    dir.push_back(e);
    counts[sec.name_] = e.count_;
    offset = align8(offset + sec.bytes_.size());
  }
  // data region: [data_offset, end); padding bytes are zero and part of the
  // checksum
  auto data = std::vector<std::uint8_t>(offset - h.data_offset_, 0U);
  for (auto i = 0U; i != sections.size(); ++i) {
    if (!sections[i].bytes_.empty()) {
      std::memcpy(data.data() + (dir[i].offset_ - h.data_offset_),
                  sections[i].bytes_.data(), sections[i].bytes_.size());
    }
  }
  h.checksum_ = vrtt::fnv1a(vrtt::kFnvOffset, data.data(), data.size());
  auto out = std::ofstream{file, std::ios::binary};
  out.write(reinterpret_cast<char const*>(&h), sizeof(h));
  out.write(
      reinterpret_cast<char const*>(dir.data()),
      static_cast<std::streamsize>(dir.size() * sizeof(vrtt::section_entry)));
  out.write(reinterpret_cast<char const*>(data.data()),
            static_cast<std::streamsize>(data.size()));
  out.close();
  if (!out) {
    throw std::runtime_error(fmt::format("write failed: {}", file.string()));
  }
  return h.checksum_;
}

// ------------------------------------------------ numeric timetable export
// Exports exactly what the pinned Nigiri RAPTOR scans (profile 0, scheduled
// timetable): locations with base/parent mapping and transfer times, the
// directed footpath graph, route stop sequences with boarding/alighting flags,
// and every transport instance (transport, day) overlapping [from, to] with
// absolute UTC event times in minutes. Block / stay-seated trips are already
// merged into one transport by the loader.
int cmd_export_tt(args const& a) {
  auto const l = loaded{a.str("data")};
  auto const& tt = *l.d_->tt_;
  auto const from = a.integer("from-unix-minutes");
  auto const to = a.integer("to-unix-minutes");
  auto const dir = fs::path{a.str("out")};
  auto const format = a.str("format", "csv");
  a.check_all_used();
  if (format != "csv" && format != "bin") {
    throw std::runtime_error("--format must be csv|bin");
  }
  if (to < from) {
    throw std::runtime_error("to < from");
  }
  if (fs::exists(dir)) {
    throw std::runtime_error(
        fmt::format("refusing to overwrite {}", dir.string()));
  }
  fs::create_directories(dir);
  if (format == "bin") {
    auto const t = clock_t_::now();
    auto counts = std::map<std::string, std::uint64_t>{};
    auto const checksum =
        export_tt_bin(tt, from, to, dir / "timetable.vrtt", counts);
    auto meta = std::ofstream{dir / "export.json"};
    meta << fmt::format(
        "{{\"tool\":\"motis-accessibility "
        "export-tt\",\"schema\":1,\"format\":\"bin\","
        "\"file\":\"timetable.vrtt\",\"magic\":\"VRTTEXP1\",\"version\":1,"
        "\"checksum_fnv1a64\":\"{:016x}\",\"from_unix_minutes\":{},\"to_unix_"
        "minutes\":{},"
        "\"n_locations\":{},\"n_routes\":{},\"n_route_stops\":{},\"n_"
        "footpaths\":{},"
        "\"n_trips\":{},\"n_events\":{},\"profile\":0,\"internal_interval_"
        "days\":[{},{}]}}\n",
        checksum, from, to, tt.n_locations(), tt.n_routes(), counts["rs_loc"],
        counts["fp_to"], counts["trip_route"], counts["ev_arr"],
        tt.internal_interval_days().from_.time_since_epoch().count(),
        tt.internal_interval_days().to_.time_since_epoch().count());
    fmt::println(stderr,
                 "export-tt (bin): trips={} events={} footpaths={} "
                 "load_ms={:.1f} write_ms={:.1f}",
                 counts["trip_route"], counts["ev_arr"], counts["fp_to"],
                 l.load_ms_, ms_since(t));
    return 0;
  }
  {
    auto out = std::ofstream{dir / "locations.csv"};
    out << "loc,id,src,lat,lon,parent,type,transfer_time,base,traffic\n";
    for (auto i = 0U; i != tt.n_locations(); ++i) {
      auto const x = n::location_idx_t{i};
      auto const parent = tt.locations_.parents_[x];
      out << i << ',' << std::string_view{tt.locations_.ids_[x].view()} << ','
          << to_idx(tt.locations_.src_[x]) << ','
          << fmt::format("{:.7f},{:.7f}", tt.locations_.coordinates_[x].lat_,
                         tt.locations_.coordinates_[x].lng_)
          << ','
          << (parent == n::location_idx_t::invalid()
                  ? std::string{"-1"}
                  : std::to_string(to_idx(parent)))
          << ',' << static_cast<int>(tt.locations_.types_[x]) << ','
          << static_cast<int>(tt.locations_.transfer_time_[x].count()) << ','
          << to_idx(tt.locations_.get_base_idx(x)) << ','
          << (n::any_route_at(tt, x) ? 1 : 0) << '\n';
    }
  }
  auto n_fp = std::size_t{0U};
  {
    auto out = std::ofstream{dir / "footpaths.csv"};
    out << "from,to,minutes\n";
    for (auto i = 0U; i != tt.n_locations(); ++i) {
      for (auto const& f :
           tt.locations_.footpaths_out_[0][n::location_idx_t{i}]) {
        out << i << ',' << to_idx(f.target()) << ',' << f.duration().count()
            << '\n';
        ++n_fp;
      }
    }
  }
  auto n_route_stops = std::size_t{0U};
  {
    auto out = std::ofstream{dir / "route_stops.csv"};
    out << "route,seq,loc,in_allowed,out_allowed\n";
    for (auto r = 0U; r != tt.n_routes(); ++r) {
      auto const seq = tt.route_location_seq_[n::route_idx_t{r}];
      for (auto i = 0U; i != seq.size(); ++i) {
        auto const st = n::stop{seq[i]};
        out << r << ',' << i << ',' << to_idx(st.location_idx()) << ','
            << (st.in_allowed() ? 1 : 0) << ',' << (st.out_allowed() ? 1 : 0)
            << '\n';
        ++n_route_stops;
      }
    }
  }
  auto n_trips = std::size_t{0U};
  auto n_events = std::size_t{0U};
  {
    auto trips = std::ofstream{dir / "trips.csv"};
    auto events = std::ofstream{dir / "events.csv"};
    trips << "trip,route,transport,day,first_dep,last_arr\n";
    events << "trip,seq,arr,dep\n";
    auto const n_days = static_cast<std::uint32_t>(
        (tt.internal_interval_days().to_ - tt.internal_interval_days().from_)
            .count());
    auto const minutes = [](n::unixtime_t const t) {
      return static_cast<std::int64_t>(t.time_since_epoch().count());
    };
    for (auto r = 0U; r != tt.n_routes(); ++r) {
      auto const ri = n::route_idx_t{r};
      auto const n_stops =
          static_cast<n::stop_idx_t>(tt.route_location_seq_[ri].size());
      for (auto const t : tt.route_transport_ranges_[ri]) {
        for (auto d = 0U; d != n_days; ++d) {
          auto const day = n::day_idx_t{d};
          if (!tt.is_transport_active(t, day)) {
            continue;
          }
          auto const tr = n::transport{t, day};
          auto const first =
              minutes(tt.event_time(tr, 0U, n::event_type::kDep));
          auto const last = minutes(
              tt.event_time(tr, static_cast<n::stop_idx_t>(n_stops - 1U),
                            n::event_type::kArr));
          if (last < from || first > to) {
            continue;
          }
          trips << n_trips << ',' << r << ',' << to_idx(t) << ',' << d << ','
                << first << ',' << last << '\n';
          for (auto i = n::stop_idx_t{0U}; i != n_stops; ++i) {
            auto const arr =
                i == 0U ? std::int64_t{-1}
                        : minutes(tt.event_time(tr, i, n::event_type::kArr));
            auto const dep =
                i == n_stops - 1U
                    ? std::int64_t{-1}
                    : minutes(tt.event_time(tr, i, n::event_type::kDep));
            events << n_trips << ',' << i << ',' << arr << ',' << dep << '\n';
            ++n_events;
          }
          ++n_trips;
        }
      }
    }
  }
  auto meta = std::ofstream{dir / "export.json"};
  meta << fmt::format(
      "{{\"tool\":\"motis-accessibility "
      "export-tt\",\"schema\":1,\"from_unix_minutes\":{},"
      "\"to_unix_minutes\":{},\"n_locations\":{},\"n_routes\":{},\"n_route_"
      "stops\":{},"
      "\"n_footpaths\":{},\"n_trips\":{},\"n_events\":{},\"profile\":0,"
      "\"internal_interval_days\":[{},{}]}}\n",
      from, to, tt.n_locations(), tt.n_routes(), n_route_stops, n_fp, n_trips,
      n_events, tt.internal_interval_days().from_.time_since_epoch().count(),
      tt.internal_interval_days().to_.time_since_epoch().count());
  fmt::println(
      stderr,
      "export-tt: routes={} trips={} events={} footpaths={} load_ms={:.1f}",
      tt.n_routes(), n_trips, n_events, n_fp, l.load_ms_);
  return 0;
}

// ------------------------------------------------- OSR connectors (stock)
int cmd_connectors(args const& a) {
  auto const l = loaded{a.str("data")};
  auto r = utl::init_from<motis::ep::routing>(*l.d_);
  if (!r.has_value() || !r->is_osr_loaded()) {
    throw std::runtime_error("connectors require street routing (OSM) data");
  }
  // --points: coordinates (osr::location); --stop-points: CSV with a `stop`
  // column (Nigiri location index) routed as stock tt_location places, i.e.
  // walking offsets plus zero-cost equivalent/meta stops exactly as the stock
  // endpoints start from a stop.
  auto points = std::vector<motis::place_t>{};
  if (a.has("stop-points")) {
    auto const t = read_csv(a.str("stop-points"));
    auto const c = t.col("stop");
    for (auto const& r : t.rows_) {
      auto const li = parse_num<std::uint32_t>(r.at(c));
      if (li >= l.d_->tt_->n_locations()) {
        throw std::runtime_error("stop-points entry out of range");
      }
      points.emplace_back(motis::tt_location{n::location_idx_t{li}});
    }
  } else {
    for (auto const& p : read_points(a.str("points"))) {
      points.emplace_back(osr::location{p, osr::kNoLevel});
    }
  }
  auto const dir_str = a.str("dir");
  if (dir_str != "forward" && dir_str != "backward") {
    throw std::runtime_error("--dir must be forward|backward");
  }
  auto const dir = dir_str == "forward" ? osr::direction::kForward
                                        : osr::direction::kBackward;
  auto const max = std::chrono::seconds{a.integer("max-seconds")};
  auto const max_matching = a.num("max-matching-distance", 25.0);
  auto const params = walk_params(a);
  auto const n_threads =
      static_cast<unsigned>(a.checked("threads", 1, 1, 4096));
  auto const out_path = a.str("out");
  a.check_all_used();

  auto const t = clock_t_::now();
  auto const results = macc::compute_connectors(
      *r, points, dir, max, max_matching, params, std::max(1U, n_threads));
  auto out = std::ofstream{out_path};
  out << "point,stop,minutes\n";
  auto n = std::size_t{0U};
  for (auto i = 0U; i != points.size(); ++i) {
    for (auto const& c : results[i]) {
      out << i << ',' << c.stop_ << ',' << c.minutes_ << '\n';
      ++n;
    }
  }
  fmt::println(stderr,
               "connectors: dir={} points={} connectors={} load_ms={:.1f} "
               "compute_ms={:.1f} peak_rss_kb={}",
               dir_str, points.size(), n, l.load_ms_, ms_since(t),
               peak_rss_kb());
  return 0;
}

// --------------------------------------------- OSR direct walk (stock fn)
int cmd_direct(args const& a) {
  auto const l = loaded{a.str("data")};
  auto r = utl::init_from<motis::ep::routing>(*l.d_);
  if (!r.has_value() || !r->is_osr_loaded()) {
    throw std::runtime_error("direct requires street routing (OSM) data");
  }
  auto const origins = read_points(a.str("origins"));
  auto const dests = read_points(a.str("dests"));
  auto const max_seconds = a.num("max-seconds");
  auto const radius = a.num("radius-m");
  auto const max_matching = a.num("max-matching-distance", 25.0);
  auto const params = walk_params(a);
  auto const n_threads =
      static_cast<unsigned>(a.checked("threads", 1, 1, 4096));
  auto const out_path = a.str("out");
  a.check_all_used();

  auto const t = clock_t_::now();
  auto results =
      std::vector<std::vector<std::pair<std::uint32_t, std::uint16_t>>>(
          origins.size());
  auto next = std::atomic_size_t{0U};
  auto worker = [&]() {
    for (auto i = next++; i < origins.size(); i = next++) {
      results[i] = macc::compute_direct(*r, origins[i], dests, max_seconds,
                                        radius, max_matching, params);
    }
  };
  auto threads = std::vector<std::thread>{};
  for (auto i = 0U; i != std::max(1U, n_threads); ++i) {
    threads.emplace_back(worker);
  }
  for (auto& th : threads) {
    th.join();
  }
  auto out = std::ofstream{out_path};
  out << "point,stop,minutes\n";  // "stop" column holds the destination index
  auto n = std::size_t{0U};
  for (auto i = 0U; i != origins.size(); ++i) {
    for (auto const& [d, m] : results[i]) {
      out << i << ',' << d << ',' << m << '\n';
      ++n;
    }
  }
  fmt::println(stderr, "direct: origins={} dests={} pairs={} compute_ms={:.1f}",
               origins.size(), dests.size(), n, ms_since(t));
  return 0;
}

// ------------------------------------------------------- output files
// The output files of one command must be different files. Two names are the
// same file if they resolve to one path (symbolic links followed, dangling
// ones too) or, for existing regular files, to one inode (hard links).
void check_output_files(
    std::vector<std::pair<std::string, std::string>> const& files) {
  auto const resolve = [](std::string const& name) {
    auto ec = std::error_code{};
    auto p = fs::absolute(fs::path{name}, ec);
    for (auto i = 0; i != 64 && fs::is_symlink(fs::symlink_status(p, ec));
         ++i) {
      auto const target = fs::read_symlink(p, ec);
      p = target.is_absolute() ? target : p.parent_path() / target;
    }
    auto const c = fs::weakly_canonical(p, ec);
    return ec ? p.lexically_normal() : c;
  };
  for (auto i = std::size_t{0U}; i != files.size(); ++i) {
    if (files[i].second.empty()) {
      continue;
    }
    auto const x = resolve(files[i].second);
    for (auto j = i + 1U; j != files.size(); ++j) {
      if (files[j].second.empty()) {
        continue;
      }
      auto const y = resolve(files[j].second);
      auto ec = std::error_code{};
      auto const one_inode = fs::is_regular_file(x, ec) &&
                             fs::is_regular_file(y, ec) &&
                             fs::equivalent(x, y, ec);
      if (x == y || (!ec && one_inode)) {
        throw std::runtime_error(
            fmt::format("{} and {} name the same file ({})", files[i].first,
                        files[j].first, x.string()));
      }
    }
  }
}

// Opens an output file and fails at once if that is not possible.
void open_output(std::ofstream& f,
                 fs::path const& path,
                 std::ios::openmode const mode,
                 std::string_view const option) {
  f.open(path, mode);
  if (!f) {
    throw std::runtime_error(
        fmt::format("{}: cannot open {} for writing", option, path.string()));
  }
}

// Keep any previous journey file until every itinerary and output has passed.
// Named pipes and devices are streams and must be opened at their actual path.
struct journey_output {
  fs::path target_, directory_, pending_;
  std::ofstream stream_;

  void open(fs::path const& path) {
    auto const status = fs::status(path);
    if (fs::exists(status) && !fs::is_regular_file(status)) {
      open_output(stream_, path, std::ios::out | std::ios::binary, "--journeys-out");
      return;
    }
    target_ = fs::is_symlink(path) ? fs::weakly_canonical(path.parent_path() / fs::read_symlink(path)) : path;
    auto name = (target_.parent_path() / ".motis-journeys-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) {
      throw std::runtime_error(fmt::format("--journeys-out: cannot open {} for writing", path.string()));
    }
    directory_ = name;
    pending_ = directory_ / "journeys";
    open_output(stream_, pending_, std::ios::out | std::ios::binary, "--journeys-out");
    if (fs::is_regular_file(status)) {
      fs::permissions(pending_, status.permissions());
    }
  }

  void publish() {
    if (!pending_.empty()) {
      fs::rename(pending_, target_);
    }
  }

  ~journey_output() {
    std::error_code ec;
    // Close before removing: an open file that is unlinked can stay behind
    // as a hidden file on network file systems and keep the directory.
    if (stream_.is_open()) {
      stream_.close();
    }
    if (!directory_.empty()) {
      fs::remove(pending_, ec);
      fs::remove(directory_, ec);
    }
  }
};

// r5r-style outputs of one window, shared by `route --r5r-out` and
// `r5r-reduce` (the computation is motis::accessibility::r5r_reducer).
// ttm.bin: magic "VRR5TTM1", u32 version 1, u32 n_dests, u32 n_percentiles,
// u32 n_departures, f64 percentiles[n_percentiles] (integers), then per origin
// (completion order) u32 origin + u16 minutes[n_dests][n_percentiles] (65535 =
// not reached within the cap at that percentile). accessibility.csv:
// origin,opportunity,percentile,cutoff,accessibility.
struct r5r_output {
  r5r_output(fs::path const& dir,
             std::uint32_t const n_dests,
             std::uint32_t const n_deps,
             std::vector<int> percentiles,
             std::vector<int> cutoffs_min,
             std::string const& decay_spec,
             std::vector<std::vector<double>> opportunities,
             std::vector<std::string> opportunity_names)
      : red_{n_dests,
             n_deps,
             std::move(percentiles),
             std::move(cutoffs_min),
             decay_spec,
             std::move(opportunities),
             std::move(opportunity_names)} {
    fs::create_directories(dir);
    open_output(ttm_, dir / "ttm.bin", std::ios::out | std::ios::binary,
                "--r5r-out");
    ttm_.write("VRR5TTM1", 8);
    auto const hdr = std::array<std::uint32_t, 4>{
        1U, red_.n_dests_, static_cast<std::uint32_t>(red_.percentiles_.size()),
        red_.n_deps_};
    ttm_.write(reinterpret_cast<char const*>(hdr.data()), sizeof(hdr));
    for (auto const pc : red_.percentiles_) {
      auto const d = static_cast<double>(pc);
      ttm_.write(reinterpret_cast<char const*>(&d), sizeof(d));
    }
    open_output(acc_, dir / "accessibility.csv", std::ios::out, "--r5r-out");
    acc_ << "origin,opportunity,percentile,cutoff,accessibility\n";
  }

  // buf: n_deps x n_dests travel minutes (departure-major), `unreachable` =
  // none
  template <typename T>
  void origin(std::uint32_t const o, T const* buf, T const unreachable) {
    auto ttm = std::vector<std::uint16_t>{};
    auto acc = std::vector<double>{};
    red_.reduce(buf, unreachable, ttm, acc);
    auto const n_p = red_.percentiles_.size();
    auto const n_c = red_.cutoffs_min_.size();
    auto lines = std::string{};
    for (auto oi = 0U; oi != red_.opportunities_.size(); ++oi) {
      for (auto pi = 0U; pi != n_p; ++pi) {
        for (auto ci = 0U; ci != n_c; ++ci) {
          lines += fmt::format("{},{},{},{},{:.17g}\n", o,
                               red_.opportunity_names_[oi],
                               red_.percentiles_[pi], red_.cutoffs_min_[ci],
                               acc[(oi * n_p + pi) * n_c + ci]);
        }
      }
    }
    auto const lock = std::lock_guard{mutex_};
    ttm_.write(reinterpret_cast<char const*>(&o), sizeof(o));
    ttm_.write(
        reinterpret_cast<char const*>(ttm.data()),
        static_cast<std::streamsize>(ttm.size() * sizeof(std::uint16_t)));
    acc_ << lines;
  }

  void close() {
    ttm_.close();
    acc_.close();
    if (!ttm_ || !acc_) {
      throw std::runtime_error("r5r write failed");
    }
  }

  macc::r5r_reducer red_;
  std::ofstream ttm_, acc_;
  std::mutex mutex_;
};

// r5r-selftest: hand-ranked boundaries. With N travel times that are a
// permutation of 1..N minutes, percentile p is the value at rank ceil(p * N /
// 100) (counted from 1), here obtained by counting: the smallest rank k with
// 100 * k >= p * N. Checks every p in 1..100 for N in {1, 2, 3, 7, 30, 99, 100,
// 101, 120, 150, 151, 1440}, through r5r_output itself (one origin, one
// destination). Exit 0 if all agree.
int cmd_r5r_selftest(args const& a) {
  auto const dir = fs::path{a.str("out")};
  a.check_all_used();
  auto failures = 0;
  auto checked = 0;
  for (auto const n : {1, 2, 3, 7, 30, 99, 100, 101, 120, 150, 151, 1440}) {
    auto ps = std::vector<int>{};
    for (auto p = 1; p <= 100; ++p) {
      ps.push_back(p);
    }
    auto buf = std::vector<std::uint16_t>(static_cast<std::size_t>(n));
    for (auto i = 0; i != n; ++i) {
      buf[static_cast<std::size_t>(i)] =
          static_cast<std::uint16_t>(((i * 37) % n) + 1);  // a permutation
    }
    auto const sub = dir / fmt::format("n{}", n);
    {
      auto out = r5r_output{
          sub, 1U, static_cast<std::uint32_t>(n), ps, {}, "step", {}, {}};
      out.origin(0U, buf.data(), std::uint16_t{0xFFFFU});
      out.close();
    }
    auto in = std::ifstream{sub / "ttm.bin", std::ios::binary};
    auto bytes = std::vector<char>((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
    auto const off = 8U + 16U + 8U * ps.size() + 4U;
    for (auto pi = 0U; pi != ps.size(); ++pi) {
      auto v = std::uint16_t{};
      std::memcpy(&v, bytes.data() + off + 2U * pi, 2U);
      auto k = 1;
      while (100 * k < ps[pi] * n) {
        ++k;
      }
      ++checked;
      if (v != k) {
        ++failures;
        fmt::println("N={} p={}: got {} expected {}", n, ps[pi], v, k);
      }
    }
  }
  fmt::println("{{\"r5r_selftest_checked\":{},\"failures\":{}}}", checked,
               failures);
  return failures == 0 ? 0 : 3;
}

// r5r-reduce: the same r5r-style outputs from a raw `route --out` stream (the
// output-equivalent "raw stream + reducer" path).
int cmd_r5r_reduce(args const& a) {
  auto const stream = fs::path{a.str("stream")};
  auto const dir = fs::path{a.str("r5r-out")};
  auto in = std::ifstream{stream, std::ios::binary};
  if (!in) {
    throw std::runtime_error(fmt::format("cannot open {}", stream.string()));
  }
  // every read must deliver exactly the bytes the format requires
  auto const read_exact = [&](void* dst, std::size_t const n,
                              std::string_view const what) {
    in.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
    if (static_cast<std::size_t>(in.gcount()) != n) {
      throw std::runtime_error(fmt::format(
          "truncated stream: {} ({} of {} bytes)", what, in.gcount(), n));
    }
  };
  char magic[8];
  read_exact(magic, 8, "magic");
  if (std::string_view{magic, 8} != "VRTTMATX") {
    throw std::runtime_error("not a route stream");
  }
  auto hdr = std::array<std::uint32_t,
                        6>{};  // version, n_total, n_dests, n_dep, from, to
  read_exact(hdr.data(), sizeof(hdr), "header");
  auto cap = std::uint16_t{};
  auto flags = std::uint8_t{};
  auto target = std::uint8_t{};
  read_exact(&cap, 2, "header");
  read_exact(&flags, 1, "header");
  read_exact(&target, 1, "header");
  auto reserved = std::array<char, 20>{};
  read_exact(reserved.data(), reserved.size(), "header");
  if (hdr[0] != 1U) {
    throw std::runtime_error(fmt::format(
        "unsupported stream version {}{}", hdr[0],
        hdr[0] == kSparseFormatVersion
            ? " (sparse; convert it with `stream-decode` first)"
            : ""));
  }
  auto const n_dests = hdr[2];
  auto const n_deps = hdr[3];
  if (n_deps == 0U) {
    throw std::runtime_error("stream n_departures must be at least 1");
  }
  auto departures = std::vector<std::int64_t>(n_deps);
  read_exact(departures.data(), 8U * n_deps, "departures");
  auto const percentiles = parse_strictly_increasing(a.str("percentiles", "50"),
                                                     1, 100, "percentiles");
  auto cutoffs_min = std::vector<int>{};
  auto opportunities = opportunity_data{};
  auto decay_spec = std::string{"step"};
  if (a.has("opportunities")) {
    cutoffs_min =
        parse_strictly_increasing(a.str("cutoffs"), 1, 240, "cutoffs");
    decay_spec = a.str("decay", "step");
    opportunities = read_opportunities(a, n_dests);
  }
  a.check_all_used();
  auto out = r5r_output{dir,
                        n_dests,
                        n_deps,
                        percentiles,
                        cutoffs_min,
                        decay_spec,
                        opportunities.values_,
                        opportunities.names_};
  auto const block = static_cast<std::size_t>(n_deps) * n_dests;
  // optional transfers (u8) and egress-stop (u32) blocks, read and discarded
  auto const extra =
      ((flags & 1U) ? block : 0U) + ((flags & 2U) ? 4U * block : 0U);
  auto tail = std::vector<char>(extra);
  auto const read_origins = [&](auto const type_tag) {
    auto seen = std::unordered_set<std::uint32_t>{};
    using T = std::decay_t<decltype(type_tag)>;
    auto buf = std::vector<T>(block);
    while (true) {
      auto o = std::uint32_t{};
      in.read(reinterpret_cast<char*>(&o), sizeof(o));
      if (in.gcount() == 0 && in.eof()) {
        break;  // clean end: no bytes after the last complete record
      }
      if (in.gcount() != sizeof(o)) {
        throw std::runtime_error(fmt::format(
            "truncated stream: {} trailing byte(s), not a complete origin id",
            in.gcount()));
      }
      if (!seen.insert(o).second) {
        throw std::runtime_error(
            fmt::format("duplicate stream record for origin {}", o));
      }
      read_exact(buf.data(), block * sizeof(T), "travel-time block");
      read_exact(tail.data(), extra, "transfer / egress-stop block");
      out.origin(o, buf.data(), std::numeric_limits<T>::max());
    }
  };
  if (flags & 4U) {
    read_origins(std::uint16_t{});
  } else {
    read_origins(std::uint8_t{});
  }
  out.close();
  return 0;
}

// `stream-decode --in S2.bin --out S1.bin`: rewrites a version-2 (sparse)
// stream as the version-1 stream the same run writes with the default
// encoding: same header (version 1), departures and records in file order.
int cmd_stream_decode(args const& a) {
  auto const in_path = fs::path{a.str("in")};
  auto const out_path = fs::path{a.str("out")};
  a.check_all_used();
  auto in = std::ifstream{in_path, std::ios::binary};
  if (!in) {
    throw std::runtime_error(fmt::format("cannot open {}", in_path.string()));
  }
  auto const read_exact = [&](void* dst, std::size_t const n,
                              std::string_view const what) {
    in.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
    if (static_cast<std::size_t>(in.gcount()) != n) {
      throw std::runtime_error(fmt::format(
          "truncated stream: {} ({} of {} bytes)", what, in.gcount(), n));
    }
  };
  auto hdr = std::array<char, 56>{};
  read_exact(hdr.data(), hdr.size(), "header");
  if (std::string_view{hdr.data(), 8} != "VRTTMATX") {
    throw std::runtime_error("not a route stream");
  }
  auto version = std::uint32_t{};
  auto n_dests = std::uint32_t{};
  auto n_deps = std::uint32_t{};
  std::memcpy(&version, hdr.data() + 8, 4);
  std::memcpy(&n_dests, hdr.data() + 16, 4);
  std::memcpy(&n_deps, hdr.data() + 20, 4);
  auto const flags = static_cast<std::uint8_t>(hdr[34]);
  if (version != kSparseFormatVersion) {
    throw std::runtime_error(
        fmt::format("stream-decode expects version 2, got {}", version));
  }
  if (flags & ~7U) {
    throw std::runtime_error(fmt::format("unknown stream flags {}", flags));
  }
  if (n_deps == 0U) {
    throw std::runtime_error("stream n_departures must be at least 1");
  }
  auto const in_size = fs::file_size(in_path);
  if (std::size_t{8U} * n_deps > in_size) {
    throw std::runtime_error(fmt::format(
        "stream declares {} departures but has {} bytes", n_deps, in_size));
  }
  auto deps = std::vector<char>(std::size_t{8U} * n_deps);
  read_exact(deps.data(), deps.size(), "departures");
  auto const cells = static_cast<std::size_t>(n_deps) * n_dests;
  auto const tt_size = (flags & 4U) ? 2U : 1U;
  auto const has_tr = (flags & 1U) != 0U;
  auto const has_via = (flags & 2U) != 0U;
  auto const cell_bytes = tt_size + (has_tr ? 1U : 0U) + (has_via ? 4U : 0U);
  auto const dense_bytes = cells * cell_bytes;
  auto const bitmap_bytes = (cells + 7U) / 8U;

  // Never write into the input (same path, symlink or hard link). The output
  // goes to a new uniquely named file next to OUT (created exclusively, so no
  // existing file is touched) and is renamed to OUT only after the whole input
  // decoded; on any error only that file is removed.
  if (fs::exists(out_path) && fs::equivalent(in_path, out_path)) {
    throw std::runtime_error(fmt::format(
        "stream-decode: {} is the input stream", out_path.string()));
  }
  auto tmpl = out_path.string() + ".partial-XXXXXX";
  auto const fd = ::mkstemp(tmpl.data());
  if (fd < 0) {
    throw std::runtime_error(
        fmt::format("cannot create a temporary file next to {}",
                    out_path.string()));
  }
  struct partial_file {
    ~partial_file() {
      if (f_ != nullptr) {
        std::fclose(f_);
      }
      if (!done_) {
        auto ec = std::error_code{};
        fs::remove(path_, ec);
      }
    }
    fs::path path_;
    std::FILE* f_{nullptr};
    bool done_{false};
  } partial{fs::path{tmpl}};
  partial.f_ = ::fdopen(fd, "wb");
  if (partial.f_ == nullptr) {
    ::close(fd);
    throw std::runtime_error(fmt::format("cannot open {}", tmpl));
  }
  auto const write = [&](void const* src, std::size_t const n) {
    if (std::fwrite(src, 1U, n, partial.f_) != n) {
      throw std::runtime_error("write failed");
    }
  };
  auto const v1 = kFormatVersion;
  std::memcpy(hdr.data() + 8, &v1, 4);
  write(hdr.data(), hdr.size());
  write(deps.data(), deps.size());

  // Buffers are sized from the header only once a record needs them, and only
  // after the bytes that record must contain are known to be in the file.
  auto const remaining = [&]() {
    return in_size - static_cast<std::uintmax_t>(in.tellg());
  };
  auto dense = std::vector<char>{};
  auto bitmap = std::vector<std::uint8_t>{};
  auto payload = std::vector<char>{};
  auto seen = std::unordered_set<std::uint32_t>{};
  auto n_records = std::uint64_t{0U};
  auto n_sparse = std::uint64_t{0U};
  while (true) {
    auto o = std::uint32_t{};
    in.read(reinterpret_cast<char*>(&o), sizeof(o));
    if (in.gcount() == 0 && in.eof()) {
      break;
    }
    if (in.gcount() != sizeof(o)) {
      throw std::runtime_error("truncated stream: incomplete origin id");
    }
    if (!seen.insert(o).second) {
      throw std::runtime_error(
          fmt::format("duplicate stream record for origin {}", o));
    }
    auto tag = std::uint8_t{};
    read_exact(&tag, 1U, "record encoding");
    if (tag == kRecordDense) {
      if (dense_bytes > remaining()) {
        throw std::runtime_error(fmt::format(
            "truncated stream: dense record of origin {} needs {} bytes", o,
            dense_bytes));
      }
      dense.resize(dense_bytes);
      read_exact(dense.data(), dense.size(), "dense record");
    } else if (tag == kRecordBitmap) {
      ++n_sparse;
      if (4U + bitmap_bytes > remaining()) {
        throw std::runtime_error(fmt::format(
            "truncated stream: bitmap of origin {} needs {} bytes", o,
            4U + bitmap_bytes));
      }
      auto n = std::uint32_t{};
      read_exact(&n, 4U, "reached count");
      bitmap.resize(bitmap_bytes);
      read_exact(bitmap.data(), bitmap.size(), "bitmap");
      auto count = std::size_t{0U};
      for (auto i = std::size_t{0U}; i != cells; ++i) {
        count += (bitmap[i / 8U] >> (i % 8U)) & 1U;
      }
      if (cells % 8U != 0U && (bitmap.back() >> (cells % 8U)) != 0U) {
        throw std::runtime_error("bitmap padding bits set");
      }
      if (count != n) {
        throw std::runtime_error(
            fmt::format("bitmap holds {} cells, count says {}", count, n));
      }
      if (static_cast<std::uintmax_t>(n) * cell_bytes > remaining()) {
        throw std::runtime_error(fmt::format(
            "truncated stream: bitmap payload of origin {} needs {} bytes", o,
            static_cast<std::uintmax_t>(n) * cell_bytes));
      }
      payload.resize(static_cast<std::size_t>(n) * cell_bytes);
      read_exact(payload.data(), payload.size(), "bitmap payload");
      dense.resize(dense_bytes);  // cells <= 8 x bitmap bytes read
      auto* d_tt = dense.data();
      auto* d_tr = d_tt + cells * tt_size;
      auto* d_via = d_tr + (has_tr ? cells : 0U);
      std::memset(d_tt, 0xFF, dense.size());  // unreachable / 255 / no stop
      auto const* p_tt = payload.data();
      auto const* p_tr = p_tt + static_cast<std::size_t>(n) * tt_size;
      auto const* p_via = p_tr + (has_tr ? n : 0U);
      auto r = std::size_t{0U};
      for (auto i = std::size_t{0U}; i != cells; ++i) {
        if (((bitmap[i / 8U] >> (i % 8U)) & 1U) == 0U) {
          continue;
        }
        std::memcpy(d_tt + i * tt_size, p_tt + r * tt_size, tt_size);
        if (has_tr) {
          d_tr[i] = p_tr[r];
        }
        if (has_via) {
          std::memcpy(d_via + i * 4U, p_via + r * 4U, 4U);
        }
        ++r;
      }
    } else {
      throw std::runtime_error(
          fmt::format("unknown record encoding {} for origin {}", tag, o));
    }
    write(&o, sizeof(o));
    write(dense.data(), dense.size());
    ++n_records;
  }
  auto const f = partial.f_;
  partial.f_ = nullptr;
  if (std::fclose(f) != 0) {
    throw std::runtime_error("write failed");
  }
  fs::rename(partial.path_, out_path);
  partial.done_ = true;
  fmt::println(stderr, "decoded {} records ({} bitmap, {} dense)", n_records,
               n_sparse, n_records - n_sparse);
  return 0;
}

// `journeys-decode --in J.bin --out J.csv`: writes the CSV that
// --journeys-format csv writes for the rows of a binary journey file (README
// "Journey file format"), in file order. The whole input is checked: header,
// tags, row structure, varints and the end record with its row and byte
// counts, which must be the last bytes of the file. The CSV goes to a new,
// uniquely named OUT.partial-XXXXXX (created exclusively) that is renamed to
// OUT only after the whole input decoded and removed on any error.
int cmd_journeys_decode(args const& a) {
  auto const in_path = fs::path{a.str("in")};
  auto const out_path = fs::path{a.str("out")};
  a.check_all_used();
  auto const in = std::unique_ptr<std::FILE, decltype(&std::fclose)>{
      std::fopen(in_path.c_str(), "rb"), &std::fclose};
  if (in == nullptr) {
    throw std::runtime_error(fmt::format("cannot open {}", in_path.string()));
  }
  if (fs::exists(out_path) && fs::equivalent(in_path, out_path)) {
    throw std::runtime_error(fmt::format(
        "journeys-decode: {} is the input file", out_path.string()));
  }

  auto buf = std::vector<unsigned char>(std::size_t{1U} << 20U);
  auto pos = std::size_t{0U};
  auto end = std::size_t{0U};
  auto offset = std::uint64_t{0U};  // bytes consumed
  auto const get = [&]() -> int {
    if (pos == end) {
      end = std::fread(buf.data(), 1U, buf.size(), in.get());
      pos = 0U;
      if (end == 0U) {
        if (std::ferror(in.get()) != 0) {
          throw std::runtime_error(
              fmt::format("cannot read {}", in_path.string()));
        }
        return -1;
      }
    }
    ++offset;
    return buf[pos++];
  };
  auto const fail = [&](std::uint64_t const at, std::string_view const what) {
    throw std::runtime_error(fmt::format(
        "{}: not a valid journey file: {} at byte {}", in_path.string(), what,
        at));
  };
  auto const fixed = [&](std::size_t const n, std::string_view const what) {
    auto v = std::uint64_t{0U};
    for (auto i = 0U; i != n; ++i) {
      auto const c = get();
      if (c < 0) {
        fail(offset, fmt::format("file ends inside the {}", what));
      }
      v |= static_cast<std::uint64_t>(c) << (8U * i);
    }
    return v;
  };
  auto const varint = [&]() {
    auto const at = offset;
    auto u = std::uint64_t{0U};
    for (auto i = 0U;; ++i) {
      auto const c = get();
      if (c < 0) {
        fail(at, "file ends inside a record");
      }
      if (i == 9U && c > 1) {
        fail(at, "integer longer than 64 bits");
      }
      u |= static_cast<std::uint64_t>(c & 0x7F) << (7U * i);
      if ((c & 0x80) == 0) {
        if (c == 0 && i != 0U) {
          fail(at, "overlong integer encoding");
        }
        break;
      }
    }
    return static_cast<std::int64_t>(u >> 1U) ^
           -static_cast<std::int64_t>(u & 1U);
  };

  auto magic = std::string{};
  for (auto i = 0U; i != macc::kJourneyMagic.size(); ++i) {
    auto const c = get();
    if (c < 0) {
      fail(offset, "file ends inside the header");
    }
    magic.push_back(static_cast<char>(c));
  }
  if (magic != macc::kJourneyMagic) {
    fail(0U, fmt::format("magic is not {}", macc::kJourneyMagic));
  }
  if (auto const version = fixed(4U, "header"); version != macc::kJourneyVersion) {
    fail(8U, fmt::format("version {} (this tool reads {})", version,
                         macc::kJourneyVersion));
  }
  if (fixed(4U, "header") != 0U) {
    fail(12U, "reserved header field is not 0");
  }

  auto tmpl = out_path.string() + ".partial-XXXXXX";
  auto const fd = ::mkstemp(tmpl.data());
  if (fd < 0) {
    throw std::runtime_error(
        fmt::format("cannot create a temporary file next to {}",
                    out_path.string()));
  }
  struct partial_file {
    ~partial_file() {
      if (f_ != nullptr) {
        std::fclose(f_);
      }
      if (!done_) {
        auto ec = std::error_code{};
        fs::remove(path_, ec);
      }
    }
    fs::path path_;
    std::FILE* f_{nullptr};
    bool done_{false};
  } partial{fs::path{tmpl}};
  partial.f_ = ::fdopen(fd, "wb");
  if (partial.f_ == nullptr) {
    ::close(fd);
    throw std::runtime_error(fmt::format("cannot open {}", tmpl));
  }
  auto csv = std::string{macc::kJourneyCsvHeader};
  auto const flush = [&]() {
    if (std::fwrite(csv.data(), 1U, csv.size(), partial.f_) != csv.size()) {
      throw std::runtime_error("write failed");
    }
    csv.clear();
  };

  auto v = std::array<std::int64_t, 6>{};
  auto const read = [&](std::size_t const n) {
    for (auto i = 0U; i != n; ++i) {
      v[i] = varint();
    }
  };
  auto const out = std::back_inserter(csv);
  auto rows = std::uint64_t{0U};
  auto in_row = false;
  while (true) {
    auto const at = offset;
    auto const tag = get();
    if (tag < 0) {
      fail(at, in_row ? "file ends inside a row"
                      : "no end record (file cut or writer did not finish)");
    }
    // D, T and the end record come between rows; legs and E inside one.
    if (std::string_view{"DTARXF?EZ"}.find(static_cast<char>(tag)) ==
        std::string_view::npos) {
      fail(at, fmt::format("unknown tag {}", tag));
    }
    if ((tag == 'D' || tag == 'T' || tag == macc::kJourneyEnd) == in_row) {
      fail(at, fmt::format("'{}' {} a row", static_cast<char>(tag),
                           in_row ? "inside" : "outside"));
    }
    switch (tag) {
      case 'D':
        read(6U);
        fmt::format_to(out, "{},{},{},{},{},D+{}\n", v[0], v[1], v[2], v[3],
                       v[4], v[5]);
        ++rows;
        break;
      case 'T':
        read(5U);
        fmt::format_to(out, "{},{},{},{},{},", v[0], v[1], v[2], v[3], v[4]);
        ++rows;
        in_row = true;
        break;
      case 'A':
        read(3U);
        fmt::format_to(out, "A{}>{}+{};", v[0], v[1], v[2]);
        break;
      case 'R':
        read(5U);
        fmt::format_to(out, "R{}/{}/{}/{}/{};", v[0], v[1], v[2], v[3], v[4]);
        break;
      case 'X':
        read(2U);
        fmt::format_to(out, "X{}+{};", v[0], v[1]);
        break;
      case 'F':
        read(3U);
        fmt::format_to(out, "F{}>{}+{};", v[0], v[1], v[2]);
        break;
      case '?': csv.append("?;"); break;
      case 'E':
        read(2U);
        fmt::format_to(out, "E{}+{}\n", v[0], v[1]);
        in_row = false;
        break;
      case macc::kJourneyEnd: {
        auto const n_rows = fixed(8U, "end record");
        auto const n_bytes = fixed(8U, "end record");
        if (n_rows != rows) {
          fail(at, fmt::format("end record counts {} rows, file has {}",
                               n_rows, rows));
        }
        if (n_bytes != at - macc::kJourneyHeaderBytes) {
          fail(at, fmt::format("end record counts {} bytes, file has {}",
                               n_bytes, at - macc::kJourneyHeaderBytes));
        }
        if (get() >= 0) {
          fail(offset - 1U, "bytes after the end record");
        }
        flush();
        auto const f = partial.f_;
        partial.f_ = nullptr;
        if (std::fclose(f) != 0) {
          throw std::runtime_error("write failed");
        }
        fs::rename(partial.path_, out_path);
        partial.done_ = true;
        fmt::println(stderr, "decoded {} journey rows", rows);
        return 0;
      }
      default: fail(at, fmt::format("unknown tag {}", tag));
    }
    if (csv.size() >= std::size_t{1U} << 20U) {
      flush();
    }
  }
}

// ---------------------------------------------------------------- route
// --egress-stats: work counters of the destination egress loop and the
// occupancy of the finished rows (one row = one departure of one origin).
// `bitmap_bytes` sizes a row as a presence bitmap (ceil(n_dests / 8) bytes)
// plus the stream's per-cell bytes for reached cells only; `best_bytes` takes
// the smaller of that and the dense row, row by row.
struct egress_stats_t {
  std::uint64_t stops_with_egress_{};  // summed over queries
  std::uint64_t stops_reached_{};  // stops with egress and a valid arrival
  std::uint64_t links_total_{};  // egress links of the reached stops
  std::uint64_t links_within_cap_{};
  std::uint64_t links_improved_{};
  std::uint64_t rows_{};
  std::uint64_t reached_cells_{};
  std::uint64_t dense_bytes_{};
  std::uint64_t bitmap_bytes_{};
  std::uint64_t best_bytes_{};
  std::array<std::uint64_t, 11> reached_decile_{};  // floor(10 * fraction)

  template <typename T>
  void add_rows(T const* tt,
                std::uint32_t const n_rows,
                std::uint32_t const n_dests,
                T const unreachable,
                bool const with_transfers,
                bool const with_via) {
    auto const cell = sizeof(T) + (with_transfers ? 1U : 0U) +
                      (with_via ? 4U : 0U);
    for (auto r = 0U; r != n_rows; ++r) {
      auto const* row = tt + static_cast<std::size_t>(r) * n_dests;
      auto reached = std::uint64_t{0U};
      for (auto d = 0U; d != n_dests; ++d) {
        reached += row[d] != unreachable ? 1U : 0U;
      }
      auto const dense = std::uint64_t{n_dests} * cell;
      auto const bitmap = (std::uint64_t{n_dests} + 7U) / 8U + reached * cell;
      ++rows_;
      reached_cells_ += reached;
      dense_bytes_ += dense;
      bitmap_bytes_ += bitmap;
      best_bytes_ += std::min(dense, bitmap);
      ++reached_decile_[n_dests == 0U ? 0U : (10U * reached) / n_dests];
    }
  }

  void merge(egress_stats_t const& o) {
    stops_with_egress_ += o.stops_with_egress_;
    stops_reached_ += o.stops_reached_;
    links_total_ += o.links_total_;
    links_within_cap_ += o.links_within_cap_;
    links_improved_ += o.links_improved_;
    rows_ += o.rows_;
    reached_cells_ += o.reached_cells_;
    dense_bytes_ += o.dense_bytes_;
    bitmap_bytes_ += o.bitmap_bytes_;
    best_bytes_ += o.best_bytes_;
    for (auto i = 0U; i != reached_decile_.size(); ++i) {
      reached_decile_[i] += o.reached_decile_[i];
    }
  }

  std::string json() const {
    return fmt::format(
        "{{\"stops_with_egress\":{},\"stops_reached\":{},\"links_total\":{},"
        "\"links_within_cap\":{},\"links_improved\":{},\"rows\":{},"
        "\"reached_cells\":{},\"dense_bytes\":{},\"bitmap_bytes\":{},"
        "\"best_bytes\":{},\"reached_decile\":[{}]}}",
        stops_with_egress_, stops_reached_, links_total_, links_within_cap_,
        links_improved_, rows_, reached_cells_, dense_bytes_, bitmap_bytes_,
        best_bytes_, fmt::join(reached_decile_, ","));
  }
};

// --row-digest: per record, cista::hash (FNV-1a 64 unless cista is built with
// wyhash or XXH3) chained over the bytes a
// version-1 stream record holds (u32 origin, travel times, then the optional
// transfers and egress-stop blocks). Records are combined by a wrapping sum
// and an xor, so the digest does not depend on thread completion order.
struct row_digest_t {
  std::uint64_t sum_{};
  std::uint64_t xor_{};
  std::uint64_t records_{};

  template <typename T>
  static std::string_view bytes(std::vector<T> const& v) {
    return {reinterpret_cast<char const*>(v.data()), v.size() * sizeof(T)};
  }

  template <typename T>
  void add(std::uint32_t const o,
           std::vector<T> const& tt,
           std::vector<std::uint8_t> const& tr,
           std::vector<std::uint32_t> const& via) {
    auto h = cista::hash(
        std::string_view{reinterpret_cast<char const*>(&o), sizeof(o)});
    h = cista::hash(bytes(tt), h);
    if (!tr.empty()) {
      h = cista::hash(bytes(tr), h);
    }
    if (!via.empty()) {
      h = cista::hash(bytes(via), h);
    }
    sum_ += h;
    xor_ ^= h;
    ++records_;
  }

  void merge(row_digest_t const& o) {
    sum_ += o.sum_;
    xor_ ^= o.xor_;
    records_ += o.records_;
  }
};

// Version-2 record payload choice. A record covers n_departures x n_dests
// cells in [dep][dest] order. The bitmap payload is: u32 reached count, a
// presence bitmap of ceil(cells / 8) bytes (cell i is bit i % 8 of byte i / 8,
// set iff its travel time is not unreachable; padding bits zero), then the
// travel times of the reached cells in cell order, then their transfer codes
// and egress stops if the stream carries those blocks. Unreached cells always
// hold unreachable / 255 / 0xFFFFFFFF, so the dense record is recovered
// exactly. Returns true and fills `enc` when the bitmap payload is smaller.
template <typename T>
bool encode_bitmap(std::vector<T> const& tt,
                   std::vector<std::uint8_t> const& tr,
                   std::vector<std::uint32_t> const& via,
                   T const unreachable,
                   std::vector<char>& enc) {
  auto const cells = tt.size();
  auto reached = std::size_t{0U};
  for (auto const v : tt) {
    reached += v != unreachable ? 1U : 0U;
  }
  auto const cell_bytes =
      sizeof(T) + (tr.empty() ? 0U : 1U) + (via.empty() ? 0U : 4U);
  auto const bitmap_bytes = (cells + 7U) / 8U;
  auto const sparse = 4U + bitmap_bytes + reached * cell_bytes;
  if (sparse >= cells * cell_bytes || reached > 0xFFFFFFFFU) {
    return false;
  }
  enc.assign(sparse, char{0});
  auto const n = static_cast<std::uint32_t>(reached);
  std::memcpy(enc.data(), &n, 4U);
  auto* bits = reinterpret_cast<std::uint8_t*>(enc.data() + 4U);
  auto* vals = enc.data() + 4U + bitmap_bytes;
  auto* trs = vals + reached * sizeof(T);
  auto* vias = trs + (tr.empty() ? 0U : reached);
  auto r = std::size_t{0U};
  for (auto i = std::size_t{0U}; i != cells; ++i) {
    if (tt[i] == unreachable) {
      continue;
    }
    bits[i / 8U] |= static_cast<std::uint8_t>(1U << (i % 8U));
    std::memcpy(vals + r * sizeof(T), &tt[i], sizeof(T));
    if (!tr.empty()) {
      trs[r] = static_cast<char>(tr[i]);
    }
    if (!via.empty()) {
      std::memcpy(vias + r * 4U, &via[i], 4U);
    }
    ++r;
  }
  return true;
}

// ------------------------------------------ transfer pruning (opt-in)
// `prune-transfers` computes the kept set of footpaths a search may board
// after (nigiri/routing/transfer_pruning.h) for profile 0, the transit classes
// and the default transfer time settings, which is what `route` searches
// with, and writes it to a file that `route --prune-transfers FILE` reads.
// File: "FILTRAK1", u32 version 1, u32 profile, u32 class mask, u64 footpath
// count, u64 footpath fingerprint, then one byte (0/1) per footpath in the
// order of tt.locations_.footpaths_out_[0].
constexpr auto kPruneMagic = std::string_view{"FILTRAK1"};

n::routing::clasz_mask_t transit_clasz_mask() {
  return motis::to_clasz_mask(std::vector{motis::api::ModeEnum::TRANSIT});
}

std::uint64_t footpath_fingerprint(n::timetable const& tt,
                                   n::profile_idx_t const prf) {
  auto h = std::uint64_t{14695981039346656037ULL};
  auto const add = [&](std::uint64_t const x) {
    for (auto i = 0U; i != 8U; ++i) {
      h ^= (x >> (8U * i)) & 0xFFU;
      h *= 1099511628211ULL;
    }
  };
  auto const& fps = tt.locations_.footpaths_out_[prf];
  add(fps.size());
  for (auto l = n::location_idx_t{0U}; l != fps.size(); ++l) {
    add(fps[l].size());
    for (auto const& fp : fps[l]) {
      add(to_idx(fp.target()));
      add(static_cast<std::uint64_t>(fp.duration().count()));
    }
  }
  return h;
}

void write_pruning(std::string const& path,
                   n::timetable const& tt,
                   n::routing::transfer_pruning const& p) {
  auto f = std::ofstream{};
  open_output(f, path, std::ios::out | std::ios::binary | std::ios::trunc,
              "--out");
  auto const put = [&](auto const x) {
    f.write(reinterpret_cast<char const*>(&x), sizeof(x));
  };
  f.write(kPruneMagic.data(), static_cast<std::streamsize>(kPruneMagic.size()));
  put(std::uint32_t{1U});
  put(static_cast<std::uint32_t>(p.prf_idx_));
  put(static_cast<std::uint32_t>(p.allowed_claszes_));
  put(static_cast<std::uint64_t>(p.n_footpaths_));
  put(footpath_fingerprint(tt, p.prf_idx_));
  for (auto i = std::size_t{0U}; i != p.n_footpaths_; ++i) {
    put(static_cast<std::uint8_t>(p.is_kept(i) ? 1U : 0U));
  }
  f.close();
  if (!f) {
    throw std::runtime_error("write failed (--out)");
  }
}

n::routing::transfer_pruning uniform_pruning(n::timetable const& tt,
                                             bool const keep_all) {
  auto p = n::routing::transfer_pruning{};
  p.prf_idx_ = 0U;
  p.allowed_claszes_ = transit_clasz_mask();
  p.n_footpaths_ = tt.locations_.footpaths_out_[0U].data_.size();
  p.kept_.resize(static_cast<n::bitvec::size_type>(p.n_footpaths_));
  for (auto i = std::size_t{0U}; keep_all && i != p.n_footpaths_; ++i) {
    p.kept_.set(static_cast<n::bitvec::size_type>(i), true);
  }
  p.n_kept_ = keep_all ? p.n_footpaths_ : 0U;
  return p;
}

n::routing::transfer_pruning read_pruning(std::string const& path,
                                          n::timetable const& tt) {
  auto f = std::ifstream{path, std::ios::binary};
  if (!f) {
    throw std::runtime_error(fmt::format("cannot open {}", path));
  }
  auto const get = [&](auto& x) {
    f.read(reinterpret_cast<char*>(&x), sizeof(x));
  };
  auto magic = std::string(kPruneMagic.size(), '\0');
  f.read(magic.data(), static_cast<std::streamsize>(magic.size()));
  auto version = std::uint32_t{};
  auto prf = std::uint32_t{};
  auto mask = std::uint32_t{};
  auto n_fp = std::uint64_t{};
  auto fingerprint = std::uint64_t{};
  get(version);
  get(prf);
  get(mask);
  get(n_fp);
  get(fingerprint);
  if (!f || magic != kPruneMagic || version != 1U || prf != 0U ||
      mask != transit_clasz_mask() ||
      n_fp != tt.locations_.footpaths_out_[0U].data_.size() ||
      fingerprint != footpath_fingerprint(tt, 0U)) {
    throw std::runtime_error(fmt::format(
        "--prune-transfers {}: not a kept set of this timetable's footpaths "
        "(profile 0, transit classes)",
        path));
  }
  auto p = uniform_pruning(tt, false);
  for (auto i = std::size_t{0U}; i != n_fp; ++i) {
    auto b = std::uint8_t{};
    get(b);
    if (b != 0U) {
      p.kept_.set(static_cast<n::bitvec::size_type>(i), true);
      ++p.n_kept_;
    }
  }
  if (!f || f.peek() != std::ifstream::traits_type::eof()) {
    throw std::runtime_error(
        fmt::format("--prune-transfers {}: truncated or too long", path));
  }
  return p;
}

int cmd_prune_transfers(args const& a) {
  auto const l = loaded{a.str("data")};
  auto const& tt = *l.d_->tt_;
  auto const n_threads =
      static_cast<unsigned>(a.checked("threads", 1, 1, 4096));
  auto const out_path = a.str("out");
  auto const csv_path = a.str("csv", "");
  auto const json_path = a.str("json", "");
  auto const check_samples = static_cast<std::uint32_t>(
      a.checked("check-samples", 0, 0, 100'000'000));
  auto const check_seed =
      static_cast<std::uint64_t>(a.integer("check-seed", 1));
  auto const rule_arg = a.str("rule", "intermediate");
  a.check_all_used();
  if (rule_arg != "intermediate" && rule_arg != "end-state") {
    throw std::runtime_error("--rule must be intermediate or end-state");
  }
  auto const rule = rule_arg == "end-state"
                        ? n::routing::transfer_pruning_rule::kEndState
                        : n::routing::transfer_pruning_rule::kIntermediate;

  auto const p = n::routing::compute_transfer_pruning(
      tt, {.prf_idx_ = 0U,
           .allowed_claszes_ = transit_clasz_mask(),
           .transfer_time_settings_ = {},
           .n_threads_ = n_threads,
           .rule_ = rule});
  write_pruning(out_path, tt, p);
  if (!csv_path.empty()) {
    auto f = std::ofstream{};
    open_output(f, csv_path, std::ios::out | std::ios::trunc, "--csv");
    f << "index,from,to,minutes,n_needed,n_needed_end_state,kept\n";
    auto const& fps = tt.locations_.footpaths_out_[0U];
    for (auto x = n::location_idx_t{0U}; x != fps.size(); ++x) {
      for (auto const& fp : fps[x]) {
        auto const i = static_cast<std::size_t>(&fp - fps.data_.data());
        f << i << ',' << to_idx(x) << ',' << to_idx(fp.target()) << ','
          << fp.duration().count() << ',' << p.n_needed_[i] << ','
          << p.n_needed_end_state_[i] << ',' << (p.is_kept(i) ? 1 : 0)
          << '\n';
      }
    }
    f.close();
    if (!f) {
      throw std::runtime_error("write failed (--csv)");
    }
  }
  auto check = std::string{};
  auto check_ok = true;
  if (check_samples != 0U) {
    auto const t0 = clock_t_::now();
    auto const c = n::routing::check_transfer_pruning(tt, p, check_samples,
                                                      check_seed, n_threads);
    check_ok = c.n_needed_not_kept_ == 0U &&
               c.n_below_two_ride_optimum_ == 0U &&
               c.n_ready_disagrees_ == 0U && c.n_in_time_board_later_ == 0U &&
               c.n_dropped_without_earlier_way_ == 0U;
    check = fmt::format(
        ",\"check\":{{\"samples\":{},\"seed\":{},\"start_situations\":{},"
        "\"footpaths_checked\":{},\"in_time\":{},\"needed\":{},"
        "\"needed_not_kept\":{},\"threshold_disagrees\":{},"
        "\"below_two_ride_optimum\":{},\"ready_compared\":{},"
        "\"ready_disagrees\":{},\"in_time_board_later\":{},"
        "\"dropped_in_time\":{},\"dropped_without_earlier_way\":{},"
        "\"wall_ms\":{:.3f}}}",
        check_samples, check_seed, c.n_start_situations_,
        c.n_footpaths_checked_, c.n_in_time_, c.n_needed_,
        c.n_needed_not_kept_, c.n_threshold_disagrees_,
        c.n_below_two_ride_optimum_, c.n_ready_compared_,
        c.n_ready_disagrees_, c.n_in_time_board_later_, c.n_dropped_in_time_,
        c.n_dropped_without_earlier_way_, ms_since(t0));
  }
  auto const json = fmt::format(
      "{{\"tool\":\"motis-accessibility prune-transfers\",\"n_locations\":{},"
      "\"profile\":0,\"clasz_mask\":{},\"rule\":\"{}\",\"n_footpaths\":{},"
      "\"n_kept\":{},\"n_kept_end_state\":{},"
      "\"n_kept_for_safety\":{},\"n_start_situations\":{},\"threads\":{},"
      "\"load_ms\":{:.3f},\"preprocess_wall_s\":{:.3f},"
      "\"preprocess_thread_s\":{:.3f},\"fingerprint\":\"{:016x}\"{}}}",
      tt.n_locations(), static_cast<unsigned>(p.allowed_claszes_), rule_arg,
      p.n_footpaths_, p.n_kept_, p.n_kept_end_state_, p.n_kept_for_safety_,
      p.n_start_situations_,
      n_threads, l.load_ms_, p.wall_seconds_, p.thread_seconds_,
      footpath_fingerprint(tt, 0U), check);
  if (!json_path.empty()) {
    auto f = std::ofstream{};
    open_output(f, json_path, std::ios::out | std::ios::trunc, "--json");
    f << json << '\n';
  }
  fmt::println(stderr, "{}", json);
  return check_ok ? 0 : 3;
}

// Finished one-to-all arrivals of the last search of a worker (the finish
// rule of one_to_all: a round counts iff its arrival is earlier than every
// lower round's and not later than the cap `worst`).
template <typename Fn>
void for_each_finished_arrival(n::routing::raptor_state const& s,
                               n::delta_t const worst,
                               Fn&& fn) {
  constexpr auto kInvalid = n::kInvalidDelta<n::direction::kForward>;
  auto const& arrivals = s.one_to_all_arrivals_;
  for (auto l = 0U; l != s.n_locations_; ++l) {
    auto running = kInvalid;
    for (auto k = 0U; k != n::routing::kMaxTransfers + 2U; ++k) {
      auto const v = arrivals[k][l];
      if (v < running && v <= worst) {
        running = v;
        fn(k, l, v);
      }
    }
  }
}

int cmd_route(args const& a) {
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
  // --journeys: one journey per reachable pair (see journey_ctx); counted and
  // hashed. --journeys-out FILE also writes them as CSV lines for the origins
  // whose index is a multiple of --journeys-every (default 1: all).
  auto const journeys_out = a.str("journeys-out", "");
  auto const journeys_format = a.str("journeys-format", "csv");
  if (journeys_format != "csv" && journeys_format != "binary") {
    throw std::runtime_error("--journeys-format must be csv|binary");
  }
  if (a.has("journeys-format") && journeys_out.empty()) {
    throw std::runtime_error("--journeys-format needs --journeys-out");
  }
  auto const binary_journeys = journeys_format == "binary";
  auto const journeys = a.has("journeys") || !journeys_out.empty();
  auto const journeys_every =
      static_cast<std::uint32_t>(a.checked("journeys-every", 1, 1, kMaxPoints));
  // --journeys-tree: native reads the predecessors the Nigiri
  // search recorded; scan rebuilds the itineraries by a second scan of the
  // routes after each search (the earlier method); compare runs both, keeps
  // the native journeys and counts the pairs whose itineraries differ.
  auto const journeys_tree = a.str("journeys-tree", "native");
  if (journeys_tree != "native" && journeys_tree != "scan" &&
      journeys_tree != "compare") {
    throw std::runtime_error("--journeys-tree must be native, scan or compare");
  }
  // --journeys-fault KIND (checks only): corrupts every recorded predecessor
  // of one kind after each search, so that the built-in chain checks must
  // fail the run (negative control). Kinds: arrival-round, walk-from,
  // ride-transport, ride-board.
  auto const journeys_fault = a.str("journeys-fault", "");
  if (!journeys_fault.empty() && journeys_fault != "arrival-round" &&
      journeys_fault != "walk-from" && journeys_fault != "ride-transport" &&
      journeys_fault != "ride-board") {
    throw std::runtime_error("unknown --journeys-fault");
  }
  auto const tree_scan = journeys && journeys_tree == "scan";
  auto const tree_compare = journeys && journeys_tree == "compare";
  auto const native_preds = journeys && !tree_scan;
  if (journeys && (target_stops || range || !reuse_state || dep_count != 1U ||
                   !with_transfers || !with_via || egress_round0 ||
                   macc::kHasReusableOneToAll<n::timetable>)) {
    throw std::runtime_error(
        "--journeys needs --target dests, one departure, --reuse-state, "
        "--with-transfers, --with-egress-stop, --egress-rounds transit and a "
        "Nigiri whose one_to_all does not take a caller state");
  }

  // --prune-transfers FILE|all|none: after a ride, board after a footpath
  // only if it is in the kept set (FILE from `prune-transfers`; all / none:
  // every / no footpath, for checks and the ceiling). Arrivals still use every
  // footpath. --prune-transfers-drop FROM:TO (location indices) removes one
  // kept footpath (damage check).
  auto const prune_arg = a.str("prune-transfers", "");
  auto const prune_drop = a.str("prune-transfers-drop", "");
  if (!prune_arg.empty() &&
      (range || journeys || !reuse_state ||
       macc::kHasReusableOneToAll<n::timetable>)) {
    throw std::runtime_error(
        "--prune-transfers needs --reuse-state, no --range and no journeys");
  }
  if (!prune_drop.empty() && prune_arg.empty()) {
    throw std::runtime_error("--prune-transfers-drop needs --prune-transfers");
  }
  auto pruning = std::optional<n::routing::transfer_pruning>{};
  if (!prune_arg.empty()) {
    pruning = prune_arg == "all"    ? uniform_pruning(tt, true)
              : prune_arg == "none" ? uniform_pruning(tt, false)
                                    : read_pruning(prune_arg, tt);
  }
  if (!prune_drop.empty()) {
    auto const parts = split(prune_drop, ':');
    if (parts.size() != 2U) {
      throw std::runtime_error("--prune-transfers-drop must be FROM:TO");
    }
    auto const from = parse_num<std::uint32_t>(parts[0]);
    auto const to = parse_num<std::uint32_t>(parts[1]);
    auto const& fps = tt.locations_.footpaths_out_[0U];
    auto found = false;
    if (from < fps.size()) {
      for (auto const& fp : fps[n::location_idx_t{from}]) {
        auto const i = static_cast<std::size_t>(&fp - fps.data_.data());
        if (to_idx(fp.target()) == to && pruning->is_kept(i)) {
          pruning->kept_.set(static_cast<n::bitvec::size_type>(i), false);
          --pruning->n_kept_;
          found = true;
        }
      }
    }
    if (!found) {
      throw std::runtime_error(
          fmt::format("--prune-transfers-drop {}: no kept footpath", prune_drop));
    }
  }
  // --arrivals-digest FILE: per origin, a digest and the count of the
  // finished one-to-all arrivals (every location and round).
  // --arrivals-dump FILE [--arrivals-dump-every N]: those arrivals themselves
  // ("FILTRAA1", u32 rounds, u32 locations, then per origin u32 index and
  // rounds x locations i16, kInvalid where none) for the origins whose index
  // is a multiple of N.
  auto const arr_digest_path = a.str("arrivals-digest", "");
  auto const arr_dump_path = a.str("arrivals-dump", "");
  auto const arr_dump_every = static_cast<std::uint32_t>(
      a.checked("arrivals-dump-every", 1, 1, kMaxPoints));
  if ((!arr_digest_path.empty() || !arr_dump_path.empty()) &&
      (range || !reuse_state || dep_count != 1U ||
       macc::kHasReusableOneToAll<n::timetable>)) {
    throw std::runtime_error(
        "--arrivals-digest/--arrivals-dump need --reuse-state, no --range and "
        "one departure");
  }

  // r5r-style outputs (--r5r-out DIR): per origin, over the departures of the
  // window, percentiles of travel time to each destination (ttm.bin) and, with
  // --opportunities, accessibility per percentile and cutoff
  // (accessibility.csv).
  auto const r5r_dir = a.str("r5r-out", "");
  auto const emit_r5r = !r5r_dir.empty();
  // Every output of this run, checked before any of them is opened.
  check_output_files(
      {{"--out", out_path},
       {"--journeys-out", journeys_out},
       {"--timing-json", timing_path},
       {"--r5r-out ttm.bin",
        emit_r5r ? (fs::path{r5r_dir} / "ttm.bin").string() : std::string{}},
       {"--r5r-out accessibility.csv",
        emit_r5r ? (fs::path{r5r_dir} / "accessibility.csv").string()
                 : std::string{}}});
  if (!timing_path.empty()) {
    // The timing file is written last; make sure now that it can be.
    auto probe = std::ofstream{};
    open_output(probe, timing_path, std::ios::out | std::ios::app,
                "--timing-json");
  }
  if (out_path.empty() && !emit_r5r) {
    throw std::runtime_error("missing --out (or --r5r-out)");
  }
  auto percentiles = std::vector<int>{};
  auto cutoffs_min = std::vector<int>{};
  auto opportunities = opportunity_data{};
  auto decay_spec = std::string{"step"};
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

  auto const write_stream = !out_path.empty();
  auto out = std::ofstream{};
  if (write_stream) {
    open_output(out, out_path, std::ios::out | std::ios::binary, "--out");
  }
  auto h = stream_header{};
  h.n_origins_total_ = n_origins;
  h.n_dests_ = n_dests;
  h.n_departures_ = dep_count;
  h.origin_from_ = origin_from;
  h.origin_to_ = origin_to;
  h.max_travel_minutes_ = max_travel;
  h.flags_ = static_cast<std::uint8_t>((with_transfers ? 1U : 0U) |
                                       (with_via ? 2U : 0U) | (tt16 ? 4U : 0U));
  h.target_ = target_stops ? 1U : 0U;
  h.version_ = sparse_stream ? kSparseFormatVersion : kFormatVersion;
  out.write(reinterpret_cast<char const*>(&h), sizeof(h));
  for (auto i = 0U; i != dep_count; ++i) {
    auto const t = static_cast<std::int64_t>(dep_start + i * dep_step);
    out.write(reinterpret_cast<char const*>(&t), sizeof(t));
  }

  auto journey_file = journey_output{};
  auto& jout = journey_file.stream_;
  if (!journeys_out.empty()) {
    journey_file.open(journeys_out);
    jout << (binary_journeys ? macc::journey_file_header() : std::string{macc::kJourneyCsvHeader});
  }
  // Fixed before the workers start; they never ask the stream object.
  auto const emit_journeys = !journeys_out.empty();
  auto jout_mutex = std::mutex{};
  auto jout_bytes = std::uint64_t{0U};
  auto jstats = journey_stats{};
  auto jstats_scan = journey_stats{};

  auto write_mutex = std::mutex{};
  auto next = std::atomic_size_t{0U};
  auto n_queries = std::atomic_uint64_t{0U};
  auto kernel_ns = std::atomic_uint64_t{0U};
  auto reduce_ns = std::atomic_uint64_t{0U};
  auto write_ns = std::atomic_uint64_t{0U};
  auto reuse_init_ns = std::atomic_uint64_t{0U};
  auto reuse_scan_ns = std::atomic_uint64_t{0U};
  auto reuse_finish_ns = std::atomic_uint64_t{0U};
  auto init_ns = std::atomic_uint64_t{0U};
  auto digest_ns = std::atomic_uint64_t{0U};
  auto bitmap_records = std::atomic_uint64_t{0U};
  auto stats_mutex = std::mutex{};
  auto stats = egress_stats_t{};
  auto digest = row_digest_t{};
  auto const t_route = clock_t_::now();
  auto n_routes_visited = std::atomic_uint64_t{0U};
  auto n_footpaths_visited = std::atomic_uint64_t{0U};
  constexpr auto kArrRows = n::routing::kMaxTransfers + 2U;
  auto arr_digests = std::vector<std::pair<std::uint64_t, std::uint64_t>>(
      arr_digest_path.empty() ? 0U : n_origins);
  auto arr_dump = std::ofstream{};
  auto arr_dump_mutex = std::mutex{};
  if (!arr_dump_path.empty()) {
    open_output(arr_dump, arr_dump_path,
                std::ios::out | std::ios::binary | std::ios::trunc,
                "--arrivals-dump");
    arr_dump.write("FILTRAA1", 8);
    auto const rows = static_cast<std::uint32_t>(kArrRows);
    auto const n_loc = static_cast<std::uint32_t>(tt.n_locations());
    arr_dump.write(reinterpret_cast<char const*>(&rows), 4);
    arr_dump.write(reinterpret_cast<char const*>(&n_loc), 4);
  }
#ifdef NIGIRI_RAPTOR_PHASE_PROBE
  auto probe_sum = n::routing::raptor_phase_probe{};
#endif

  auto r5r = std::optional<r5r_output>{};
  if (emit_r5r) {
    r5r.emplace(r5r_dir, n_dests, dep_count, percentiles, cutoffs_min,
                decay_spec, opportunities.values_, opportunities.names_);
  }

  // The travel-time buffer uses the narrowest record type (u8 for caps <= 253,
  // else u16): the egress loop is memory-bound and a u16 buffer slowed it by
  // ~70 %. The stats tag selects, at compile time, whether the egress loop
  // counts its work (--egress-stats); without it the loop has no counters.
  auto const settings = macc::search_settings{
      .dep_start_ = dep_start,
      .dep_count_ = dep_count,
      .dep_step_ = dep_step,
      .max_travel_ = max_travel,
      .max_transfers_ = max_transfers,
      .target_stops_ = target_stops,
      .egress_round0_ = egress_round0,
      .reuse_state_ = reuse_state,
      .range_ = range,
      .journeys_ = journeys,
      .native_preds_ = native_preds,
      .compare_trees_ = tree_compare,
      .prune_transfers_ = pruning.has_value(),
      .journeys_fault_ = journeys_fault,
      .window_base_ = window_base,
      .clasz_mask_ = clasz_mask};
  auto worker_t = [&](auto const type_tag, auto const stats_tag) {
    using tt_t = std::decay_t<decltype(type_tag)>;
    constexpr auto kStats = decltype(stats_tag)::value;
    constexpr auto kUnreachableT = macc::search_worker<tt_t>::kUnreachableT;
    auto w = macc::search_worker<tt_t>{};
    w.resize(dep_count, n_dests, with_transfers, with_via);
    w.rctx_.pruning_ = pruning.has_value() ? &*pruning : nullptr;
    auto arr_buf = std::vector<n::delta_t>{};
    auto const& tt_buf = w.tt_buf_;
    auto const& tr_buf = w.tr_buf_;
    auto const& via_buf = w.via_buf_;
    auto& jc = w.jc_;
    auto& jx = w.scan_jc_;
    auto hn = std::vector<std::uint64_t>(tree_compare ? n_dests : 0U);
    auto hs = std::vector<std::uint64_t>(tree_compare ? n_dests : 0U);
    auto tm = macc::search_timers{};
    auto st = egress_stats_t{};
    auto dg = row_digest_t{};
    auto my_digest_ns = std::uint64_t{0U};
    auto enc = std::vector<char>{};
    auto my_bitmap_records = std::uint64_t{0U};
    auto jcsv = std::string{};
    auto jsink = macc::file_journey_sink{.tt_ = tt, .out_ = jcsv, .binary_ = binary_journeys};
    auto starts = std::vector<n::routing::offset>{};
    auto const ns_between = [](auto const from, auto const to) {
      return static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(to - from)
              .count());
    };
    for (auto oi = next++; oi < origin_list.size(); oi = next++) {
      auto const o = origin_list[oi];
      starts.clear();
      for (auto j = access.begin_[o]; j != access.begin_[o + 1U]; ++j) {
        starts.emplace_back(
            n::location_idx_t{access.value_[j]},
            n::duration_t{static_cast<n::duration_t::rep>(access.minutes_[j])},
            0U);
      }
      auto const db = target_stops ? 0U : direct.begin_[o];
      auto const de = target_stops ? 0U : direct.begin_[o + 1U];
      macc::route_origin<kStats>(
          tt, settings, starts,
          std::span<std::uint32_t const>{direct.value_.data() + db, de - db},
          std::span<std::uint16_t const>{direct.minutes_.data() + db, de - db},
          egress, n_dests, n_egress_stops, w, tm, st);
      auto const dump_this = !arr_dump_path.empty() && o % arr_dump_every == 0U;
      if (!arr_digest_path.empty() || dump_this) {
        auto hash = std::uint64_t{14695981039346656037ULL};
        auto count = std::uint64_t{0U};
        auto const mix = [&](std::uint64_t const x, unsigned const n_bytes) {
          for (auto b = 0U; b != n_bytes; ++b) {
            hash ^= (x >> (8U * b)) & 0xFFU;
            hash *= 1099511628211ULL;
          }
        };
        if (dump_this) {
          arr_buf.assign(kArrRows * tt.n_locations(),
                         n::kInvalidDelta<n::direction::kForward>);
        }
        // Without a start stop no search ran: no arrivals (the state still
        // holds this worker's previous search).
        for_each_finished_arrival(
            w.rctx_.state_,
            starts.empty() ? std::numeric_limits<n::delta_t>::min()
                           : w.rctx_.worst_,
            [&](unsigned const k, unsigned const loc, n::delta_t const v) {
              ++count;
              mix(k, 1U);
              mix(loc, 4U);
              mix(static_cast<std::uint16_t>(v), 2U);
              if (dump_this) {
                arr_buf[k * tt.n_locations() + loc] = v;
              }
            });
        if (!arr_digest_path.empty()) {
          arr_digests[o] = {hash, count};
        }
        if (dump_this) {
          auto const lock = std::lock_guard{arr_dump_mutex};
          arr_dump.write(reinterpret_cast<char const*>(&o), 4);
          arr_dump.write(reinterpret_cast<char const*>(arr_buf.data()),
                         static_cast<std::streamsize>(arr_buf.size() * 2U));
        }
      }
      if constexpr (kStats) {
        st.add_rows(tt_buf.data(), dep_count, n_dests, kUnreachableT,
                    with_transfers, with_via);
      }
      if (journeys) {
        auto const tp = clock_t_::now();
        auto const emit = emit_journeys && o % journeys_every == 0U;
        jcsv.clear();
        jc.pairs(tt, o, dep_start, tt_buf.data(), tr_buf.data(), via_buf.data(),
                 n_dests, emit, jsink, tree_compare ? hn.data() : nullptr);
        if (tree_compare) {
          jx.pairs(tt, o, dep_start, tt_buf.data(), tr_buf.data(), via_buf.data(),
                   n_dests, false, jsink, hs.data());
          for (auto d = 0U; d != n_dests; ++d) {
            jc.st_.pairs_differing_ += hn[d] != hs[d] ? 1U : 0U;
          }
        }
        auto const te = clock_t_::now();
        jc.st_.pairs_ns_ += ns_between(tp, te);
        if (emit) {
          auto const lock = std::lock_guard{jout_mutex};
          jout.write(jcsv.data(), static_cast<std::streamsize>(jcsv.size()));
          jout_bytes += jcsv.size();
          jc.st_.emit_ns_ += ns_between(te, clock_t_::now());
        }
      }
      if (row_digest) {
        auto const td = clock_t_::now();
        dg.add(o, tt_buf, tr_buf, via_buf);
        my_digest_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                clock_t_::now() - td)
                .count());
      }
      auto const tw = clock_t_::now();
      if (emit_r5r) {
        r5r->origin(o, tt_buf.data(), kUnreachableT);
      }
      if (!discard && write_stream) {
        auto const bitmap =
            sparse_stream &&
            encode_bitmap(tt_buf, tr_buf, via_buf, kUnreachableT, enc);
        auto const lock = std::lock_guard{write_mutex};
        out.write(reinterpret_cast<char const*>(&o), sizeof(o));
        if (sparse_stream) {
          auto const tag = bitmap ? kRecordBitmap : kRecordDense;
          out.write(reinterpret_cast<char const*>(&tag), 1U);
        }
        if (bitmap) {
          out.write(enc.data(), static_cast<std::streamsize>(enc.size()));
          ++my_bitmap_records;
        } else {
          out.write(reinterpret_cast<char const*>(tt_buf.data()),
                    static_cast<std::streamsize>(tt_buf.size() * sizeof(tt_t)));
          if (with_transfers) {
            out.write(reinterpret_cast<char const*>(tr_buf.data()),
                      static_cast<std::streamsize>(tr_buf.size()));
          }
          if (with_via) {
            out.write(reinterpret_cast<char const*>(via_buf.data()),
                      static_cast<std::streamsize>(via_buf.size() * 4U));
          }
        }
      }
      write_ns += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(clock_t_::now() -
                                                               tw)
              .count());
    }
    n_queries += tm.queries_;
    kernel_ns += tm.kernel_ns_;
    reduce_ns += tm.reduce_ns_;
    reuse_init_ns += w.rctx_.init_ns_;
    reuse_scan_ns += w.rctx_.scan_ns_;
    reuse_finish_ns += w.rctx_.finish_ns_;
    n_routes_visited += w.rctx_.n_routes_visited_;
    n_footpaths_visited += w.rctx_.n_footpaths_visited_;
    init_ns += tm.init_ns_;
    digest_ns += my_digest_ns;
    bitmap_records += my_bitmap_records;
    auto const lock = std::lock_guard{stats_mutex};
    stats.merge(st);
    digest.merge(dg);
    jstats.merge(jc.st_);
    jstats_scan.merge(jx.st_);
#ifdef NIGIRI_RAPTOR_PHASE_PROBE
    auto const& pr = n::routing::raptor_probe;
    probe_sum.searches_ += pr.searches_;
    probe_sum.execute_ns_ += pr.execute_ns_;
    probe_sum.routes_ns_ += pr.routes_ns_;
    probe_sum.transfers_ns_ += pr.transfers_ns_;
    probe_sum.footpaths_ns_ += pr.footpaths_ns_;
    probe_sum.arrivals_ns_ += pr.arrivals_ns_;
    probe_sum.n_route_scans_ += pr.n_route_scans_;
    probe_sum.n_route_scans_footpath_only_ += pr.n_route_scans_footpath_only_;
    probe_sum.n_marks_ += pr.n_marks_;
    probe_sum.n_marks_footpath_only_ += pr.n_marks_footpath_only_;
    probe_sum.n_replace_unset_best_ += pr.n_replace_unset_best_;
    probe_sum.n_replace_by_later_ += pr.n_replace_by_later_;
#endif
  };
  auto worker = [&]() {
    auto const run = [&](auto const type_tag) {
      if (egress_stats) {
        worker_t(type_tag, std::true_type{});
      } else {
        worker_t(type_tag, std::false_type{});
      }
    };
    if (tt16) {
      run(std::uint16_t{});
    } else {
      run(std::uint8_t{});
    }
  };
  auto threads = std::vector<std::thread>{};
  for (auto i = 0U; i != std::max(1U, n_threads); ++i) {
    threads.emplace_back([&, i]() {
      if (pin_threads) {
        pin_current_thread(cpus[i]);
      }
      worker();
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  if (write_stream) {
    out.close();
    if (!out) {
      throw std::runtime_error("write failed");
    }
  }
  if (emit_r5r) {
    r5r->close();
  }
  if (!arr_dump_path.empty()) {
    arr_dump.close();
    if (!arr_dump) {
      throw std::runtime_error("write failed (--arrivals-dump)");
    }
  }
  if (!arr_digest_path.empty()) {
    auto f = std::ofstream{};
    open_output(f, arr_digest_path, std::ios::out | std::ios::trunc,
                "--arrivals-digest");
    f << "origin,digest,n_arrivals\n";
    for (auto const o : origin_list) {
      f << o << ',' << fmt::format("{:016x}", arr_digests[o].first) << ','
        << arr_digests[o].second << '\n';
    }
    f.close();
    if (!f) {
      throw std::runtime_error("write failed (--arrivals-digest)");
    }
  }
  auto extra_json = fmt::format(
      ",\"search\":{{\"n_routes_visited\":{},\"n_footpaths_visited\":{}}}",
      n_routes_visited.load(), n_footpaths_visited.load());
  if (pruning.has_value()) {
    extra_json += fmt::format(
        ",\"prune_transfers\":{{\"mode\":\"{}\",\"n_footpaths\":{},"
        "\"n_kept\":{},\"dropped\":\"{}\"}}",
        prune_arg == "all" || prune_arg == "none" ? prune_arg : "file",
        pruning->n_footpaths_, pruning->n_kept_, prune_drop);
  }
#ifdef NIGIRI_RAPTOR_PHASE_PROBE
  extra_json += fmt::format(
      ",\"phase_probe\":{{\"searches\":{},\"execute_thread_ms\":{:.3f},"
      "\"routes_thread_ms\":{:.3f},\"transfers_thread_ms\":{:.3f},"
      "\"footpaths_thread_ms\":{:.3f},\"arrivals_thread_ms\":{:.3f},"
      "\"route_scans\":{},\"route_scans_footpath_only\":{},"
      "\"marks\":{},\"marks_footpath_only\":{},"
      "\"replace_unset_best\":{},\"replace_by_later\":{}}}",
      probe_sum.searches_, probe_sum.execute_ns_ / 1e6,
      probe_sum.routes_ns_ / 1e6, probe_sum.transfers_ns_ / 1e6,
      probe_sum.footpaths_ns_ / 1e6, probe_sum.arrivals_ns_ / 1e6,
      probe_sum.n_route_scans_, probe_sum.n_route_scans_footpath_only_,
      probe_sum.n_marks_, probe_sum.n_marks_footpath_only_,
      probe_sum.n_replace_unset_best_, probe_sum.n_replace_by_later_);
#endif
  if (emit_journeys) {
    if (binary_journeys) {
      jout << macc::journey_file_end(jstats.emitted_, jout_bytes);
    }
    jout.close();
    if (!jout) {
      throw std::runtime_error("write failed (--journeys-out)");
    }
  }
  auto const route_ms = ms_since(t_route);
  auto const json = fmt::format(
      "{{\"tool\":\"motis-accessibility\",\"format_version\":{},"
      "\"target\":\"{}\",\"egress_rounds\":\"{}\",\"origins\":[{},{}],\"n_"
      "dests\":{},\"n_departures\":{},"
      "\"threads\":{},\"discard\":{},\"max_travel_minutes\":{},\"max_"
      "transfers\":{},\"queries\":{},\"load_ms\":{:.3f},\"connectors_ms\":{:."
      "3f},"
      "\"route_wall_ms\":{:.3f},\"kernel_thread_ms\":{:.3f},"
      "\"reduce_thread_ms\":{:.3f},\"write_thread_ms\":{:.3f},"
      "\"peak_rss_kb\":{},\"n_locations\":{},\"reuse_state\":{},\"nigiri_"
      "reusable_one_to_all\":{},"
      "\"pin_threads\":{},\"allowed_cpus\":\"{}\",\"range\":{},"
      "\"reuse_init_thread_ms\":{:.3f},\"reuse_scan_thread_ms\":{:.3f},\"reuse_"
      "finish_thread_ms\":{:.3f},\"row_init_thread_ms\":{:.3f},"
      "\"stream_encoding\":\"{}\",\"bitmap_records\":{}{}{}{}{}}}",
      h.version_, target_stops ? "stops" : "dests", egress_rounds, origin_from,
      origin_to, n_dests, dep_count, n_threads, discard, max_travel,
      static_cast<int>(max_transfers), n_queries.load(), l.load_ms_, conn_ms,
      route_ms, kernel_ns.load() / 1e6, reduce_ns.load() / 1e6,
      write_ns.load() / 1e6, peak_rss_kb(), tt.n_locations(), reuse_state,
      macc::kHasReusableOneToAll<n::timetable>, pin_threads, fmt::join(cpus, " "),
      range, reuse_init_ns.load() / 1e6, reuse_scan_ns.load() / 1e6,
      reuse_finish_ns.load() / 1e6, init_ns.load() / 1e6, stream_encoding,
      bitmap_records.load(),
      row_digest ? fmt::format(",\"row_digest\":{{\"sum\":\"{:016x}\","
                               "\"xor\":\"{:016x}\",\"records\":{},"
                               "\"thread_ms\":{:.3f}}}",
                               digest.sum_, digest.xor_, digest.records_,
                               digest_ns.load() / 1e6)
                 : std::string{},
      egress_stats ? ",\"egress_stats\":" + stats.json() : std::string{},
      journeys
          ? fmt::format(
                ",\"journeys\":{{\"origins_searched\":{},\"labels\":{},"
                "\"journeys\":{},\"direct_walks\":{},\"legs\":{},"
                "\"rides\":{},\"emitted\":{},\"every\":{},\"format\":\"{}\","
                "\"digest\":{{\"sum\":\"{:016x}\",\"xor\":\"{:016x}\"}},"
                "\"invalid\":{},\"bad_walk_parent\":{},\"bad_egress_stop\":{},"
                "\"bad_pair\":{},\"bad_rides\":{},\"bad_ride_arrival\":{},"
                "\"bad_chain\":{},\"tree\":\"{}\","
                "\"tree_thread_ms\":{:.3f},"
                "\"pairs_thread_ms\":{:.3f},\"emit_thread_ms\":{:.3f}{}}}",
                jstats.origins_, jstats.labels_, jstats.journeys_,
                jstats.direct_, jstats.legs_, jstats.rides_, jstats.emitted_,
                journeys_every, journeys_format, jstats.sum_, jstats.xor_, jstats.bad(),
                jstats.bad_walk_parent_, jstats.bad_base_, jstats.bad_pair_,
                jstats.bad_rides_, jstats.bad_ride_arrival_, jstats.bad_chain_,
                journeys_tree, jstats.tree_ns_ / 1e6, jstats.pairs_ns_ / 1e6,
                jstats.emit_ns_ / 1e6,
                tree_compare
                    ? fmt::format(
                          ",\"pairs_differing\":{},\"scan\":{{\"journeys\":{},"
                          "\"legs\":{},\"rides\":{},\"labels\":{},"
                          "\"digest\":{{\"sum\":\"{:016x}\",\"xor\":\"{:016x}"
                          "\"}},"
                          "\"invalid\":{}}}",
                          jstats.pairs_differing_, jstats_scan.journeys_,
                          jstats_scan.legs_, jstats_scan.rides_,
                          jstats_scan.labels_, jstats_scan.sum_,
                          jstats_scan.xor_, jstats_scan.bad())
                    : std::string{})
          : std::string{},
      extra_json);
  if (!timing_path.empty()) {
    auto tj = std::ofstream{};
    open_output(tj, timing_path, std::ios::out | std::ios::trunc,
                "--timing-json");
    tj << json << '\n';
    tj.close();
    if (!tj) {
      throw std::runtime_error("write failed (--timing-json)");
    }
  }
  fmt::println(stderr, "{}", json);
  if (journeys && jstats.bad() + jstats_scan.bad() != 0U) {
    fmt::println(stderr,
                 "error: {} journeys or labels disagree with the search",
                 jstats.bad() + jstats_scan.bad());
    return 3;
  }
  journey_file.publish();
  return 0;
}

}  // namespace

int main(int ac, char** av) {
  if (ac < 2) {
    fmt::println(stderr,
                 "usage: motis-accessibility "
                 "<stops|connectors|direct|route|prune-transfers> "
                 "--data DIR [options]\n(see tools/accessibility/README.md)");
    return 1;
  }
  try {
    auto const cmd = std::string_view{av[1]};
    auto const a = args{ac, av};
    if (cmd == "stops") {
      return cmd_stops(a);
    } else if (cmd == "export-tt") {
      return cmd_export_tt(a);
    } else if (cmd == "connectors") {
      return cmd_connectors(a);
    } else if (cmd == "direct") {
      return cmd_direct(a);
    } else if (cmd == "route") {
      return cmd_route(a);
    } else if (cmd == "prune-transfers") {
      return cmd_prune_transfers(a);
    } else if (cmd == "r5r-reduce") {
      return cmd_r5r_reduce(a);
    } else if (cmd == "r5r-selftest") {
      return cmd_r5r_selftest(a);
    } else if (cmd == "journeys-decode") {
      return cmd_journeys_decode(a);
    } else if (cmd == "stream-decode") {
      return cmd_stream_decode(a);
    }
    fmt::println(stderr, "unknown command {}", cmd);
    return 1;
  } catch (std::exception const& e) {
    fmt::println(stderr, "error: {}", e.what());
    return 2;
  }
}
