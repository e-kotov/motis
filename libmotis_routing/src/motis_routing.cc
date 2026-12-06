#include "motis_routing.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "cista/mmap.h"
#include "cista/serialization.h"
#include "date/date.h"
#include "fmt/core.h"
#include "geo/latlng.h"
#include "utl/to_vec.h"

#include "osr/elevation_storage.h"
#include "osr/extract/extract.h"
#include "osr/location.h"
#include "osr/lookup.h"
#include "osr/platforms.h"
#include "osr/routing/route.h"
#include "osr/ways.h"

#include "nigiri/clasz.h"
#include "nigiri/common/parse_date.h"
#include "nigiri/loader/load.h"
#include "nigiri/routing/clasz_mask.h"
#include "nigiri/routing/limits.h"
#include "nigiri/routing/query.h"
#include "nigiri/routing/raptor/raptor_state.h"
#include "nigiri/routing/raptor_search.h"
#include "nigiri/rt/frun.h"
#include "nigiri/shapes_storage.h"
#include "nigiri/timetable.h"

#include "motis/accessibility/connectors.h"
#include "motis/accessibility/r5r.h"
#include "motis/accessibility/search.h"
#include "motis/compute_footpaths.h"
#include "motis/get_loc.h"
#include "motis/match_platforms.h"
#include "motis/osr/max_distance.h"
#include "motis/osr/parameters.h"
#include "motis/point_rtree.h"
#include "motis/tt_location_rtree.h"

namespace fs = std::filesystem;
namespace n = nigiri;
namespace macc = motis::accessibility;

namespace {

thread_local std::string g_last_error;

void clear_error() { g_last_error.clear(); }

mr_status set_error(mr_status const code, std::string msg) {
  g_last_error = std::move(msg);
  return code;
}

template <typename Fn>
mr_status c_boundary(Fn&& fn) noexcept {
  clear_error();
  try {
    return fn();
  } catch (macc::operation_cancelled const& e) {
    return set_error(MR_ERR_CANCELLED, e.what());
  } catch (std::invalid_argument const& e) {
    return set_error(MR_ERR_INVALID_ARG, e.what());
  } catch (std::filesystem::filesystem_error const& e) {
    return set_error(MR_ERR_IO, e.what());
  } catch (std::ios_base::failure const& e) {
    return set_error(MR_ERR_IO, e.what());
  } catch (std::exception const& e) {
    return set_error(MR_ERR_RUNTIME, e.what());
  } catch (...) {
    return set_error(MR_ERR_INTERNAL, "unknown C++ exception");
  }
}

struct null_streambuf final : std::streambuf {
  int overflow(int c) override { return traits_type::not_eof(c); }
};

struct log_silencer {
  bool active_{false};
  null_streambuf null_buf_;
  std::streambuf* old_clog_{nullptr};
  std::streambuf* old_cout_{nullptr};

  explicit log_silencer(bool const enable) : active_{enable} {
    if (active_) {
      old_clog_ = std::clog.rdbuf(&null_buf_);
      old_cout_ = std::cout.rdbuf(&null_buf_);
    }
  }
  ~log_silencer() {
    if (active_) {
      std::clog.rdbuf(old_clog_);
      std::cout.rdbuf(old_cout_);
    }
  }
  log_silencer(log_silencer const&) = delete;
  log_silencer& operator=(log_silencer const&) = delete;
};

date::sys_days parse_ymd_or_default(char const* s) {
  if (s == nullptr || s[0] == '\0') {
    return date::sys_days{date::year{2026} / 10 / 15};
  }
  int y = 0, m = 0, d = 0;
  if (std::sscanf(s, "%d-%d-%d", &y, &m, &d) != 3) {
    throw std::invalid_argument(
        fmt::format("invalid first_day '{}', expected YYYY-MM-DD", s));
  }
  auto const ymd = date::year{y} / date::month{static_cast<unsigned>(m)} /
                   date::day{static_cast<unsigned>(d)};
  if (!ymd.ok()) {
    throw std::invalid_argument(fmt::format("invalid calendar date '{}'", s));
  }
  return date::sys_days{ymd};
}

char const* clasz_to_mode_str(n::clasz const c) {
  switch (c) {
    case n::clasz::kAir: return "AIR";
    case n::clasz::kHighSpeed: return "HIGHSPEED_RAIL";
    case n::clasz::kLongDistance: return "LONG_DISTANCE";
    case n::clasz::kCoach: return "COACH";
    case n::clasz::kNight: return "NIGHT_RAIL";
    case n::clasz::kRideSharing: return "RIDE_SHARING";
    case n::clasz::kRegional: return "REGIONAL_RAIL";
    case n::clasz::kSuburban: return "SUBURBAN";
    case n::clasz::kSubway: return "SUBWAY";
    case n::clasz::kTram: return "TRAM";
    case n::clasz::kBus: return "BUS";
    case n::clasz::kShip: return "FERRY";
    case n::clasz::kODM: return "ODM";
    case n::clasz::kFunicular: return "FUNICULAR";
    case n::clasz::kAerialLift: return "AERIAL_LIFT";
    case n::clasz::kOther: return "OTHER";
    case n::clasz::kNumClasses: break;
  }
  return "TRANSIT";
}

void append_wkb_linestring(std::vector<std::uint8_t>& buf,
                           std::span<geo::latlng const> pts) {
  auto const append_raw = [&](void const* p, std::size_t n_bytes) {
    auto const* b = static_cast<std::uint8_t const*>(p);
    buf.insert(buf.end(), b, b + n_bytes);
  };
  std::uint8_t const byte_order = 1U;  // NDR (little-endian)
  std::uint32_t const wkb_type = 2U;   // LineString
  std::uint32_t const n_pts = static_cast<std::uint32_t>(pts.size());
  append_raw(&byte_order, 1U);
  append_raw(&wkb_type, 4U);
  append_raw(&n_pts, 4U);
  for (auto const& pt : pts) {
    double const x = pt.lng();
    double const y = pt.lat();
    append_raw(&x, 8U);
    append_raw(&y, 8U);
  }
}

double polyline_length_m(std::span<geo::latlng const> pts) {
  double d = 0.0;
  for (std::size_t i = 1U; i < pts.size(); ++i) {
    d += geo::distance(pts[i - 1U], pts[i]);
  }
  return d;
}

std::string build_decay_spec(mr_decay_type const type, double const val) {
  switch (type) {
    case MR_DECAY_STEP: return "step";
    case MR_DECAY_EXPONENTIAL:
      return fmt::format("exponential:{}", val > 0.0 ? val : 30.0);
    case MR_DECAY_LINEAR:
      return fmt::format("linear:{}", static_cast<int>(val > 0.0 ? val : 10.0));
    case MR_DECAY_LOGISTIC:
      return fmt::format("logistic:{}", val > 0.0 ? val : 10.0);
  }
  throw std::invalid_argument("unknown decay_type");
}

struct null_egress_stats {
  std::uint64_t stops_scanned_{0}, edges_scanned_{0}, edges_early_stop_{0};
};

}  // namespace

struct mr_network {
  fs::path dir_;
  std::unique_ptr<osr::ways> w_;
  std::unique_ptr<osr::lookup> l_;
  std::unique_ptr<osr::platforms> pl_;
  std::unique_ptr<osr::elevation_storage> elevations_;
  cista::wrapped<n::timetable> tt_;
  std::unique_ptr<motis::point_rtree<n::location_idx_t>> loc_tree_;
  cista::wrapped<motis::platform_matches_t> matches_;
  std::unique_ptr<motis::way_matches_storage> way_matches_;
  std::unique_ptr<n::shapes_storage> shapes_;

  macc::routing_env env() const {
    return macc::routing_env{
        .tt_ = tt_.get(),
        .w_ = w_.get(),
        .l_ = l_.get(),
        .pl_ = pl_.get(),
        .loc_tree_ = loc_tree_.get(),
        .matches_ = matches_.get(),
        .way_matches_ = way_matches_.get(),
        .elevations_ = elevations_.get(),
    };
  }
};

struct mr_destination_set {
  std::vector<geo::latlng> coords_;
  motis::point_rtree<std::uint32_t> rtree_;
  macc::csr egress_;
  std::uint64_t n_egress_stops_{0U};
  float pedestrian_speed_{motis::osr_parameters::kFootSpeed};
  double max_matching_distance_{25.0};
  std::int32_t max_egress_sec_{1200};
};

// Compact binary CSR direct-walk table (in-memory OR zero-copy cista::mmap).
struct mr_direct_walks {
  static constexpr char kMagic[8] = {'M', 'R', 'D', 'W', '0', '0', '0', '1'};

  struct file_header {
    char magic[8];
    std::uint32_t n_origs;
    std::uint32_t n_dests;
    std::uint64_t n_edges;
  };
  static_assert(sizeof(file_header) == 24);

  std::uint32_t n_origs_{0U};
  std::uint32_t n_dests_{0U};
  std::uint64_t n_edges_{0U};
  bool is_mmap_{false};

  // In-memory storage
  std::vector<std::uint32_t> mem_begin_;
  std::vector<std::uint32_t> mem_dest_;
  std::vector<std::uint16_t> mem_min_;

  // Zero-copy mmap storage
  std::optional<cista::mmap> mm_;

  std::uint32_t const* begin_ptr() const {
    if (is_mmap_) {
      return reinterpret_cast<std::uint32_t const*>(mm_->data() +
                                                    sizeof(file_header));
    }
    return mem_begin_.data();
  }
  std::uint32_t const* dest_ptr() const {
    if (is_mmap_) {
      auto const off = sizeof(file_header) +
                       static_cast<std::size_t>(n_origs_ + 1U) *
                           sizeof(std::uint32_t);
      return reinterpret_cast<std::uint32_t const*>(mm_->data() + off);
    }
    return mem_dest_.data();
  }
  std::uint16_t const* min_ptr() const {
    if (is_mmap_) {
      auto const off = sizeof(file_header) +
                       static_cast<std::size_t>(n_origs_ + 1U) *
                           sizeof(std::uint32_t) +
                       static_cast<std::size_t>(n_edges_) *
                           sizeof(std::uint32_t);
      return reinterpret_cast<std::uint16_t const*>(mm_->data() + off);
    }
    return mem_min_.data();
  }
  std::uint64_t bytes() const {
    if (is_mmap_) {
      return mm_->size();
    }
    return mem_begin_.size() * sizeof(std::uint32_t) +
           mem_dest_.size() * sizeof(std::uint32_t) +
           mem_min_.size() * sizeof(std::uint16_t);
  }
};

struct mr_itineraries {
  std::vector<std::uint32_t> itin_pair_idx_;
  std::vector<std::uint32_t> itin_option_idx_;
  std::vector<std::int64_t> itin_dep_unix_sec_;
  std::vector<std::int64_t> itin_arr_unix_sec_;
  std::vector<std::int32_t> itin_total_sec_;
  std::vector<std::int32_t> itin_walk_sec_;
  std::vector<std::int32_t> itin_wait_sec_;
  std::vector<std::int32_t> itin_in_vehicle_sec_;
  std::vector<double> itin_total_dist_m_;
  std::vector<std::int32_t> itin_n_transfers_;
  std::vector<std::uint32_t> itin_leg_offset_;
  std::vector<std::uint32_t> itin_leg_count_;

  std::vector<std::uint32_t> leg_itin_idx_;
  std::vector<std::uint32_t> leg_idx_;
  std::vector<std::string> leg_mode_store_;
  std::vector<std::string> leg_from_stop_store_;
  std::vector<std::string> leg_to_stop_store_;
  std::vector<std::string> leg_route_id_store_;
  std::vector<std::string> leg_route_short_store_;
  std::vector<std::string> leg_trip_id_store_;

  std::vector<char const*> leg_mode_ptrs_;
  std::vector<char const*> leg_from_stop_ptrs_;
  std::vector<char const*> leg_to_stop_ptrs_;
  std::vector<char const*> leg_route_id_ptrs_;
  std::vector<char const*> leg_route_short_ptrs_;
  std::vector<char const*> leg_trip_id_ptrs_;

  std::vector<std::int64_t> leg_dep_unix_sec_;
  std::vector<std::int64_t> leg_arr_unix_sec_;
  std::vector<std::int32_t> leg_duration_sec_;
  std::vector<std::int32_t> leg_wait_sec_;
  std::vector<double> leg_distance_m_;
  std::vector<std::uint32_t> leg_geom_pt_offset_;
  std::vector<std::uint32_t> leg_geom_pt_count_;
  std::vector<std::uint64_t> leg_wkb_offset_;
  std::vector<std::uint32_t> leg_wkb_size_;

  std::vector<double> geom_lats_;
  std::vector<double> geom_lons_;
  std::vector<std::uint8_t> wkb_bytes_;

  void build_cstr_ptrs() {
    auto const fill = [](std::vector<std::string> const& src,
                         std::vector<char const*>& dst) {
      dst.resize(src.size());
      for (std::size_t i = 0U; i != src.size(); ++i) {
        dst[i] = src[i].c_str();
      }
    };
    fill(leg_mode_store_, leg_mode_ptrs_);
    fill(leg_from_stop_store_, leg_from_stop_ptrs_);
    fill(leg_to_stop_store_, leg_to_stop_ptrs_);
    fill(leg_route_id_store_, leg_route_id_ptrs_);
    fill(leg_route_short_store_, leg_route_short_ptrs_);
    fill(leg_trip_id_store_, leg_trip_id_ptrs_);
  }
};

extern "C" {

MR_API const char* mr_version(void) { return "0.1.0-prototype"; }

MR_API const char* mr_last_error(void) { return g_last_error.c_str(); }

MR_API mr_status mr_build_network(const mr_build_options* opts) {
  return c_boundary([&]() -> mr_status {
    if (opts == nullptr || opts->osm_pbf_path == nullptr ||
        opts->out_dir == nullptr || opts->osm_pbf_path[0] == '\0' ||
        opts->out_dir[0] == '\0') {
      return set_error(MR_ERR_INVALID_ARG,
                       "osm_pbf_path and out_dir are required");
    }
    auto const osm_path = fs::path{opts->osm_pbf_path};
    if (!fs::exists(osm_path)) {
      return set_error(MR_ERR_IO,
                       fmt::format("OSM file not found: {}", osm_path.string()));
    }
    auto const out_dir = fs::path{opts->out_dir};
    auto const osr_dir = out_dir / "osr";
    fs::create_directories(osr_dir);

    log_silencer silencer{opts->silence_logs != 0};

    // Step 1: Extract OSR street graph + platforms
    osr::extract(true, osm_path, osr_dir, fs::path{});

    // Step 2: Optional GTFS timetable import + shapes + platform matches
    if (opts->gtfs_path != nullptr && opts->gtfs_path[0] != '\0') {
      auto const gtfs_path = fs::path{opts->gtfs_path};
      if (!fs::exists(gtfs_path)) {
        return set_error(
            MR_ERR_IO,
            fmt::format("GTFS path not found: {}", gtfs_path.string()));
      }
      auto const first_day = parse_ymd_or_default(opts->first_day);
      auto const num_days = opts->num_days > 0 ? opts->num_days : 365;
      auto const interval = n::interval<date::sys_days>{
          first_day, first_day + date::days{num_days}};
      double const max_match =
          opts->max_matching_distance_m > 0.0 ? opts->max_matching_distance_m
                                              : 25.0;

      auto shapes = std::unique_ptr<n::shapes_storage>{};
      if (opts->with_shapes != 0) {
        shapes = std::make_unique<n::shapes_storage>(
            out_dir, cista::mmap::protection::WRITE, false);
      }

      auto w = std::make_unique<osr::ways>(osr_dir,
                                           cista::mmap::protection::READ);
      auto l = std::make_unique<osr::lookup>(*w, osr_dir,
                                             cista::mmap::protection::READ);
      auto pl = std::make_unique<osr::platforms>(
          osr_dir, cista::mmap::protection::READ);
      pl->build_rtree(*w);

      auto compute_walks = [&](n::timetable& tt,
                               n::mutable_fws_multimap<n::location_idx_t,
                                                       n::footpath>& walks) {
        auto matches = motis::get_matches(tt, *pl, *w, *l, max_match);
        cista::write(out_dir / "matches.bin", matches);
        auto way_matches = motis::way_matches_storage{
            out_dir, cista::mmap::protection::WRITE, max_match};
        way_matches.preprocess_osr_matches(tt, *pl, *w, *l, matches);
        auto settings = std::vector<motis::routed_transfers_settings>{
            {.profile_ = osr::search_profile::kFoot,
             .profile_idx_ = n::kFootProfile,
             .max_matching_distance_ = max_match,
             .extend_missing_ = true,
             .max_duration_ = std::chrono::minutes{15}}};
        motis::compute_footpaths(*w, *l, *pl, tt, walks, matches, &way_matches,
                                 nullptr, settings);
      };

      auto src = n::loader::timetable_source{
          .tag_ = "gtfs",
          .path_ = gtfs_path.string(),
          .loader_config_ = {
              .link_stop_distance_ = 100U,
              .default_transfer_time_ = n::duration_t{2},
              .adjust_footpaths_ = true,
              .extend_calendar_ = false,
          }};

      auto finalize = n::loader::finalize_options{
          .merge_dupes_intra_src_ = false,
          .merge_dupes_inter_src_ = false,
          .max_footpath_length_ = 15U,
          .merge_stats_dir_ = out_dir,
          .compute_walks_ =
              opts->osr_footpaths != 0
                  ? decltype(n::loader::finalize_options::compute_walks_){
                        compute_walks}
                  : nullptr,
      };

      auto tt = cista::wrapped{cista::raw::make_unique<n::timetable>(
          n::loader::load({src}, finalize, interval, nullptr, shapes.get(),
                          false))};
      tt->write(out_dir / "tt.bin");

      if (opts->osr_footpaths == 0) {
        auto matches = motis::get_matches(*tt, *pl, *w, *l, max_match);
        cista::write(out_dir / "matches.bin", matches);
        auto way_matches = motis::way_matches_storage{
            out_dir, cista::mmap::protection::WRITE, max_match};
        way_matches.preprocess_osr_matches(*tt, *pl, *w, *l, matches);
      }
    }

    return MR_OK;
  });
}

MR_API mr_status mr_open_network(const char* data_dir, mr_network** out_net) {
  return c_boundary([&]() -> mr_status {
    if (data_dir == nullptr || data_dir[0] == '\0' || out_net == nullptr) {
      return set_error(MR_ERR_INVALID_ARG,
                       "data_dir and out_net are required");
    }
    *out_net = nullptr;
    auto const dir = fs::path{data_dir};
    if (!fs::exists(dir)) {
      return set_error(MR_ERR_IO,
                       fmt::format("data_dir does not exist: {}", data_dir));
    }

    auto net = std::make_unique<mr_network>();
    net->dir_ = dir;

    auto const osr_dir = dir / "osr";
    if (fs::exists(osr_dir)) {
      net->w_ = std::make_unique<osr::ways>(osr_dir,
                                            cista::mmap::protection::READ);
      net->l_ = std::make_unique<osr::lookup>(*net->w_, osr_dir,
                                              cista::mmap::protection::READ);
      net->pl_ = std::make_unique<osr::platforms>(
          osr_dir, cista::mmap::protection::READ);
      net->pl_->build_rtree(*net->w_);
      if (fs::exists(osr_dir / "elevation_data.bin")) {
        net->elevations_ = osr::elevation_storage::try_open(osr_dir);
      }
    }

    auto const tt_path = dir / "tt.bin";
    if (fs::exists(tt_path)) {
      net->tt_ = n::timetable::read(tt_path);
      net->tt_->resolve();
      net->loc_tree_ = std::make_unique<motis::point_rtree<n::location_idx_t>>(
          motis::create_location_rtree(*net->tt_));
    }

    auto const matches_path = dir / "matches.bin";
    if (fs::exists(matches_path)) {
      net->matches_ = cista::read<motis::platform_matches_t>(matches_path);
    }

    if (fs::exists(dir / "way_matches.bin") &&
        fs::exists(dir / "way_matches_idx.bin")) {
      net->way_matches_ = std::make_unique<motis::way_matches_storage>(
          dir, cista::mmap::protection::READ, 25.0);
    }

    if (fs::exists(dir / "shapes_data.bin") &&
        fs::exists(dir / "shape_trip_offsets.bin")) {
      net->shapes_ = std::make_unique<n::shapes_storage>(
          dir, cista::mmap::protection::READ);
    }

    if (!net->w_ && !net->tt_) {
      return set_error(MR_ERR_IO,
                       fmt::format("no osr/ or tt.bin found in {}", data_dir));
    }

    *out_net = net.release();
    return MR_OK;
  });
}

MR_API void mr_close_network(mr_network* net) { delete net; }

MR_API mr_status mr_get_network_info(const mr_network* net,
                                     mr_network_info* out_info) {
  return c_boundary([&]() -> mr_status {
    if (net == nullptr || out_info == nullptr) {
      return set_error(MR_ERR_INVALID_ARG, "net and out_info are required");
    }
    std::memset(out_info, 0, sizeof(*out_info));
    if (net->tt_) {
      out_info->has_timetable = 1;
      out_info->n_stops = static_cast<std::uint64_t>(net->tt_->n_locations());
      out_info->n_routes = static_cast<std::uint64_t>(net->tt_->n_routes());
      out_info->n_trips =
          static_cast<std::uint64_t>(net->tt_->n_trips());
      auto const iv = net->tt_->external_interval();
      out_info->interval_from_unix_sec =
          std::chrono::duration_cast<std::chrono::seconds>(
              iv.from_.time_since_epoch())
              .count();
      out_info->interval_to_unix_sec =
          std::chrono::duration_cast<std::chrono::seconds>(
              iv.to_.time_since_epoch())
              .count();
    }
    if (net->w_) {
      out_info->has_osr = 1;
      out_info->n_osm_ways = static_cast<std::uint64_t>(net->w_->n_ways());
      out_info->n_osm_nodes = static_cast<std::uint64_t>(net->w_->n_nodes());
    }
    out_info->has_shapes = net->shapes_ ? 1 : 0;
    out_info->has_matches = net->matches_ ? 1 : 0;
    out_info->has_way_matches = net->way_matches_ ? 1 : 0;
    return MR_OK;
  });
}

MR_API mr_status mr_prepare_destinations(const mr_network* net,
                                         const double* dest_lats,
                                         const double* dest_lons,
                                         uint32_t n_dests,
                                         const mr_dest_options* opts,
                                         mr_destination_set** out_set) {
  return c_boundary([&]() -> mr_status {
    if (net == nullptr || dest_lats == nullptr || dest_lons == nullptr ||
        n_dests == 0U || out_set == nullptr) {
      return set_error(MR_ERR_INVALID_ARG,
                       "net, dest coords (n_dests > 0), and out_set required");
    }
    if (!net->tt_ || !net->w_ || !net->l_) {
      return set_error(MR_ERR_INVALID_ARG,
                       "network requires both timetable and OSR street graph");
    }
    *out_set = nullptr;

    mr_dest_options const def{};
    auto const& o = opts != nullptr ? *opts : def;
    int32_t const max_egress = o.max_egress_sec > 0 ? o.max_egress_sec : 1200;
    double const max_match =
        o.max_matching_distance_m > 0.0 ? o.max_matching_distance_m : 25.0;
    float const ped_speed = o.pedestrian_speed_mps > 0.0F
                                ? o.pedestrian_speed_mps
                                : motis::osr_parameters::kFootSpeed;
    unsigned const n_threads =
        o.n_threads > 0 ? static_cast<unsigned>(o.n_threads) : 1U;

    auto ds = std::make_unique<mr_destination_set>();
    ds->coords_.resize(n_dests);
    for (std::uint32_t i = 0U; i != n_dests; ++i) {
      ds->coords_[i] = geo::latlng{dest_lats[i], dest_lons[i]};
      ds->rtree_.add(ds->coords_[i], i);
    }
    ds->pedestrian_speed_ = ped_speed;
    ds->max_matching_distance_ = max_match;
    ds->max_egress_sec_ = max_egress;

    motis::osr_parameters params{};
    params.pedestrian_speed_ = ped_speed;

    auto const per_dest = macc::compute_connectors(
        net->env(), ds->coords_, osr::direction::kBackward,
        std::chrono::seconds{max_egress}, max_match, params, n_threads,
        o.cancel_fn, o.cancel_ud);

    auto edges = std::vector<macc::connector>{};
    for (std::uint32_t d = 0U; d != n_dests; ++d) {
      for (auto const& c : per_dest[d]) {
        if (c.minutes_ <= macc::kMaxConnectorMinutes) {
          edges.push_back(
              {d, c.stop_, static_cast<std::uint16_t>(c.minutes_)});
        }
      }
    }

    ds->egress_ = macc::csr::build(edges, net->tt_->n_locations(), true);
    ds->egress_.sort_by_minutes();
    std::uint64_t stops_with_egress = 0U;
    for (std::size_t s = 0U; s + 1U < ds->egress_.begin_.size(); ++s) {
      if (ds->egress_.begin_[s] != ds->egress_.begin_[s + 1U]) {
        ++stops_with_egress;
      }
    }
    ds->n_egress_stops_ = stops_with_egress;

    *out_set = ds.release();
    return MR_OK;
  });
}

MR_API void mr_free_destination_set(mr_destination_set* set) { delete set; }

MR_API mr_status mr_destination_set_stats(const mr_destination_set* set,
                                          uint32_t* out_n_dests,
                                          uint64_t* out_n_egress_edges,
                                          uint64_t* out_bytes) {
  return c_boundary([&]() -> mr_status {
    if (set == nullptr) {
      return set_error(MR_ERR_INVALID_ARG, "set is NULL");
    }
    if (out_n_dests != nullptr) {
      *out_n_dests = static_cast<std::uint32_t>(set->coords_.size());
    }
    if (out_n_egress_edges != nullptr) {
      *out_n_egress_edges = static_cast<std::uint64_t>(set->egress_.size());
    }
    if (out_bytes != nullptr) {
      *out_bytes = static_cast<std::uint64_t>(set->egress_.bytes());
    }
    return MR_OK;
  });
}

MR_API mr_status mr_prepare_direct_walks(const mr_network* net,
                                         const double* orig_lats,
                                         const double* orig_lons,
                                         uint32_t n_origs,
                                         const mr_destination_set* dests,
                                         int32_t max_direct_sec,
                                         double max_matching_distance_m,
                                         float pedestrian_speed_mps,
                                         int32_t n_threads,
                                         const char* save_path,
                                         mr_cancel_fn cancel_fn,
                                         void* cancel_ud,
                                         mr_direct_walks** out_direct) {
  return c_boundary([&]() -> mr_status {
    if (net == nullptr || orig_lats == nullptr || orig_lons == nullptr ||
        n_origs == 0U || dests == nullptr || out_direct == nullptr) {
      return set_error(MR_ERR_INVALID_ARG,
                       "invalid arguments to mr_prepare_direct_walks");
    }
    if (!net->w_ || !net->l_) {
      return set_error(MR_ERR_INVALID_ARG, "network has no OSR street graph");
    }
    *out_direct = nullptr;

    int32_t const max_sec = max_direct_sec > 0 ? max_direct_sec : 1800;
    double const max_match =
        max_matching_distance_m > 0.0 ? max_matching_distance_m : 25.0;
    float const ped_speed = pedestrian_speed_mps > 0.0F
                                ? pedestrian_speed_mps
                                : motis::osr_parameters::kFootSpeed;
    unsigned const threads =
        n_threads > 0 ? static_cast<unsigned>(n_threads) : 1U;
    double const radius_m =
        static_cast<double>(max_sec) * static_cast<double>(ped_speed);

    motis::osr_parameters params{};
    params.pedestrian_speed_ = ped_speed;

    auto per_orig = std::vector<
        std::vector<std::pair<std::uint32_t, std::uint16_t>>>(n_origs);
    auto next = std::atomic_size_t{0U};
    auto cancelled = std::atomic_bool{false};
    auto const env = net->env();

    auto worker = [&]() {
      for (auto i = next++; i < n_origs; i = next++) {
        if (cancelled.load(std::memory_order_relaxed)) {
          break;
        }
        if (cancel_fn != nullptr && cancel_fn(cancel_ud) != 0) {
          cancelled.store(true, std::memory_order_relaxed);
          break;
        }
        per_orig[i] = macc::compute_direct(
            env, geo::latlng{orig_lats[i], orig_lons[i]}, dests->coords_,
            &dests->rtree_, static_cast<double>(max_sec), radius_m, max_match,
            params);
      }
    };

    if (threads <= 1U || n_origs <= 1U) {
      worker();
    } else {
      auto const k = std::min<std::size_t>(threads, n_origs);
      auto pool = std::vector<std::thread>{};
      pool.reserve(k);
      for (std::size_t i = 0U; i != k; ++i) {
        pool.emplace_back(worker);
      }
      for (auto& th : pool) {
        th.join();
      }
    }
    if (cancelled.load()) {
      throw macc::operation_cancelled{};
    }

    auto dw = std::make_unique<mr_direct_walks>();
    dw->n_origs_ = n_origs;
    dw->n_dests_ = static_cast<std::uint32_t>(dests->coords_.size());
    dw->mem_begin_.resize(static_cast<std::size_t>(n_origs) + 1U, 0U);
    std::uint64_t total_edges = 0U;
    for (std::uint32_t i = 0U; i != n_origs; ++i) {
      total_edges += per_orig[i].size();
      dw->mem_begin_[i + 1U] = static_cast<std::uint32_t>(total_edges);
    }
    dw->n_edges_ = total_edges;
    dw->mem_dest_.reserve(total_edges);
    dw->mem_min_.reserve(total_edges);
    for (std::uint32_t i = 0U; i != n_origs; ++i) {
      for (auto const& [d, m] : per_orig[i]) {
        dw->mem_dest_.push_back(d);
        dw->mem_min_.push_back(m);
      }
    }

    if (save_path != nullptr && save_path[0] != '\0') {
      mr_direct_walks::file_header hdr{};
      std::memcpy(hdr.magic, mr_direct_walks::kMagic, 8U);
      hdr.n_origs = dw->n_origs_;
      hdr.n_dests = dw->n_dests_;
      hdr.n_edges = dw->n_edges_;

      std::ofstream ofs(save_path, std::ios::binary | std::ios::trunc);
      if (!ofs) {
        return set_error(MR_ERR_IO,
                         fmt::format("cannot open '{}' for writing", save_path));
      }
      ofs.write(reinterpret_cast<char const*>(&hdr), sizeof(hdr));
      ofs.write(reinterpret_cast<char const*>(dw->mem_begin_.data()),
                static_cast<std::streamsize>(dw->mem_begin_.size() *
                                             sizeof(std::uint32_t)));
      ofs.write(reinterpret_cast<char const*>(dw->mem_dest_.data()),
                static_cast<std::streamsize>(dw->mem_dest_.size() *
                                             sizeof(std::uint32_t)));
      ofs.write(reinterpret_cast<char const*>(dw->mem_min_.data()),
                static_cast<std::streamsize>(dw->mem_min_.size() *
                                             sizeof(std::uint16_t)));
      ofs.close();
      if (!ofs) {
        return set_error(MR_ERR_IO,
                         fmt::format("failed writing '{}'", save_path));
      }
      // Switch handle to zero-copy mmap backed by the written file
      dw->mem_begin_.clear();
      dw->mem_begin_.shrink_to_fit();
      dw->mem_dest_.clear();
      dw->mem_dest_.shrink_to_fit();
      dw->mem_min_.clear();
      dw->mem_min_.shrink_to_fit();
      dw->mm_.emplace(save_path, cista::mmap::protection::READ);
      dw->is_mmap_ = true;
    }

    *out_direct = dw.release();
    return MR_OK;
  });
}

MR_API mr_status mr_open_direct_walks(const char* path,
                                      mr_direct_walks** out_direct) {
  return c_boundary([&]() -> mr_status {
    if (path == nullptr || path[0] == '\0' || out_direct == nullptr) {
      return set_error(MR_ERR_INVALID_ARG, "path and out_direct are required");
    }
    *out_direct = nullptr;
    auto dw = std::make_unique<mr_direct_walks>();
    dw->mm_.emplace(path, cista::mmap::protection::READ);
    if (dw->mm_->size() < sizeof(mr_direct_walks::file_header)) {
      return set_error(MR_ERR_IO, "direct_walks file too small");
    }
    auto const* hdr =
        reinterpret_cast<mr_direct_walks::file_header const*>(dw->mm_->data());
    if (std::memcmp(hdr->magic, mr_direct_walks::kMagic, 8U) != 0) {
      return set_error(MR_ERR_IO, "direct_walks file magic mismatch");
    }
    auto const expected_size =
        sizeof(mr_direct_walks::file_header) +
        static_cast<std::size_t>(hdr->n_origs + 1U) * sizeof(std::uint32_t) +
        static_cast<std::size_t>(hdr->n_edges) *
            (sizeof(std::uint32_t) + sizeof(std::uint16_t));
    if (dw->mm_->size() != expected_size) {
      return set_error(MR_ERR_IO, "direct_walks file size mismatch");
    }
    dw->n_origs_ = hdr->n_origs;
    dw->n_dests_ = hdr->n_dests;
    dw->n_edges_ = hdr->n_edges;
    dw->is_mmap_ = true;
    *out_direct = dw.release();
    return MR_OK;
  });
}

MR_API void mr_free_direct_walks(mr_direct_walks* dw) { delete dw; }

MR_API mr_status mr_direct_walks_stats(const mr_direct_walks* dw,
                                       uint32_t* out_n_origs,
                                       uint32_t* out_n_dests,
                                       uint64_t* out_n_edges,
                                       uint64_t* out_bytes,
                                       int32_t* out_is_mmap) {
  return c_boundary([&]() -> mr_status {
    if (dw == nullptr) {
      return set_error(MR_ERR_INVALID_ARG, "dw is NULL");
    }
    if (out_n_origs) *out_n_origs = dw->n_origs_;
    if (out_n_dests) *out_n_dests = dw->n_dests_;
    if (out_n_edges) *out_n_edges = dw->n_edges_;
    if (out_bytes) *out_bytes = dw->bytes();
    if (out_is_mmap) *out_is_mmap = dw->is_mmap_ ? 1 : 0;
    return MR_OK;
  });
}

MR_API mr_status mr_compute_matrix_accessibility(
    const mr_network* net,
    const double* orig_lats,
    const double* orig_lons,
    uint32_t n_origs,
    const mr_destination_set* dests,
    const mr_matrix_options* opts,
    const double* opportunities,
    uint32_t n_opp,
    uint16_t* out_ttm,
    double* out_acc) {
  return c_boundary([&]() -> mr_status {
    if (net == nullptr || orig_lats == nullptr || orig_lons == nullptr ||
        n_origs == 0U || dests == nullptr || opts == nullptr) {
      return set_error(MR_ERR_INVALID_ARG,
                       "invalid arguments to mr_compute_matrix_accessibility");
    }
    if (!net->tt_ || !net->w_ || !net->l_) {
      return set_error(MR_ERR_INVALID_ARG,
                       "network requires both timetable and OSR street graph");
    }
    if (out_ttm == nullptr && out_acc == nullptr) {
      return set_error(MR_ERR_INVALID_ARG,
                       "at least one of out_ttm or out_acc must be non-NULL");
    }
    auto const n_dests = static_cast<std::uint32_t>(dests->coords_.size());
    if (out_acc != nullptr &&
        (opportunities == nullptr || n_opp == 0U ||
         opts->cutoffs_min == nullptr || opts->n_cutoffs == 0U)) {
      return set_error(
          MR_ERR_INVALID_ARG,
          "out_acc requires opportunities (n_opp > 0) and cutoffs_min");
    }
    if (opts->direct_mode == MR_DIRECT_CSR) {
      if (opts->direct_csr == nullptr) {
        return set_error(MR_ERR_INVALID_ARG,
                         "MR_DIRECT_CSR requires direct_csr != NULL");
      }
      if (opts->direct_csr->n_origs_ != n_origs ||
          opts->direct_csr->n_dests_ != n_dests) {
        return set_error(MR_ERR_INVALID_ARG,
                         "direct_csr dimensions do not match origins/dests");
      }
    }

    int32_t const max_tt =
        opts->max_travel_time_min > 0 ? opts->max_travel_time_min : 120;
    int32_t const max_access =
        opts->max_access_sec > 0 ? opts->max_access_sec : 1200;
    int32_t const max_direct =
        opts->max_direct_sec > 0 ? opts->max_direct_sec : max_tt * 60;
    int32_t const max_transfers =
        opts->max_transfers >= 0
            ? std::min<int32_t>(opts->max_transfers, n::routing::kMaxTransfers)
            : 5;
    double const max_match = opts->max_matching_distance_m > 0.0
                                 ? opts->max_matching_distance_m
                                 : 25.0;
    float const ped_speed = opts->pedestrian_speed_mps > 0.0F
                                ? opts->pedestrian_speed_mps
                                : motis::osr_parameters::kFootSpeed;
    int32_t const step_min = opts->step_minutes > 0 ? opts->step_minutes : 1;
    int32_t const win_min =
        opts->window_minutes > 1 ? opts->window_minutes : 1;
    std::uint32_t const dep_count =
        win_min <= 1 ? 1U
                     : static_cast<std::uint32_t>((win_min + step_min - 1) /
                                                  step_min);
    unsigned const threads =
        opts->n_threads > 0 ? static_cast<unsigned>(opts->n_threads) : 1U;

    std::vector<int> pcts;
    if (opts->percentiles != nullptr && opts->n_percentiles > 0U) {
      pcts.assign(opts->percentiles, opts->percentiles + opts->n_percentiles);
    } else {
      pcts = {50};
    }
    macc::check_strictly_increasing(pcts, 1, 100, "percentiles");

    std::vector<int> cutoffs;
    if (opts->cutoffs_min != nullptr && opts->n_cutoffs > 0U) {
      cutoffs.assign(opts->cutoffs_min, opts->cutoffs_min + opts->n_cutoffs);
      macc::check_strictly_increasing(cutoffs, 1, 1440, "cutoffs");
    } else {
      cutoffs = {max_tt};
    }

    std::vector<std::vector<double>> opp_vecs;
    std::vector<std::string> opp_names;
    if (out_acc != nullptr) {
      opp_vecs.resize(n_opp);
      opp_names.resize(n_opp);
      for (std::uint32_t oi = 0U; oi != n_opp; ++oi) {
        opp_vecs[oi].assign(
            opportunities + static_cast<std::size_t>(oi) * n_dests,
            opportunities + static_cast<std::size_t>(oi + 1U) * n_dests);
        opp_names[oi] = fmt::format("opp_{}", oi);
      }
    }
    auto const decay_spec =
        build_decay_spec(opts->decay_type, opts->decay_value);
    macc::r5r_reducer const reducer(n_dests, dep_count, pcts, cutoffs,
                                    decay_spec, std::move(opp_vecs),
                                    std::move(opp_names));

    std::int64_t const dep_start_min = opts->departure_unix_sec / 60;
    std::int64_t const dep_last_min =
        dep_start_min + static_cast<std::int64_t>(dep_count - 1U) * step_min;
    auto const base_first = macc::day_base(*net->tt_, dep_start_min);
    auto const base_last = macc::day_base(*net->tt_, dep_last_min);
    bool const use_range = (dep_count > 1U) && (base_first == base_last);

    macc::search_settings ss{};
    ss.dep_start_ = dep_start_min;
    ss.dep_count_ = dep_count;
    ss.dep_step_ = step_min;
    ss.max_travel_ = static_cast<std::uint16_t>(max_tt);
    ss.max_transfers_ = static_cast<std::uint8_t>(max_transfers);
    ss.reuse_state_ = true;
    ss.range_ = use_range;
    ss.window_base_ = base_first;
    ss.clasz_mask_ = n::routing::all_clasz_allowed();

    motis::osr_parameters osr_params{};
    osr_params.pedestrian_speed_ = ped_speed;
    double const direct_radius_m =
        static_cast<double>(max_direct) * static_cast<double>(ped_speed);

    // Precompute access connectors for all origins in parallel
    auto orig_coords = std::vector<geo::latlng>(n_origs);
    for (std::uint32_t i = 0U; i != n_origs; ++i) {
      orig_coords[i] = geo::latlng{orig_lats[i], orig_lons[i]};
    }
    auto const env = net->env();
    auto const access_per_orig = macc::compute_connectors(
        env, orig_coords, osr::direction::kForward,
        std::chrono::seconds{max_access}, max_match, osr_params, threads,
        opts->cancel_fn, opts->cancel_ud);

    auto const n_p = pcts.size();
    auto const n_c = cutoffs.size();
    auto const acc_stride = static_cast<std::size_t>(n_opp) * n_p * n_c;
    auto const ttm_stride = static_cast<std::size_t>(n_dests) * n_p;

    auto next = std::atomic_size_t{0U};
    auto cancelled = std::atomic_bool{false};

    auto worker = [&]() {
      macc::search_worker<std::uint16_t> sw;
      sw.resize(dep_count, n_dests, false, false);
      macc::search_timers tm{};
      null_egress_stats st{};
      std::vector<n::routing::offset> starts;
      std::vector<std::uint32_t> otf_dest;
      std::vector<std::uint16_t> otf_min;
      std::vector<std::uint16_t> ttm_row;
      std::vector<double> acc_row;

      for (auto oi = next++; oi < n_origs; oi = next++) {
        if (cancelled.load(std::memory_order_relaxed)) {
          break;
        }
        if (opts->cancel_fn != nullptr && opts->cancel_fn(opts->cancel_ud) != 0) {
          cancelled.store(true, std::memory_order_relaxed);
          break;
        }

        starts.clear();
        starts.reserve(access_per_orig[oi].size());
        for (auto const& c : access_per_orig[oi]) {
          if (c.minutes_ <= macc::kMaxConnectorMinutes) {
            starts.emplace_back(
                n::location_idx_t{c.stop_},
                n::duration_t{static_cast<std::int16_t>(c.minutes_)},
                n::routing::transport_mode_t::payload_t{
                    static_cast<std::uint16_t>(osr::search_profile::kFoot)});
          }
        }

        std::span<std::uint32_t const> d_dest;
        std::span<std::uint16_t const> d_min;
        if (opts->direct_mode == MR_DIRECT_CSR) {
          auto const* dw = opts->direct_csr;
          auto const b = dw->begin_ptr()[oi];
          auto const e = dw->begin_ptr()[oi + 1U];
          d_dest = {dw->dest_ptr() + b, e - b};
          d_min = {dw->min_ptr() + b, e - b};
        } else if (opts->direct_mode == MR_DIRECT_ON_THE_FLY) {
          auto const pairs = macc::compute_direct(
              env, orig_coords[oi], dests->coords_, &dests->rtree_,
              static_cast<double>(max_direct), direct_radius_m, max_match,
              osr_params);
          otf_dest.resize(pairs.size());
          otf_min.resize(pairs.size());
          for (std::size_t k = 0U; k != pairs.size(); ++k) {
            otf_dest[k] = pairs[k].first;
            otf_min[k] = pairs[k].second;
          }
          d_dest = otf_dest;
          d_min = otf_min;
        }

        macc::route_origin<false>(
            *net->tt_, ss, starts, d_dest, d_min, dests->egress_, n_dests,
            dests->n_egress_stops_, sw, tm, st);

        if (dep_count == 1U && n_p == 1U && out_acc == nullptr &&
            out_ttm != nullptr) {
          std::memcpy(out_ttm + oi * ttm_stride, sw.tt_buf_.data(),
                      n_dests * sizeof(std::uint16_t));
        } else {
          reducer.reduce(sw.tt_buf_.data(),
                         macc::search_worker<std::uint16_t>::kUnreachableT,
                         ttm_row, acc_row);
          if (out_ttm != nullptr) {
            std::memcpy(out_ttm + oi * ttm_stride, ttm_row.data(),
                        ttm_stride * sizeof(std::uint16_t));
          }
          if (out_acc != nullptr) {
            std::memcpy(out_acc + oi * acc_stride, acc_row.data(),
                        acc_stride * sizeof(double));
          }
        }
      }
    };

    if (threads <= 1U || n_origs <= 1U) {
      worker();
    } else {
      auto const k = std::min<std::size_t>(threads, n_origs);
      auto pool = std::vector<std::thread>{};
      pool.reserve(k);
      for (std::size_t i = 0U; i != k; ++i) {
        pool.emplace_back(worker);
      }
      for (auto& th : pool) {
        th.join();
      }
    }
    if (cancelled.load()) {
      throw macc::operation_cancelled{};
    }

    return MR_OK;
  });
}

MR_API mr_status mr_street_matrix(const mr_network* net,
                                  const double* orig_lats,
                                  const double* orig_lons,
                                  uint32_t n_origs,
                                  const double* dest_lats,
                                  const double* dest_lons,
                                  uint32_t n_dests,
                                  mr_street_mode mode,
                                  int32_t max_duration_sec,
                                  double max_matching_distance_m,
                                  float speed_mps,
                                  int32_t n_threads,
                                  mr_cancel_fn cancel_fn,
                                  void* cancel_ud,
                                  int32_t* out_sec,
                                  double* out_dist_m) {
  return c_boundary([&]() -> mr_status {
    if (net == nullptr || orig_lats == nullptr || orig_lons == nullptr ||
        dest_lats == nullptr || dest_lons == nullptr || n_origs == 0U ||
        n_dests == 0U || out_sec == nullptr) {
      return set_error(MR_ERR_INVALID_ARG,
                       "invalid arguments to mr_street_matrix");
    }
    if (!net->w_ || !net->l_) {
      return set_error(MR_ERR_INVALID_ARG, "network has no OSR street graph");
    }

    osr::search_profile profile = osr::search_profile::kFoot;
    motis::osr_parameters params{};
    switch (mode) {
      case MR_STREET_WALK:
        profile = osr::search_profile::kFoot;
        if (speed_mps > 0.0F) params.pedestrian_speed_ = speed_mps;
        break;
      case MR_STREET_BIKE:
        profile = osr::search_profile::kBike;
        if (speed_mps > 0.0F) params.cycling_speed_ = speed_mps;
        break;
      case MR_STREET_CAR:
        profile = osr::search_profile::kCar;
        break;
      default:
        return set_error(MR_ERR_INVALID_ARG, "invalid street mode");
    }

    int32_t const max_sec = max_duration_sec > 0 ? max_duration_sec : 3600;
    double const max_match =
        max_matching_distance_m > 0.0 ? max_matching_distance_m : 25.0;
    unsigned const threads =
        n_threads > 0 ? static_cast<unsigned>(n_threads) : 1U;
    bool const want_dist = out_dist_m != nullptr;

    auto many = std::vector<osr::location>(n_dests);
    for (std::uint32_t j = 0U; j != n_dests; ++j) {
      many[j] = osr::location{geo::latlng{dest_lats[j], dest_lons[j]},
                              osr::kNoLevel};
    }

    auto const prof_params = motis::to_profile_parameters(profile, params);
    auto next = std::atomic_size_t{0U};
    auto cancelled = std::atomic_bool{false};

    auto worker = [&]() {
      for (auto i = next++; i < n_origs; i = next++) {
        if (cancelled.load(std::memory_order_relaxed)) {
          break;
        }
        if (cancel_fn != nullptr && cancel_fn(cancel_ud) != 0) {
          cancelled.store(true, std::memory_order_relaxed);
          break;
        }
        auto const paths = osr::route(
            prof_params, *net->w_, *net->l_, profile,
            osr::location{geo::latlng{orig_lats[i], orig_lons[i]},
                          osr::kNoLevel},
            many, std::chrono::seconds{max_sec}, osr::direction::kForward,
            max_match, nullptr, nullptr, net->elevations_.get(),
            [&](auto&&) { return want_dist; });
        for (std::uint32_t j = 0U; j != n_dests; ++j) {
          auto const idx = static_cast<std::size_t>(i) * n_dests + j;
          if (paths[j].has_value()) {
            out_sec[idx] = static_cast<std::int32_t>(paths[j]->duration_.count());
            if (want_dist) out_dist_m[idx] = paths[j]->dist_;
          } else {
            out_sec[idx] = -1;
            if (want_dist)
              out_dist_m[idx] = std::numeric_limits<double>::quiet_NaN();
          }
        }
      }
    };

    if (threads <= 1U || n_origs <= 1U) {
      worker();
    } else {
      auto const k = std::min<std::size_t>(threads, n_origs);
      auto pool = std::vector<std::thread>{};
      pool.reserve(k);
      for (std::size_t i = 0U; i != k; ++i) {
        pool.emplace_back(worker);
      }
      for (auto& th : pool) {
        th.join();
      }
    }
    if (cancelled.load()) {
      throw macc::operation_cancelled{};
    }
    return MR_OK;
  });
}

MR_API mr_status mr_detailed_itineraries(const mr_network* net,
                                         const double* from_lats,
                                         const double* from_lons,
                                         const double* to_lats,
                                         const double* to_lons,
                                         uint32_t n_pairs,
                                         const mr_itinerary_options* opts,
                                         mr_itineraries** out_itins) {
  return c_boundary([&]() -> mr_status {
    if (net == nullptr || from_lats == nullptr || from_lons == nullptr ||
        to_lats == nullptr || to_lons == nullptr || n_pairs == 0U ||
        opts == nullptr || out_itins == nullptr) {
      return set_error(MR_ERR_INVALID_ARG,
                       "invalid arguments to mr_detailed_itineraries");
    }
    if (!net->tt_ || !net->w_ || !net->l_) {
      return set_error(MR_ERR_INVALID_ARG,
                       "network requires both timetable and OSR street graph");
    }
    *out_itins = nullptr;

    int32_t const max_tt =
        opts->max_travel_time_min > 0 ? opts->max_travel_time_min : 120;
    int32_t const max_access =
        opts->max_access_sec > 0 ? opts->max_access_sec : 1200;
    int32_t const max_egress =
        opts->max_egress_sec > 0 ? opts->max_egress_sec : 1200;
    int32_t const max_direct =
        opts->max_direct_sec > 0 ? opts->max_direct_sec : 1800;
    int32_t const max_transfers =
        opts->max_transfers >= 0
            ? std::min<int32_t>(opts->max_transfers, n::routing::kMaxTransfers)
            : 5;
    double const max_match = opts->max_matching_distance_m > 0.0
                                 ? opts->max_matching_distance_m
                                 : 25.0;
    float const ped_speed = opts->pedestrian_speed_mps > 0.0F
                                ? opts->pedestrian_speed_mps
                                : motis::osr_parameters::kFootSpeed;
    bool const want_geom = opts->include_geometry != 0;
    bool const want_direct = opts->include_direct_walk != 0;
    unsigned const threads =
        opts->n_threads > 0 ? static_cast<unsigned>(opts->n_threads) : 1U;

    motis::osr_parameters osr_params{};
    osr_params.pedestrian_speed_ = ped_speed;
    auto const foot_params =
        motis::to_profile_parameters(osr::search_profile::kFoot, osr_params);
    auto const env = net->env();

    struct leg_rec {
      std::string mode;
      std::string from_stop_id;
      std::string to_stop_id;
      std::string route_id;
      std::string route_short;
      std::string trip_id;
      std::int64_t dep_sec{0};
      std::int64_t arr_sec{0};
      std::int32_t dur_sec{0};
      std::int32_t wait_sec{0};
      double dist_m{0.0};
      std::vector<geo::latlng> geom;
    };

    struct itin_rec {
      std::uint32_t pair_idx{0};
      std::uint32_t option_idx{0};
      std::int64_t dep_sec{0};
      std::int64_t arr_sec{0};
      std::int32_t total_sec{0};
      std::int32_t walk_sec{0};
      std::int32_t wait_sec{0};
      std::int32_t in_veh_sec{0};
      double total_dist_m{0.0};
      std::int32_t n_transfers{0};
      std::vector<leg_rec> legs;
    };

    auto per_pair = std::vector<std::vector<itin_rec>>(n_pairs);
    auto next = std::atomic_size_t{0U};
    auto cancelled = std::atomic_bool{false};

    auto const stop_loc = [&](n::location_idx_t const l) -> osr::location {
      if (net->matches_ && net->pl_ && to_idx(l) < net->matches_->size()) {
        return motis::get_loc(*net->tt_, *net->w_, *net->pl_, *net->matches_,
                              l);
      }
      return osr::location{net->tt_->locations_.coordinates_[l],
                           osr::level_t{0.F}};
    };

    auto const extract_osr_poly =
        [](osr::path const& p, std::vector<geo::latlng>& out_pts) {
          for (auto const& seg : p.segments_) {
            for (auto const& pt : seg.polyline_) {
              if (out_pts.empty() ||
                  out_pts.back().lat_ != pt.lat_ ||
                  out_pts.back().lng_ != pt.lng_) {
                out_pts.push_back(pt);
              }
            }
          }
        };

    auto worker = [&]() {
      n::routing::search_state s_state;
      n::routing::raptor_state r_state;

      for (auto pi = next++; pi < n_pairs; pi = next++) {
        if (cancelled.load(std::memory_order_relaxed)) {
          break;
        }
        if (opts->cancel_fn != nullptr && opts->cancel_fn(opts->cancel_ud) != 0) {
          cancelled.store(true, std::memory_order_relaxed);
          break;
        }

        geo::latlng const from_ll{from_lats[pi], from_lons[pi]};
        geo::latlng const to_ll{to_lats[pi], to_lons[pi]};
        auto& out_list = per_pair[pi];
        std::uint32_t opt_idx = 0U;

        // Direct walk option
        if (want_direct &&
            geo::distance(from_ll, to_ll) <=
                static_cast<double>(max_direct) * ped_speed) {
          auto const p = osr::route(
              foot_params, *net->w_, *net->l_, osr::search_profile::kFoot,
              osr::location{from_ll, osr::kNoLevel},
              osr::location{to_ll, osr::kNoLevel},
              std::chrono::seconds{max_direct}, osr::direction::kForward,
              max_match, nullptr, nullptr, net->elevations_.get());
          if (p.has_value()) {
            itin_rec ir;
            ir.pair_idx = static_cast<std::uint32_t>(pi);
            ir.option_idx = opt_idx++;
            ir.dep_sec = opts->departure_unix_sec;
            ir.walk_sec = static_cast<std::int32_t>(p->duration_.count());
            ir.total_sec = ir.walk_sec;
            ir.arr_sec = ir.dep_sec + ir.total_sec;
            ir.total_dist_m = p->dist_;
            ir.n_transfers = 0;

            leg_rec lr;
            lr.mode = "WALK";
            lr.dep_sec = ir.dep_sec;
            lr.arr_sec = ir.arr_sec;
            lr.dur_sec = ir.walk_sec;
            lr.dist_m = p->dist_;
            if (want_geom) {
              extract_osr_poly(*p, lr.geom);
              if (lr.geom.empty()) {
                lr.geom = {from_ll, to_ll};
              }
            }
            ir.legs.push_back(std::move(lr));
            out_list.push_back(std::move(ir));
          }
        }

        // Transit routing via nigiri::routing::raptor_search
        auto access = macc::compute_walk_offsets(
            env, from_ll, osr::direction::kForward,
            std::chrono::seconds{max_access}, max_match, osr_params);
        auto egress = macc::compute_walk_offsets(
            env, to_ll, osr::direction::kBackward,
            std::chrono::seconds{max_egress}, max_match, osr_params);
        if (access.empty() || egress.empty()) {
          continue;
        }

        auto const dep_min = n::unixtime_t{
            n::i32_minutes{static_cast<std::int32_t>(opts->departure_unix_sec /
                                                     60)}};
        n::routing::query q;
        if (opts->window_minutes > 0) {
          q.start_time_ = n::interval<n::unixtime_t>{
              dep_min, dep_min + n::duration_t{opts->window_minutes}};
        } else {
          q.start_time_ = dep_min;
        }
        q.start_match_mode_ = n::routing::location_match_mode::kIntermodal;
        q.dest_match_mode_ = n::routing::location_match_mode::kIntermodal;
        q.start_ = std::move(access);
        q.destination_ = std::move(egress);
        q.max_transfers_ = static_cast<std::uint8_t>(max_transfers);
        q.max_travel_time_ = n::duration_t{static_cast<std::int16_t>(max_tt)};
        q.min_connection_count_ = 0U;
        q.extend_interval_earlier_ = false;
        q.extend_interval_later_ = false;
        q.allowed_claszes_ = n::routing::all_clasz_allowed();

        auto const res = n::routing::raptor_search(
            *net->tt_, nullptr, s_state, r_state, std::move(q),
            n::direction::kForward);

        for (auto const& j : *res.journeys_) {
          itin_rec ir;
          ir.pair_idx = static_cast<std::uint32_t>(pi);
          ir.option_idx = opt_idx++;
          ir.dep_sec = std::chrono::duration_cast<std::chrono::seconds>(
                           j.start_time_.time_since_epoch())
                           .count();
          ir.arr_sec = std::chrono::duration_cast<std::chrono::seconds>(
                           j.dest_time_.time_since_epoch())
                           .count();
          ir.total_sec = static_cast<std::int32_t>(ir.arr_sec - ir.dep_sec);
          ir.n_transfers = static_cast<std::int32_t>(j.transfers_);

          std::int64_t prev_arr = ir.dep_sec;
          for (std::size_t li = 0U; li != j.legs_.size(); ++li) {
            auto const& lg = j.legs_[li];
            leg_rec lr;
            lr.dep_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             lg.dep_time_.time_since_epoch())
                             .count();
            lr.arr_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             lg.arr_time_.time_since_epoch())
                             .count();
            lr.dur_sec = static_cast<std::int32_t>(lr.arr_sec - lr.dep_sec);
            lr.wait_sec =
                li == 0U
                    ? 0
                    : static_cast<std::int32_t>(
                          std::max<std::int64_t>(0, lr.dep_sec - prev_arr));
            ir.wait_sec += lr.wait_sec;
            prev_arr = lr.arr_sec;

            if (auto const* run =
                    std::get_if<n::routing::journey::run_enter_exit>(
                        &lg.uses_)) {
              auto const fr = n::rt::frun{*net->tt_, nullptr, run->r_};
              auto const enter = fr[run->stop_range_.from_];
              auto const exit = fr[run->stop_range_.to_ - 1U];
              lr.mode = clasz_to_mode_str(enter.get_clasz(n::event_type::kDep));
              lr.from_stop_id =
                  std::string{net->tt_->locations_.ids_[lg.from_].view()};
              lr.to_stop_id =
                  std::string{net->tt_->locations_.ids_[lg.to_].view()};
              lr.route_id =
                  std::string{enter.get_route_id(n::event_type::kDep)};
              lr.route_short =
                  std::string{enter.route_short_name(n::event_type::kDep, {})};
              auto const trip_idx = enter.get_trip_idx(n::event_type::kDep);
              if (trip_idx != n::trip_idx_t::invalid()) {
                auto const tid = fr.id();
                lr.trip_id = std::string{tid.id_};
              }
              ir.in_veh_sec += lr.dur_sec;

              // Transit geometry from GTFS shapes_storage (fallback: stop coords)
              if (net->shapes_ && trip_idx != n::trip_idx_t::invalid()) {
                auto const span =
                    net->shapes_->get_shape(trip_idx, run->stop_range_);
                if (span.size() >= 2U) {
                  lr.dist_m = polyline_length_m(span);
                  if (want_geom) {
                    lr.geom.assign(span.begin(), span.end());
                  }
                }
              }
              if (lr.geom.empty()) {
                std::vector<geo::latlng> stop_pts;
                for (auto si = run->stop_range_.from_;
                     si != run->stop_range_.to_; ++si) {
                  stop_pts.push_back(fr[si].pos());
                }
                if (lr.dist_m == 0.0 && stop_pts.size() >= 2U) {
                  lr.dist_m = polyline_length_m(stop_pts);
                }
                if (want_geom) {
                  lr.geom = std::move(stop_pts);
                }
              }
              ir.total_dist_m += lr.dist_m;
            } else {
              // Walk leg (access, egress, or inter-stop footpath)
              lr.mode = "WALK";
              bool const is_start_special =
                  to_idx(lg.from_) < n::kNSpecialStations;
              bool const is_end_special =
                  to_idx(lg.to_) < n::kNSpecialStations;
              osr::location const a =
                  is_start_special
                      ? osr::location{from_ll, osr::kNoLevel}
                      : stop_loc(lg.from_);
              osr::location const b =
                  is_end_special ? osr::location{to_ll, osr::kNoLevel}
                                 : stop_loc(lg.to_);
              if (!is_start_special) {
                lr.from_stop_id =
                    std::string{net->tt_->locations_.ids_[lg.from_].view()};
              }
              if (!is_end_special) {
                lr.to_stop_id =
                    std::string{net->tt_->locations_.ids_[lg.to_].view()};
              }
              auto const max_walk_s = std::chrono::seconds{
                  std::max<int32_t>(std::max(max_access, max_egress),
                                    lr.dur_sec + 300)};
              auto const p = osr::route(
                  foot_params, *net->w_, *net->l_, osr::search_profile::kFoot,
                  a, b, max_walk_s, osr::direction::kForward, max_match,
                  nullptr, nullptr, net->elevations_.get());
              if (p.has_value()) {
                lr.dist_m = p->dist_;
                if (want_geom) {
                  extract_osr_poly(*p, lr.geom);
                }
              } else {
                lr.dist_m = geo::distance(a.pos_, b.pos_);
              }
              if (want_geom && lr.geom.empty()) {
                lr.geom = {a.pos_, b.pos_};
              }
              ir.walk_sec += lr.dur_sec;
              ir.total_dist_m += lr.dist_m;
            }
            ir.legs.push_back(std::move(lr));
          }
          out_list.push_back(std::move(ir));
        }
      }
    };

    if (threads <= 1U || n_pairs <= 1U) {
      worker();
    } else {
      auto const k = std::min<std::size_t>(threads, n_pairs);
      auto pool = std::vector<std::thread>{};
      pool.reserve(k);
      for (std::size_t i = 0U; i != k; ++i) {
        pool.emplace_back(worker);
      }
      for (auto& th : pool) {
        th.join();
      }
    }
    if (cancelled.load()) {
      throw macc::operation_cancelled{};
    }

    // Flatten into columnar mr_itineraries struct
    auto out = std::make_unique<mr_itineraries>();
    for (std::uint32_t pi = 0U; pi != n_pairs; ++pi) {
      for (auto& ir : per_pair[pi]) {
        auto const itin_idx =
            static_cast<std::uint32_t>(out->itin_pair_idx_.size());
        auto const leg_off =
            static_cast<std::uint32_t>(out->leg_itin_idx_.size());
        out->itin_pair_idx_.push_back(ir.pair_idx);
        out->itin_option_idx_.push_back(ir.option_idx);
        out->itin_dep_unix_sec_.push_back(ir.dep_sec);
        out->itin_arr_unix_sec_.push_back(ir.arr_sec);
        out->itin_total_sec_.push_back(ir.total_sec);
        out->itin_walk_sec_.push_back(ir.walk_sec);
        out->itin_wait_sec_.push_back(ir.wait_sec);
        out->itin_in_vehicle_sec_.push_back(ir.in_veh_sec);
        out->itin_total_dist_m_.push_back(ir.total_dist_m);
        out->itin_n_transfers_.push_back(ir.n_transfers);
        out->itin_leg_offset_.push_back(leg_off);
        out->itin_leg_count_.push_back(
            static_cast<std::uint32_t>(ir.legs.size()));

        for (std::uint32_t li = 0U; li != ir.legs.size(); ++li) {
          auto& lr = ir.legs[li];
          out->leg_itin_idx_.push_back(itin_idx);
          out->leg_idx_.push_back(li);
          out->leg_mode_store_.push_back(std::move(lr.mode));
          out->leg_from_stop_store_.push_back(std::move(lr.from_stop_id));
          out->leg_to_stop_store_.push_back(std::move(lr.to_stop_id));
          out->leg_route_id_store_.push_back(std::move(lr.route_id));
          out->leg_route_short_store_.push_back(std::move(lr.route_short));
          out->leg_trip_id_store_.push_back(std::move(lr.trip_id));
          out->leg_dep_unix_sec_.push_back(lr.dep_sec);
          out->leg_arr_unix_sec_.push_back(lr.arr_sec);
          out->leg_duration_sec_.push_back(lr.dur_sec);
          out->leg_wait_sec_.push_back(lr.wait_sec);
          out->leg_distance_m_.push_back(lr.dist_m);

          auto const pt_off =
              static_cast<std::uint32_t>(out->geom_lats_.size());
          for (auto const& pt : lr.geom) {
            out->geom_lats_.push_back(pt.lat());
            out->geom_lons_.push_back(pt.lng());
          }
          out->leg_geom_pt_offset_.push_back(pt_off);
          out->leg_geom_pt_count_.push_back(
              static_cast<std::uint32_t>(lr.geom.size()));

          auto const wkb_off =
              static_cast<std::uint64_t>(out->wkb_bytes_.size());
          if (!lr.geom.empty()) {
            append_wkb_linestring(out->wkb_bytes_, lr.geom);
          }
          auto const wkb_sz = static_cast<std::uint32_t>(
              out->wkb_bytes_.size() - wkb_off);
          out->leg_wkb_offset_.push_back(wkb_off);
          out->leg_wkb_size_.push_back(wkb_sz);
        }
      }
    }
    out->build_cstr_ptrs();
    *out_itins = out.release();
    return MR_OK;
  });
}

MR_API mr_status mr_get_itineraries_view(const mr_itineraries* itins,
                                         mr_itineraries_view* out_view) {
  return c_boundary([&]() -> mr_status {
    if (itins == nullptr || out_view == nullptr) {
      return set_error(MR_ERR_INVALID_ARG, "itins and out_view are required");
    }
    std::memset(out_view, 0, sizeof(*out_view));
    out_view->n_itineraries =
        static_cast<std::uint32_t>(itins->itin_pair_idx_.size());
    out_view->itin_pair_idx = itins->itin_pair_idx_.data();
    out_view->itin_option_idx = itins->itin_option_idx_.data();
    out_view->itin_dep_unix_sec = itins->itin_dep_unix_sec_.data();
    out_view->itin_arr_unix_sec = itins->itin_arr_unix_sec_.data();
    out_view->itin_total_sec = itins->itin_total_sec_.data();
    out_view->itin_walk_sec = itins->itin_walk_sec_.data();
    out_view->itin_wait_sec = itins->itin_wait_sec_.data();
    out_view->itin_in_vehicle_sec = itins->itin_in_vehicle_sec_.data();
    out_view->itin_total_dist_m = itins->itin_total_dist_m_.data();
    out_view->itin_n_transfers = itins->itin_n_transfers_.data();
    out_view->itin_leg_offset = itins->itin_leg_offset_.data();
    out_view->itin_leg_count = itins->itin_leg_count_.data();

    out_view->n_legs = static_cast<std::uint32_t>(itins->leg_itin_idx_.size());
    out_view->leg_itin_idx = itins->leg_itin_idx_.data();
    out_view->leg_idx = itins->leg_idx_.data();
    out_view->leg_mode = itins->leg_mode_ptrs_.data();
    out_view->leg_from_stop_id = itins->leg_from_stop_ptrs_.data();
    out_view->leg_to_stop_id = itins->leg_to_stop_ptrs_.data();
    out_view->leg_route_id = itins->leg_route_id_ptrs_.data();
    out_view->leg_route_short_name = itins->leg_route_short_ptrs_.data();
    out_view->leg_trip_id = itins->leg_trip_id_ptrs_.data();
    out_view->leg_dep_unix_sec = itins->leg_dep_unix_sec_.data();
    out_view->leg_arr_unix_sec = itins->leg_arr_unix_sec_.data();
    out_view->leg_duration_sec = itins->leg_duration_sec_.data();
    out_view->leg_wait_sec = itins->leg_wait_sec_.data();
    out_view->leg_distance_m = itins->leg_distance_m_.data();
    out_view->leg_geom_pt_offset = itins->leg_geom_pt_offset_.data();
    out_view->leg_geom_pt_count = itins->leg_geom_pt_count_.data();
    out_view->leg_wkb_offset = itins->leg_wkb_offset_.data();
    out_view->leg_wkb_size = itins->leg_wkb_size_.data();

    out_view->n_geom_pts = static_cast<std::uint64_t>(itins->geom_lats_.size());
    out_view->geom_lats = itins->geom_lats_.data();
    out_view->geom_lons = itins->geom_lons_.data();

    out_view->wkb_total_bytes =
        static_cast<std::uint64_t>(itins->wkb_bytes_.size());
    out_view->wkb_bytes = itins->wkb_bytes_.data();
    return MR_OK;
  });
}

MR_API void mr_free_itineraries(mr_itineraries* itins) { delete itins; }

}  // extern "C"
