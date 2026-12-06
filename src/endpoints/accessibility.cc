#include "motis/endpoints/accessibility.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "boost/json.hpp"

#include "fmt/core.h"

#include "utl/verify.h"

#include "net/bad_request_exception.h"
#include "net/not_found_exception.h"
#include "net/too_many_exception.h"
#include "net/web_server/responses.h"

#include "openapi/date_time.h"

#include "nigiri/routing/limits.h"
#include "nigiri/rt/frun.h"
#include "nigiri/timetable.h"

#include "motis-api/motis-api.h"
#include "motis/accessibility/connectors.h"
#include "motis/accessibility/journeys.h"
#include "motis/accessibility/r5r.h"
#include "motis/accessibility/search.h"
#include "motis/accessibility/stream.h"
#include "motis/config.h"
#include "motis/tag_lookup.h"
#include "motis/timetable/modes_to_clasz_mask.h"

namespace json = boost::json;
namespace n = nigiri;
namespace acc = motis::accessibility;
using http_status = boost::beast::http::status;

namespace motis::accessibility {

// Floored egress walks per stored set (experimental floorWalks rule); an
// entry lives as long as its set.
struct floor_egress_cache {
  std::mutex mutex_;
  std::vector<std::pair<std::weak_ptr<destination_set const>,
                        std::shared_ptr<csr const>>>
      entries_;
};

}  // namespace motis::accessibility

namespace motis::ep {

namespace {

// ------------------------------------------------------------ request body
json::object parse_body(net::route_request const& req) {
  auto ec = boost::system::error_code{};
  auto v = json::parse(req.body(), ec);
  utl::verify<net::bad_request_exception>(
      !ec && v.is_object(), "request body must be a JSON object{}",
      ec ? fmt::format(" ({})", ec.message()) : std::string{});
  return std::move(v.as_object());
}

std::optional<double> number(json::object const& o, std::string_view key) {
  auto const* v = o.if_contains(key);
  if (v == nullptr || v->is_null()) {
    return std::nullopt;
  }
  utl::verify<net::bad_request_exception>(v->is_number(),
                                          "{} must be a number", key);
  return v->to_number<double>();
}

double number(json::object const& o,
              std::string_view key,
              double const def) {
  return number(o, key).value_or(def);
}

std::optional<std::int64_t> integer(json::object const& o,
                                    std::string_view key) {
  auto const x = number(o, key);
  if (!x.has_value()) {
    return std::nullopt;
  }
  utl::verify<net::bad_request_exception>(
      std::isfinite(*x) && std::trunc(*x) == *x && std::abs(*x) < 1e15,
      "{} must be an integer", key);
  return static_cast<std::int64_t>(*x);
}

std::int64_t integer(json::object const& o,
                     std::string_view key,
                     std::int64_t const def) {
  return integer(o, key).value_or(def);
}

bool boolean(json::object const& o, std::string_view key, bool const def) {
  auto const* v = o.if_contains(key);
  if (v == nullptr || v->is_null()) {
    return def;
  }
  utl::verify<net::bad_request_exception>(v->is_bool(), "{} must be a boolean",
                                          key);
  return v->as_bool();
}

std::string string(json::object const& o,
                   std::string_view key,
                   std::string_view const def) {
  auto const* v = o.if_contains(key);
  if (v == nullptr || v->is_null()) {
    return std::string{def};
  }
  utl::verify<net::bad_request_exception>(v->is_string(), "{} must be a string",
                                          key);
  return std::string{v->as_string()};
}

std::vector<double> numbers(json::object const& o, std::string_view key) {
  auto const* v = o.if_contains(key);
  utl::verify<net::bad_request_exception>(
      v != nullptr && v->is_array(), "{} must be an array of numbers", key);
  auto out = std::vector<double>{};
  out.reserve(v->as_array().size());
  for (auto const& x : v->as_array()) {
    utl::verify<net::bad_request_exception>(
        x.is_number(), "{} must be an array of numbers", key);
    out.push_back(x.to_number<double>());
  }
  return out;
}

std::optional<std::vector<int>> integers(json::object const& o,
                                         std::string_view key) {
  auto const* v = o.if_contains(key);
  if (v == nullptr || v->is_null()) {
    return std::nullopt;
  }
  utl::verify<net::bad_request_exception>(
      v->is_array(), "{} must be an array of integers", key);
  auto out = std::vector<int>{};
  for (auto const& x : v->as_array()) {
    utl::verify<net::bad_request_exception>(x.is_number(),
                                            "{} must be an array of integers",
                                            key);
    auto const d = x.to_number<double>();
    utl::verify<net::bad_request_exception>(
        std::isfinite(d) && std::trunc(d) == d && std::abs(d) < 1e9,
        "{} must be an array of integers", key);
    out.push_back(static_cast<int>(d));
  }
  return out;
}

std::vector<geo::latlng> coordinates(json::object const& o,
                                     std::string_view what) {
  auto const lat = numbers(o, "lat");
  auto const lon = numbers(o, "lon");
  utl::verify<net::bad_request_exception>(
      lat.size() == lon.size(), "lat and lon must have the same length");
  utl::verify<net::bad_request_exception>(!lat.empty(), "no {}", what);
  auto out = std::vector<geo::latlng>{};
  out.reserve(lat.size());
  for (auto i = 0U; i != lat.size(); ++i) {
    utl::verify<net::bad_request_exception>(
        std::isfinite(lat[i]) && std::isfinite(lon[i]) && lat[i] >= -90.0 &&
            lat[i] <= 90.0 && lon[i] >= -180.0 && lon[i] <= 180.0,
        "{} {}: invalid coordinate", what, i);
    out.emplace_back(lat[i], lon[i]);
  }
  return out;
}

struct opportunity_data {
  std::vector<std::string> names_;
  std::vector<std::vector<double>> values_;
};

std::string quote(std::string_view);

std::optional<opportunity_data> opportunities(json::object const& o,
                                              std::size_t const n_dests) {
  auto const* v = o.if_contains("opportunities");
  if (v == nullptr || v->is_null()) {
    return std::nullopt;
  }
  utl::verify<net::bad_request_exception>(
      v->is_array(), "opportunities must be an array of {{name, values}}");
  auto out = opportunity_data{};
  auto seen = std::set<std::string>{};
  for (auto const& x : v->as_array()) {
    utl::verify<net::bad_request_exception>(
        x.is_object(), "opportunities must be an array of {{name, values}}");
    auto const name = string(x.as_object(), "name", "");
    utl::verify<net::bad_request_exception>(
        !name.empty() && seen.insert(name).second,
        "opportunity names must be non-empty and unique");
    // Names are column values of the CSV accessibility product, written
    // unquoted as in the offline tool's accessibility.csv.
    utl::verify<net::bad_request_exception>(
        name.find_first_of(",\"\r\n") == std::string::npos,
        "opportunity name {} must not contain a comma, a double quote or a "
        "line break",
        quote(name));
    auto values = numbers(x.as_object(), "values");
    utl::verify<net::bad_request_exception>(
        values.size() == n_dests,
        "opportunity {}: {} values, expected {} destinations", name,
        values.size(), n_dests);
    for (auto& y : values) {
      utl::verify<net::bad_request_exception>(
          std::isfinite(y) && y >= 0.0,
          "opportunity counts must be finite and non-negative");
      y = y == 0.0 ? 0.0 : y;  // no negative zero
    }
    out.names_.push_back(name);
    out.values_.push_back(std::move(values));
  }
  return out;
}

// ------------------------------------------------------------- responses
std::string quote(std::string_view s) {
  return json::serialize(json::value{json::string_view{s.data(), s.size()}});
}

net::reply respond(net::route_request const& req,
                   std::string body,
                   std::string_view const content_type) {
  auto res = net::string_response(req, body, http_status::ok, content_type);
  return res;
}

void set_json(std::string& out, acc::destination_set const& s) {
  fmt::format_to(
      std::back_inserter(out),
      R"({{"id":"{}","n":{},"pedestrianSpeed":{},"maxMatchingDistance":{},)"
      R"("maxPostTransitTime":{},"egressStops":{},"egressConnectors":{},)"
      R"("destinationsWithoutEgress":{},"opportunities":[)",
      s.id_, s.coords_.size(), s.pedestrian_speed_, s.max_matching_distance_,
      s.max_post_transit_seconds_, s.n_egress_stops_, s.egress_.size(),
      s.without_egress_);
  for (auto i = 0U; i != s.opportunity_names_.size(); ++i) {
    out += (i == 0U ? "" : ",") + quote(s.opportunity_names_[i]);
  }
  fmt::format_to(std::back_inserter(out), R"(],"bytes":{},"prepareMs":{:.3f})",
                 s.bytes(), s.prepare_ms_);
}

// Walking connectors of many points; past the request deadline no further
// walking search starts and the request ends with 422.
std::vector<std::vector<acc::point_connector>> connectors_before(
    routing const& r,
    std::span<place_t const> points,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& params,
    acc::clock_t_::time_point const deadline,
    unsigned const max_request_seconds,
    std::string_view const what) {
  try {
    return acc::compute_connectors(r, points, dir, max, max_matching_distance,
                                   params, 1U, deadline);
  } catch (acc::deadline_exceeded const& e) {
    throw net::too_many_exception{fmt::format(
        "the request ran longer than {} s while computing {} ({} of {} "
        "points done); send fewer points per request "
        "(accessibility.max_request_seconds in config.yml)",
        max_request_seconds, what, e.done_, e.total_)};
  }
}

// The same with the exact walk seconds (experimental floorWalks rule).
std::vector<std::vector<acc::point_connector_seconds>> connector_seconds_before(
    routing const& r,
    std::span<place_t const> points,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& params,
    acc::clock_t_::time_point const deadline,
    unsigned const max_request_seconds,
    std::string_view const what) {
  try {
    return acc::compute_connector_seconds(r, points, dir, max,
                                          max_matching_distance, params, 1U,
                                          deadline);
  } catch (acc::deadline_exceeded const& e) {
    throw net::too_many_exception{fmt::format(
        "the request ran longer than {} s while computing {} ({} of {} "
        "points done); send fewer points per request "
        "(accessibility.max_request_seconds in config.yml)",
        max_request_seconds, what, e.done_, e.total_)};
  }
}

// Experimental rules of a request (off by default; tools/accessibility/
// README.md, "Experimental rules"):
//   boardSlack60  a vehicle is boardable only if it departs more than 60 s
//                 after the ready time (in whole minutes: at least 2 minutes
//                 after it), at every boarding
//   floorWalks    access, egress and direct walks cost floor(osr seconds / 60)
//                 minutes instead of the rounded-up minutes (which walks
//                 exist does not change)
struct experimental_rules {
  bool any() const { return board_slack_ || floor_walks_; }
  bool board_slack_{false};
  bool floor_walks_{false};
};

experimental_rules parse_rules(json::object const& o) {
  auto r = experimental_rules{};
  auto const* v = o.if_contains("experimentalRules");
  if (v == nullptr || v->is_null()) {
    return r;
  }
  utl::verify<net::bad_request_exception>(
      v->is_array(), "experimentalRules must be an array of strings");
  for (auto const& x : v->as_array()) {
    utl::verify<net::bad_request_exception>(
        x.is_string(), "experimentalRules must be an array of strings");
    auto const name = std::string_view{x.as_string()};
    if (name == "boardSlack60") {
      r.board_slack_ = true;
    } else if (name == "floorWalks") {
      r.floor_walks_ = true;
    } else {
      throw net::bad_request_exception{fmt::format(
          "unknown experimental rule {} (known: boardSlack60, floorWalks)",
          name)};
    }
  }
  return r;
}

std::vector<std::vector<acc::point_connector>> floored(
    std::vector<std::vector<acc::point_connector_seconds>> const& in) {
  auto out = std::vector<std::vector<acc::point_connector>>(in.size());
  for (auto i = 0U; i != in.size(); ++i) {
    out[i].reserve(in[i].size());
    for (auto const& c : in[i]) {
      out[i].push_back({c.stop_, acc::floor_walk_minutes(c.seconds_)});
    }
  }
  return out;
}

// At most `max` accessibility requests at a time.
struct slot {
  slot(std::atomic_uint& c, unsigned const max) : c_{c} {
    ok_ = c_.fetch_add(1U) < max;
    if (!ok_) {
      c_.fetch_sub(1U);
    }
  }
  ~slot() {
    if (ok_) {
      c_.fetch_sub(1U);
    }
  }
  slot(slot const&) = delete;
  slot& operator=(slot const&) = delete;
  std::atomic_uint& c_;
  bool ok_;
};

net::reply overloaded(net::route_request const& req, unsigned const max) {
  auto res = net::string_response(
      req,
      fmt::format(R"({{"error":"too many concurrent accessibility requests )"
                  R"((limit {}); retry later"}})",
                  max),
      http_status::too_many_requests);
  res.set(boost::beast::http::field::retry_after, "1");
  return res;
}

osr_parameters walk_params(float const speed) {
  auto p = osr_parameters{};
  p.pedestrian_speed_ = speed;
  return p;
}

// ------------------------------------------------------------- journeys
// One JSON object per journey: legs with timetable locations (index and
// MOTIS id), unix minutes and, for rides, the MOTIS trip id (usable with the
// trip endpoint) and the route's short name.
struct json_journey_sink {
  void begin() {
    out_ += first_ ? "" : ",";
    first_ = false;
  }

  std::string stop(std::uint32_t const l) const {
    return fmt::format(R"({{"index":{},"id":{},"name":{}}})", l,
                       quote(tags_.id(tt_, n::location_idx_t{l})),
                       quote(tt_.get_default_translation(
                           tt_.locations_.names_[n::location_idx_t{l}])));
  }

  void direct(std::uint32_t const o,
              std::uint32_t const d,
              std::int64_t const dep,
              unsigned const minutes,
              unsigned) {
    begin();
    fmt::format_to(
        std::back_inserter(out_),
        R"({{"origin":{},"destination":{},"departure":{},"travelTime":{},)"
        R"("transfers":null,"legs":[{{"type":"direct","minutes":{}}}]}})",
        o, d, dep, minutes, minutes);
  }

  void transit(acc::journey_ctx const& jc,
               std::uint32_t const o,
               std::uint32_t const d,
               std::int64_t const dep,
               unsigned const minutes,
               unsigned const transfers,
               std::uint32_t const s,
               std::int64_t const egress) {
    begin();
    auto const to_unix = [&](n::delta_t const t) {
      return dep + (static_cast<std::int64_t>(t) -
                    static_cast<std::int64_t>(jc.start_));
    };
    fmt::format_to(
        std::back_inserter(out_),
        R"({{"origin":{},"destination":{},"departure":{},"travelTime":{},)"
        R"("transfers":{},"legs":[)",
        o, d, dep, minutes, transfers);
    auto const& labels = jc.labels_;
    for (auto i = jc.chain_.size(); i-- != 0U;) {
      auto const& x = labels[jc.chain_[i]];
      auto const since = [&]() {
        return static_cast<int>(x.time_) -
               static_cast<int>(labels[x.parent_].time_);
      };
      switch (x.kind_) {
        case acc::jlabel::kAccess:
          fmt::format_to(
              std::back_inserter(out_),
              R"({{"type":"access","to":{},"arrival":{},"minutes":{}}},)",
              stop(x.loc_), to_unix(x.time_),
              static_cast<int>(x.time_) - static_cast<int>(jc.start_));
          break;
        case acc::jlabel::kRide: {
          auto const t = n::transport{n::transport_idx_t{x.a_},
                                      n::day_idx_t{x.day_}};
          auto const route = tt_.transport_route_[t.t_idx_];
          auto const fr = n::rt::frun{
              tt_, nullptr,
              n::rt::run{.t_ = t,
                         .stop_range_ = {
                             n::stop_idx_t{0U},
                             static_cast<n::stop_idx_t>(
                                 tt_.route_location_seq_[route].size())}}};
          auto const board = n::rt::run_stop{&fr, x.board_};
          auto const from =
              to_idx(n::stop{tt_.route_location_seq_[route][x.board_]}
                         .location_idx());
          fmt::format_to(
              std::back_inserter(out_),
              R"({{"type":"ride","from":{},"to":{},"departure":{},)"
              R"("arrival":{},"tripId":{},"route":{},"transport":{},)"
              R"("day":{},"boardStopIndex":{},"alightStopIndex":{}}},)",
              stop(from), stop(x.loc_),
              tt_.event_time(t, x.board_, n::event_type::kDep)
                  .time_since_epoch()
                  .count(),
              to_unix(x.time_), quote(tags_.id(tt_, board, n::event_type::kDep)),
              quote(board.display_name(n::event_type::kDep, lang_)), x.a_,
              x.day_, x.board_, x.alight_);
          break;
        }
        case acc::jlabel::kTransfer:
          fmt::format_to(std::back_inserter(out_),
                         R"({{"type":"transfer","at":{},"minutes":{}}},)",
                         stop(x.loc_), since());
          break;
        case acc::jlabel::kFootpath:
          fmt::format_to(
              std::back_inserter(out_),
              R"({{"type":"footpath","from":{},"to":{},"minutes":{}}},)",
              stop(x.a_), stop(x.loc_), since());
          break;
        default: break;
      }
    }
    fmt::format_to(std::back_inserter(out_),
                   R"({{"type":"egress","from":{},"minutes":{}}}]}})", stop(s),
                   egress);
  }

  n::timetable const& tt_;
  tag_lookup const& tags_;
  std::string& out_;
  bool first_{true};
  n::lang_t lang_{};
};

template <typename T>
void put_bytes(std::string& out, T const* data, std::size_t const n) {
  out.append(reinterpret_cast<char const*>(data), n * sizeof(T));
}

template <typename T>
void put_value(std::string& out, T const& v) {
  put_bytes(out, &v, 1U);
}

}  // namespace

accessibility_ep::accessibility_ep(config const& c,
                                   routing r,
                                   tag_lookup const* tags)
    : config_{c},
      routing_{std::move(r)},
      tags_{tags},
      store_{std::make_shared<acc::destination_store>(
          c.get_accessibility().max_destination_sets_,
          c.get_accessibility().max_stored_destinations_)},
      in_flight_{std::make_shared<std::atomic_uint>(0U)},
      max_concurrent_{c.get_accessibility().max_concurrent_ != 0U
                          ? c.get_accessibility().max_concurrent_
                          : std::max(1U, c.n_threads() - 1U)},
      floor_egress_{std::make_shared<acc::floor_egress_cache>()} {}

// ------------------------------------------------------------- prepare
net::reply accessibility_ep::prepare(net::route_request const& req) const {
  auto const s = slot{*in_flight_, max_concurrent_};
  if (!s.ok_) {
    return overloaded(req, max_concurrent_);
  }
  auto const t0 = acc::clock_t_::now();
  auto const& tt = *routing_.tt_;
  auto const lim = config_.get_accessibility();
  auto const limits = config_.get_limits();
  auto const body = parse_body(req);

  auto set = std::make_shared<acc::destination_set>();
  set->coords_ = coordinates(body, "destination");
  utl::verify<net::too_many_exception>(
      set->coords_.size() <= lim.max_destinations_ &&
          set->coords_.size() <= lim.max_stored_destinations_,
      "{} destinations exceed the limit of {} (accessibility.max_destinations "
      "/ max_stored_destinations in config.yml)",
      set->coords_.size(),
      std::min(lim.max_destinations_, lim.max_stored_destinations_));
  auto const speed = number(body, "pedestrianSpeed", osr_parameters::kFootSpeed);
  utl::verify<net::bad_request_exception>(
      std::isfinite(speed) && speed > 0.0 && speed <= 10.0,
      "pedestrianSpeed must be in (0, 10] m/s");
  set->pedestrian_speed_ = static_cast<float>(speed);
  auto const matching = number(body, "maxMatchingDistance", 25.0);
  utl::verify<net::bad_request_exception>(
      std::isfinite(matching) && matching >= 0.0,
      "maxMatchingDistance must be non-negative");
  set->max_matching_distance_ =
      std::min(matching, limits.max_max_matching_distance_);
  auto const post = integer(body, "maxPostTransitTime", 900);
  utl::verify<net::bad_request_exception>(
      post >= 0, "maxPostTransitTime must be non-negative");
  set->max_post_transit_seconds_ = std::min(
      post, static_cast<std::int64_t>(
                limits.street_routing_max_prepost_transit_seconds_));
  if (auto opp = opportunities(body, set->coords_.size()); opp.has_value()) {
    set->opportunity_names_ = std::move(opp->names_);
    set->opportunities_ = std::move(opp->values_);
  }
  // The timetable and street graph are fixed for the server's lifetime; their
  // sizes make ids from different data unlikely to coincide.
  auto const salt = (static_cast<std::uint64_t>(tt.n_locations()) << 32U) ^
                    static_cast<std::uint64_t>(tt.n_routes()) ^
                    (static_cast<std::uint64_t>(routing_.w_->n_ways()) << 16U);
  set->hash_ = acc::content_hash(*set, salt);
  set->id_ = fmt::format("{:016x}", set->hash_);

  auto out = std::string{};
  if (auto const stored = store_->get(set->id_);
      stored != nullptr && stored->same_content(*set)) {
    set_json(out, *stored);
    out += R"(,"reused":true})";
    return respond(req, std::move(out), "application/json");
  }

  auto places = std::vector<place_t>{};
  places.reserve(set->coords_.size());
  for (auto const& c : set->coords_) {
    places.emplace_back(osr::location{c, osr::kNoLevel});
  }
  // Stops with 422 before anything is stored if the deadline passes.
  auto const conn = connectors_before(
      routing_, places, osr::direction::kBackward,
      std::chrono::seconds{set->max_post_transit_seconds_},
      set->max_matching_distance_, walk_params(set->pedestrian_speed_),
      t0 + std::chrono::seconds{lim.max_request_seconds_},
      lim.max_request_seconds_, "egress walks of the destination set");
  // Points in order, per point locations ascending: the order a connector
  // file of `motis-accessibility connectors` has.
  auto list = std::vector<acc::connector>{};
  for (auto i = 0U; i != conn.size(); ++i) {
    set->without_egress_ += conn[i].empty() ? 1U : 0U;
    for (auto const& c : conn[i]) {
      utl::verify(c.minutes_ <= acc::kMaxConnectorMinutes,
                  "egress walk of {} minutes", c.minutes_);
      list.push_back({i, c.stop_, static_cast<std::uint16_t>(c.minutes_)});
    }
  }
  set->egress_ = acc::csr::build(list, tt.n_locations(), true);
  set->egress_.sort_by_minutes();
  for (auto l = 0U; l != tt.n_locations(); ++l) {
    set->n_egress_stops_ +=
        set->egress_.begin_[l] != set->egress_.begin_[l + 1U] ? 1U : 0U;
  }
  set->prepare_ms_ = std::chrono::duration<double, std::milli>(
                         acc::clock_t_::now() - t0)
                         .count();
  auto const [stored, reused] = store_->put(std::move(set));
  set_json(out, *stored);
  fmt::format_to(std::back_inserter(out), R"(,"reused":{}}})", reused);
  return respond(req, std::move(out), "application/json");
}

// ------------------------------------------------------------- list
net::reply accessibility_ep::list(net::route_request const& req) const {
  auto const l = store_->list();
  auto out = std::string{R"({"sets":[)"};
  for (auto i = 0U; i != l.sets_.size(); ++i) {
    out += i == 0U ? "" : ",";
    set_json(out, *l.sets_[i]);
    out += "}";
  }
  fmt::format_to(std::back_inserter(out),
                 R"(],"maxSets":{},"maxStoredDestinations":{},)"
                 R"("storedDestinations":{},"maxConcurrent":{},"inFlight":{}}})",
                 store_->max_sets_, store_->max_destinations_,
                 l.stored_destinations_, max_concurrent_, in_flight_->load());
  return respond(req, std::move(out), "application/json");
}

// ------------------------------------------------------------- compute
namespace {

enum class product { kMatrix, kPercentiles, kAccessibility, kJourneys };

template <typename T>
acc::search_worker<T>& thread_worker() {
  thread_local auto w = acc::search_worker<T>{};
  return w;
}

// The egress walks of a stored set under the floorWalks rule: the set's own
// walking settings and rows (the stock admission), each walk costing
// floor(osr seconds / 60). Computed on first use and kept while the set lives.
std::shared_ptr<acc::csr const> floor_egress(
    acc::floor_egress_cache& cache,
    routing const& r,
    std::shared_ptr<acc::destination_set const> const& set,
    n::timetable const& tt,
    acc::clock_t_::time_point const deadline,
    unsigned const max_request_seconds) {
  auto const find = [&]() -> std::shared_ptr<acc::csr const> {
    std::erase_if(cache.entries_,
                  [](auto const& e) { return e.first.expired(); });
    for (auto const& [s, c] : cache.entries_) {
      if (s.lock() == set) {
        return c;
      }
    }
    return nullptr;
  };
  {
    auto const lock = std::lock_guard{cache.mutex_};
    if (auto c = find(); c != nullptr) {
      return c;
    }
  }
  auto places = std::vector<place_t>{};
  places.reserve(set->coords_.size());
  for (auto const& c : set->coords_) {
    places.emplace_back(osr::location{c, osr::kNoLevel});
  }
  auto const conn = connector_seconds_before(
      r, places, osr::direction::kBackward,
      std::chrono::seconds{set->max_post_transit_seconds_},
      set->max_matching_distance_, walk_params(set->pedestrian_speed_),
      deadline, max_request_seconds,
      "the floored egress walks of the destination set");
  auto list = std::vector<acc::connector>{};
  for (auto i = 0U; i != conn.size(); ++i) {
    for (auto const& c : conn[i]) {
      auto const m = acc::floor_walk_minutes(c.seconds_);
      utl::verify(m <= acc::kMaxConnectorMinutes, "egress walk of {} minutes",
                  m);
      list.push_back({i, c.stop_, static_cast<std::uint16_t>(m)});
    }
  }
  auto e = acc::csr::build(list, tt.n_locations(), true);
  e.sort_by_minutes();
  utl::verify(e.size() == set->egress_.size(),
              "floored egress walks: {} rows, the stored set has {}", e.size(),
              set->egress_.size());
  auto const out = std::make_shared<acc::csr const>(std::move(e));
  auto const lock = std::lock_guard{cache.mutex_};
  if (auto c = find(); c != nullptr) {
    return c;  // computed by a concurrent request
  }
  cache.entries_.emplace_back(set, out);
  return out;
}

}  // namespace

net::reply accessibility_ep::compute(net::route_request const& req) const {
  auto const s = slot{*in_flight_, max_concurrent_};
  if (!s.ok_) {
    return overloaded(req, max_concurrent_);
  }
  auto const& tt = *routing_.tt_;
  auto const lim = config_.get_accessibility();
  auto const limits = config_.get_limits();
  auto const deadline =
      acc::clock_t_::now() + std::chrono::seconds{lim.max_request_seconds_};
  auto const body = parse_body(req);

  // --- destination set
  auto const set_id = string(body, "destinationSet", "");
  utl::verify<net::bad_request_exception>(!set_id.empty(),
                                          "destinationSet is required");
  auto const set = store_->get(set_id);
  utl::verify<net::not_found_exception>(
      set != nullptr,
      "unknown destination set {} (evicted or never prepared on this server; "
      "prepare it again)",
      set_id);
  auto const n_dests = static_cast<std::uint32_t>(set->coords_.size());

  // --- product and format
  auto const product_str = string(body, "product", "matrix");
  auto const prod =
      product_str == "matrix"          ? product::kMatrix
      : product_str == "percentiles"   ? product::kPercentiles
      : product_str == "accessibility" ? product::kAccessibility
      : product_str == "journeys"
          ? product::kJourneys
          : throw net::bad_request_exception{
                "product must be matrix, percentiles, accessibility or "
                "journeys"};
  auto const format = string(body, "format", "json");
  utl::verify<net::bad_request_exception>(
      format == "json" ||
          (format == "binary" &&
           (prod == product::kMatrix || prod == product::kPercentiles || prod == product::kJourneys)) ||
          (format == "csv" &&
           (prod == product::kJourneys || prod == product::kAccessibility)),
      "format {} is not available for product {} (json: all; binary: matrix, "
      "percentiles, journeys; csv: accessibility, journeys)",
      format, product_str);

  // --- origins
  auto const origins = coordinates(body, "origin");
  utl::verify<net::too_many_exception>(
      origins.size() <= lim.max_origins_,
      "{} origins exceed the limit of {} per request "
      "(accessibility.max_origins in config.yml)",
      origins.size(), lim.max_origins_);
  auto const n_origins = static_cast<std::uint32_t>(origins.size());

  // --- departures
  auto const time_str = string(body, "time", "");
  utl::verify<net::bad_request_exception>(!time_str.empty(),
                                          "time is required");
  auto time = openapi::date_time_t{};
  try {
    openapi::parse(time_str, time);
  } catch (std::exception const& e) {
    throw net::bad_request_exception{
        fmt::format("time: {} ({})", time_str, e.what())};
  }
  auto const dep_start = static_cast<std::int64_t>(
      std::chrono::floor<std::chrono::minutes>(*time).time_since_epoch().count());
  auto const dep_count = integer(body, "departures", 1);
  utl::verify<net::bad_request_exception>(dep_count >= 1,
                                          "departures must be at least 1");
  utl::verify<net::too_many_exception>(
      dep_count <= lim.max_departures_,
      "{} departures exceed the limit of {} (accessibility.max_departures in "
      "config.yml)",
      dep_count, lim.max_departures_);
  auto const dep_step = integer(body, "departureStep", 1);
  utl::verify<net::bad_request_exception>(
      dep_step >= 1 && dep_step <= 1440, "departureStep must be in [1, 1440]");
  {
    auto const ext = tt.external_interval();
    auto const at = [](std::int64_t const m) {
      return n::unixtime_t{n::i32_minutes{static_cast<std::int32_t>(m)}};
    };
    utl::verify<net::bad_request_exception>(
        ext.contains(at(dep_start)) &&
            ext.contains(at(dep_start + (dep_count - 1) * dep_step)),
        "departures outside the loaded timetable interval");
  }
  auto const range = boolean(body, "range", false);
  auto const window_base = acc::day_base(tt, dep_start);
  if (range) {
    for (auto i = 0; i != dep_count; ++i) {
      utl::verify<net::bad_request_exception>(
          acc::day_base(tt, dep_start + i * dep_step) == window_base,
          "range: departure {} has another Nigiri day base than the first "
          "(windows must not cross 12:00 UTC); end the window before it",
          i);
    }
  }

  // --- search limits
  auto const max_travel_limit = static_cast<std::int64_t>(
      std::min(acc::kMaxCap, limits.onetoall_max_travel_minutes_));
  auto const max_travel = integer(body, "maxTravelTime", 60);
  utl::verify<net::bad_request_exception>(max_travel >= 0,
                                          "maxTravelTime must be non-negative");
  utl::verify<net::too_many_exception>(
      max_travel <= max_travel_limit,
      "maxTravelTime {} exceeds the limit of {} minutes "
      "(onetoall_max_travel_minutes in config.yml, at most 1440)",
      max_travel, max_travel_limit);
  auto const max_transfers =
      integer(body, "maxTransfers", n::routing::kMaxTransfers);
  utl::verify<net::bad_request_exception>(
      max_transfers >= 0 && max_transfers <= n::routing::kMaxTransfers,
      "maxTransfers must be in [0, {}]", n::routing::kMaxTransfers);
  auto const max_prepost = static_cast<std::int64_t>(
      limits.street_routing_max_prepost_transit_seconds_);
  auto const pre = integer(body, "maxPreTransitTime", 900);
  utl::verify<net::bad_request_exception>(
      pre >= 0, "maxPreTransitTime must be non-negative");
  auto const max_pre = std::min(pre, max_prepost);
  auto const direct_s = integer(body, "maxDirectTime").value_or(max_pre);
  utl::verify<net::bad_request_exception>(
      direct_s >= 0, "maxDirectTime must be non-negative");
  auto const max_direct = std::min(
      direct_s,
      static_cast<std::int64_t>(limits.street_routing_max_direct_seconds_));
  auto const egress_rounds = string(body, "egressRounds", "transit");
  utl::verify<net::bad_request_exception>(
      egress_rounds == "transit" || egress_rounds == "all",
      "egressRounds must be transit or all");
  auto const rules = parse_rules(body);

  // --- product options
  auto const journeys = prod == product::kJourneys;
  auto const journey_tree = string(body, "journeyTree", "native");
  utl::verify<net::bad_request_exception>(
      journey_tree == "scan" || journey_tree == "native",
      "journeyTree must be scan or native");
  auto const with_transfers =
      journeys || (prod == product::kMatrix && boolean(body, "withTransfers",
                                                       false));
  auto const with_via =
      journeys || (prod == product::kMatrix && boolean(body, "withEgressStop",
                                                       false));
  utl::verify<net::bad_request_exception>(
      !(journeys && rules.board_slack_),
      "the experimental rule boardSlack60 is not available for journeys");
  if (journeys) {
    // The journey rebuild reads the round times of the reused search, which a
    // Nigiri one_to_all with a caller-owned state does not expose here.
    utl::verify(!acc::kHasReusableOneToAll<n::timetable>,
                "journeys are not available with this Nigiri build");
    utl::verify<net::bad_request_exception>(
        dep_count == 1 && !range && egress_rounds == "transit",
        "journeys need one departure, no range and egressRounds transit");
    utl::verify<net::too_many_exception>(
        static_cast<std::uint64_t>(n_origins) * n_dests <= lim.max_journeys_,
        "{} origin-destination pairs exceed the limit of {} "
        "(accessibility.max_journeys in config.yml)",
        static_cast<std::uint64_t>(n_origins) * n_dests, lim.max_journeys_);
  }
  auto const cells = static_cast<std::uint64_t>(n_origins) * n_dests *
                     static_cast<std::uint64_t>(dep_count);
  utl::verify<net::too_many_exception>(
      cells <= lim.max_matrix_cells_,
      "{} origins x destinations x departures exceed the limit of {} "
      "(accessibility.max_matrix_cells in config.yml)",
      cells, lim.max_matrix_cells_);
  auto reducer = std::optional<acc::r5r_reducer>{};
  if (prod == product::kPercentiles || prod == product::kAccessibility) {
    auto percentiles = integers(body, "percentiles").value_or(std::vector{50});
    utl::verify<net::bad_request_exception>(!percentiles.empty(),
                                            "percentiles must not be empty");
    auto cutoffs = std::vector<int>{};
    auto decay = std::string{"step"};
    auto opp = opportunity_data{};
    try {
      acc::check_strictly_increasing(percentiles, 1, 100, "percentiles");
      if (prod == product::kAccessibility) {
        cutoffs = integers(body, "cutoffs").value_or(std::vector<int>{});
        utl::verify<net::bad_request_exception>(
            !cutoffs.empty(), "accessibility needs a non-empty cutoffs list");
        acc::check_strictly_increasing(cutoffs, 1, 240, "cutoffs");
        decay = string(body, "decay", "step");
        if (auto o = opportunities(body, n_dests); o.has_value()) {
          opp = std::move(*o);
        } else {
          opp.names_ = set->opportunity_names_;
          opp.values_ = set->opportunities_;
        }
        utl::verify<net::bad_request_exception>(
            !opp.names_.empty(),
            "accessibility needs opportunities (in the request or the "
            "destination set)");
      }
      reducer.emplace(n_dests, static_cast<std::uint32_t>(dep_count),
                      std::move(percentiles), std::move(cutoffs), decay,
                      std::move(opp.values_), std::move(opp.names_));
    } catch (net::bad_request_exception const&) {
      throw;
    } catch (std::exception const& e) {
      throw net::bad_request_exception{e.what()};
    }
  }

  // --- access and direct walks of the origins (the set's walking settings)
  auto const params = walk_params(set->pedestrian_speed_);
  auto origin_places = std::vector<place_t>{};
  origin_places.reserve(origins.size());
  for (auto const& c : origins) {
    origin_places.emplace_back(osr::location{c, osr::kNoLevel});
  }
  auto const access =
      rules.floor_walks_
          ? floored(connector_seconds_before(
                routing_, origin_places, osr::direction::kForward,
                std::chrono::seconds{max_pre}, set->max_matching_distance_,
                params, deadline, lim.max_request_seconds_,
                "access walks of the origins"))
          : connectors_before(routing_, origin_places,
                              osr::direction::kForward,
                              std::chrono::seconds{max_pre},
                              set->max_matching_distance_, params, deadline,
                              lim.max_request_seconds_,
                              "access walks of the origins");
  auto const floor_egress_csr =
      rules.floor_walks_
          ? floor_egress(*floor_egress_, routing_, set, tt, deadline,
                         lim.max_request_seconds_)
          : nullptr;
  auto const& egress = rules.floor_walks_ ? *floor_egress_csr : set->egress_;
  // A direct walk of at most max_direct seconds cannot cover more than
  // speed * max_direct meters between the matched points; each point lies
  // within the matching distance of its match.
  auto const radius = static_cast<double>(max_direct) * set->pedestrian_speed_ +
                      2.0 * set->max_matching_distance_ + 1.0;

  auto const settings = acc::search_settings{
      .dep_start_ = dep_start,
      .dep_count_ = static_cast<std::uint32_t>(dep_count),
      .dep_step_ = dep_step,
      .max_travel_ = static_cast<std::uint16_t>(max_travel),
      .max_transfers_ = static_cast<std::uint8_t>(max_transfers),
      .target_stops_ = false,
      .egress_round0_ = egress_rounds == "all",
      .reuse_state_ = true,
      .range_ = range,
      .journeys_ = journeys,
      .native_preds_ = journeys && journey_tree == "native",
      .window_base_ = window_base,
      .clasz_mask_ = to_clasz_mask(std::vector{api::ModeEnum::TRANSIT})};

  auto out = std::string{};
  auto const binary = format == "binary";
  auto const csv = format == "csv";
  auto const tt16 = max_travel > 253;
  auto jstats = acc::journey_stats{};

  // --- response head
  if (binary && prod == product::kMatrix) {
    auto h = acc::stream_header{};
    h.n_origins_total_ = n_origins;
    h.n_dests_ = n_dests;
    h.n_departures_ = static_cast<std::uint32_t>(dep_count);
    h.origin_from_ = 0U;
    h.origin_to_ = n_origins;
    h.max_travel_minutes_ = static_cast<std::uint16_t>(max_travel);
    h.flags_ = static_cast<std::uint8_t>(
        (with_transfers ? 1U : 0U) | (with_via ? 2U : 0U) | (tt16 ? 4U : 0U));
    h.target_ = 0U;
    out.reserve(sizeof(h) + 8U * static_cast<std::size_t>(dep_count) +
                static_cast<std::size_t>(n_origins) *
                    (4U + cells / std::max(1U, n_origins) *
                              ((tt16 ? 2U : 1U) + (with_transfers ? 1U : 0U) +
                               (with_via ? 4U : 0U))));
    put_value(out, h);
    for (auto i = 0; i != dep_count; ++i) {
      put_value(out, static_cast<std::int64_t>(dep_start + i * dep_step));
    }
  } else if (binary && prod == product::kPercentiles) {
    out.append("VRR5TTM1", 8U);
    auto const hdr = std::array<std::uint32_t, 4>{
        1U, n_dests, static_cast<std::uint32_t>(reducer->n_percentiles()),
        static_cast<std::uint32_t>(dep_count)};
    put_bytes(out, hdr.data(), hdr.size());
    for (auto const pc : reducer->percentiles_) {
      put_value(out, static_cast<double>(pc));
    }
  } else if (csv && prod == product::kAccessibility) {
    out += "origin,opportunity,percentile,cutoff,accessibility\n";
  } else if (binary && prod == product::kJourneys) {
    out = acc::journey_file_header();
  } else if (csv && prod == product::kJourneys) {
    out += "origin,dest,dep_unix_minutes,minutes,transfers,legs\n";
  } else if (!binary && !csv) {
    fmt::format_to(std::back_inserter(out),
                   R"({{"destinationSet":"{}","product":"{}","nOrigins":{},)"
                   R"("nDestinations":{},"maxTravelTime":{},)",
                   set->id_, product_str, n_origins, n_dests, max_travel);
    if (rules.any()) {
      fmt::format_to(std::back_inserter(out), R"("experimentalRules":[{}],)",
                     rules.board_slack_ && rules.floor_walks_
                         ? R"("boardSlack60","floorWalks")"
                     : rules.board_slack_ ? R"("boardSlack60")"
                                          : R"("floorWalks")");
    }
    out += R"("departures":[)";
    for (auto i = 0; i != dep_count; ++i) {
      fmt::format_to(std::back_inserter(out), "{}{}", i == 0 ? "" : ",",
                     dep_start + i * dep_step);
    }
    out += "]";
    if (prod == product::kPercentiles || prod == product::kAccessibility) {
      out += R"(,"percentiles":[)";
      for (auto i = 0U; i != reducer->percentiles_.size(); ++i) {
        fmt::format_to(std::back_inserter(out), "{}{}", i == 0U ? "" : ",",
                       reducer->percentiles_[i]);
      }
      out += "]";
    }
    out += prod == product::kJourneys ? R"(,"journeys":[)" : R"(,"rows":[)";
  }

  // --- per origin
  // The boardSlack60 rule runs the search compiled in its own translation
  // unit (acc::route_origin_board_slack); the stock instantiation is the same
  // as without the rule.
  auto const run = [&](auto const type_tag, auto const board_slack_tag) {
    using T = std::decay_t<decltype(type_tag)>;
    constexpr auto kBoardSlack = decltype(board_slack_tag)::value;
    constexpr auto kUnreachableT = acc::search_worker<T>::kUnreachableT;
    auto& w = thread_worker<T>();
    w.resize(static_cast<std::size_t>(dep_count), n_dests, with_transfers,
             with_via);
    w.jc_.st_ = acc::journey_stats{};
    auto tm = acc::search_timers{};
    [[maybe_unused]] auto no_stats = std::false_type{};  // stats-free loop
    auto starts = std::vector<n::routing::offset>{};
    auto direct_dest = std::vector<std::uint32_t>{};
    auto direct_min = std::vector<std::uint16_t>{};
    auto ttm = std::vector<std::uint16_t>{};
    auto accv = std::vector<double>{};
    auto file_sink = acc::file_journey_sink{.tt_ = tt, .out_ = out, .binary_ = binary};
    auto json_sink = json_journey_sink{.tt_ = tt, .tags_ = *tags_, .out_ = out};
    auto first_row = true;
    auto const row_sep = [&]() {
      out += first_row ? "" : ",";
      first_row = false;
    };
    for (auto o = 0U; o != n_origins; ++o) {
      utl::verify<net::too_many_exception>(
          acc::clock_t_::now() < deadline,
          "the request ran longer than {} s and stopped after {} of {} "
          "origins; send fewer origins or departures per request "
          "(accessibility.max_request_seconds in config.yml)",
          lim.max_request_seconds_, o, n_origins);
      starts.clear();
      for (auto const& c : access[o]) {
        starts.emplace_back(
            n::location_idx_t{c.stop_},
            n::duration_t{static_cast<n::duration_t::rep>(c.minutes_)}, 0U);
      }
      direct_dest.clear();
      direct_min.clear();
      if (max_direct > 0 && rules.floor_walks_) {
        for (auto const& [d, sec] : acc::compute_direct_seconds(
                 routing_, origins[o], set->coords_,
                 static_cast<double>(max_direct), radius,
                 set->max_matching_distance_, params)) {
          direct_dest.push_back(d);
          direct_min.push_back(
              static_cast<std::uint16_t>(acc::floor_walk_minutes(sec)));
        }
      } else if (max_direct > 0) {
        for (auto const& [d, m] : acc::compute_direct(
                 routing_, origins[o], set->coords_,
                 static_cast<double>(max_direct), radius,
                 set->max_matching_distance_, params)) {
          direct_dest.push_back(d);
          direct_min.push_back(m);
        }
      }
      if constexpr (kBoardSlack) {
        acc::route_origin_board_slack(tt, settings, starts, direct_dest,
                                      direct_min, egress, n_dests, w, tm);
      } else {
        acc::route_origin<false>(tt, settings, starts, direct_dest, direct_min,
                                 egress, n_dests, set->n_egress_stops_, w, tm,
                                 no_stats);
      }
      auto const* const tt_buf = w.tt_buf_.data();
      switch (prod) {
        case product::kMatrix:
          if (binary) {
            put_value(out, o);
            put_bytes(out, tt_buf, w.tt_buf_.size());
            put_bytes(out, w.tr_buf_.data(), w.tr_buf_.size());
            put_bytes(out, w.via_buf_.data(), w.via_buf_.size());
          } else {
            for (auto di = 0; di != dep_count; ++di) {
              auto const off = static_cast<std::size_t>(di) * n_dests;
              row_sep();
              fmt::format_to(std::back_inserter(out),
                             R"({{"origin":{},"departure":{},"travelTime":[)",
                             o, dep_start + di * dep_step);
              for (auto d = 0U; d != n_dests; ++d) {
                auto const v = tt_buf[off + d];
                out += d == 0U ? "" : ",";
                if (v == kUnreachableT) {
                  out += "null";
                } else {
                  fmt::format_to(std::back_inserter(out), "{}",
                                 static_cast<unsigned>(v));
                }
              }
              out += "]";
              if (with_transfers) {
                out += R"(,"transfers":[)";
                for (auto d = 0U; d != n_dests; ++d) {
                  auto const v = w.tr_buf_[off + d];
                  out += d == 0U ? "" : ",";
                  if (v == acc::kUnreachable) {
                    out += "null";
                  } else {
                    fmt::format_to(std::back_inserter(out), "{}",
                                   static_cast<unsigned>(v));
                  }
                }
                out += "]";
              }
              if (with_via) {
                out += R"(,"egressStop":[)";
                for (auto d = 0U; d != n_dests; ++d) {
                  auto const v = w.via_buf_[off + d];
                  out += d == 0U ? "" : ",";
                  if (v == acc::kNoStop) {
                    out += "null";
                  } else {
                    fmt::format_to(std::back_inserter(out), "{}", v);
                  }
                }
                out += "]";
              }
              out += "}";
            }
          }
          break;
        case product::kPercentiles:
          reducer->reduce(tt_buf, kUnreachableT, ttm, accv);
          if (binary) {
            put_value(out, o);
            put_bytes(out, ttm.data(), ttm.size());
          } else {
            row_sep();
            fmt::format_to(std::back_inserter(out),
                           R"({{"origin":{},"travelTime":[)", o);
            auto const n_p = reducer->n_percentiles();
            for (auto d = 0U; d != n_dests; ++d) {
              out += d == 0U ? "[" : ",[";
              for (auto pi = 0U; pi != n_p; ++pi) {
                auto const v = ttm[d * n_p + pi];
                out += pi == 0U ? "" : ",";
                if (v == 0xFFFFU) {
                  out += "null";
                } else {
                  fmt::format_to(std::back_inserter(out), "{}", v);
                }
              }
              out += "]";
            }
            out += "]}";
          }
          break;
        case product::kAccessibility: {
          reducer->reduce(tt_buf, kUnreachableT, ttm, accv);
          auto const n_p = reducer->percentiles_.size();
          auto const n_c = reducer->cutoffs_min_.size();
          for (auto oi = 0U; oi != reducer->opportunities_.size(); ++oi) {
            for (auto pi = 0U; pi != n_p; ++pi) {
              for (auto ci = 0U; ci != n_c; ++ci) {
                auto const v = accv[(oi * n_p + pi) * n_c + ci];
                if (csv) {
                  fmt::format_to(std::back_inserter(out), "{},{},{},{},{:.17g}\n",
                                 o, reducer->opportunity_names_[oi],
                                 reducer->percentiles_[pi],
                                 reducer->cutoffs_min_[ci], v);
                } else {
                  row_sep();
                  fmt::format_to(
                      std::back_inserter(out),
                      R"({{"origin":{},"opportunity":{},"percentile":{},)"
                      R"("cutoff":{},"accessibility":{:.17g}}})",
                      o, quote(reducer->opportunity_names_[oi]),
                      reducer->percentiles_[pi], reducer->cutoffs_min_[ci], v);
                }
              }
            }
          }
          break;
        }
        case product::kJourneys:
          if (csv || binary) {
            w.jc_.pairs(tt, o, dep_start, tt_buf, w.tr_buf_.data(),
                        w.via_buf_.data(), n_dests, true, file_sink);
          } else {
            w.jc_.pairs(tt, o, dep_start, tt_buf, w.tr_buf_.data(),
                        w.via_buf_.data(), n_dests, true, json_sink);
          }
          break;
      }
    }
    jstats = w.jc_.st_;
  };
  if (rules.board_slack_) {
    if (tt16) {
      run(std::uint16_t{}, std::true_type{});
    } else {
      run(std::uint8_t{}, std::true_type{});
    }
  } else if (tt16) {
    run(std::uint16_t{}, std::false_type{});
  } else {
    run(std::uint8_t{}, std::false_type{});
  }

  if (binary && journeys) {
    out += acc::journey_file_end(jstats.emitted_, out.size() - acc::kJourneyHeaderBytes);
  }
  if (journeys) {
    utl::verify(jstats.bad() == 0U,
                "journey rebuild disagrees with the search ({} cases: walk "
                "parent {}, egress stop {}, pair {}, rides {}, ride arrival "
                "{}, native chain {}); no journeys returned",
                jstats.bad(), jstats.bad_walk_parent_, jstats.bad_base_,
                jstats.bad_pair_, jstats.bad_rides_, jstats.bad_ride_arrival_,
                jstats.bad_chain_);
  }
  if (!binary && !csv) {
    out += "]";
    if (journeys) {
      fmt::format_to(std::back_inserter(out),
                     R"(,"stats":{{"journeys":{},"directWalks":{},"legs":{},)"
                     R"("rides":{},"digest":{{"sum":"{:016x}","xor":"{:016x}"}}}})",
                     jstats.journeys_, jstats.direct_, jstats.legs_,
                     jstats.rides_, jstats.sum_, jstats.xor_);
    }
    out += "}";
  }
  auto res = respond(req, std::move(out),
                     binary ? "application/octet-stream"
                     : csv  ? "text/csv"
                            : "application/json");
  if (journeys) {
    std::visit(
        [&](auto& r) {
          r.set("X-Motis-Journey-Digest",
                fmt::format("{:016x}-{:016x}", jstats.sum_, jstats.xor_));
        },
        res);
  }
  return res;
}

}  // namespace motis::ep
