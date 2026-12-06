#pragma once

#include <string_view>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "nigiri/for_each_meta.h"
#include "nigiri/routing/limits.h"
#include "nigiri/routing/one_to_all.h"
#include "nigiri/routing/query.h"
#include "nigiri/routing/raptor/raptor.h"
#include "nigiri/timetable.h"
#include "nigiri/types.h"

#include "motis/accessibility/connectors.h"
#include "motis/accessibility/journeys.h"
#include "motis/accessibility/stream.h"

// The per-origin accessibility search shared by `motis-accessibility route`
// and the accessibility server endpoint: stock Nigiri one_to_all per
// departure (or Range-RAPTOR over a window), then the destination egress loop
// (the stock one-to-many rule with the transit total capped), the direct walk
// and, optionally, the journey rebuild. See tools/accessibility/README.md.
namespace motis::accessibility {

using clock_t_ = std::chrono::steady_clock;

// ------------------------------------------- one_to_all with reused state
// The body of nigiri::routing::one_to_all (7575542b src/routing/one_to_all.cc,
// forward, no RT) with a caller-owned raptor_state and lower-bound /
// destination vectors reused per worker. The raptor constructor resizes (no-op
// after the first query) and resets all arrival arrays, and next_start_time()
// resets best/tmp/marks, so every query starts from a fresh state. Stock
// semantics and all kMaxTransfers + 2 rounds are unchanged.
struct reuse_ctx {
  nigiri::routing::raptor_state state_;
  nigiri::bitvec is_dest_;
  std::array<nigiri::bitvec, nigiri::routing::kMaxVias> is_via_;
  std::vector<std::uint16_t> dist_to_dest_;
  std::vector<std::uint16_t> lb_;
  std::uint64_t init_ns_{}, scan_ns_{}, finish_ns_{};
  // Set by one_to_all_reuse: the day base of the last search and its latest
  // allowed arrival as a delta to that base (kInvalid: arrivals are finished).
  nigiri::day_idx_t base_{};
  nigiri::delta_t worst_{nigiri::kInvalidDelta<nigiri::direction::kForward>};
};

// Nigiri versions with `one_to_all(tt, rtt, q, raptor_state&)` run the stock
// one_to_all into a reused state (then only the total is timed, as scan).
template <typename TT>
constexpr bool kHasReusableOneToAll =
    requires(TT const& tt,
             nigiri::routing::query const& q,
             nigiri::routing::raptor_state& s) {
      nigiri::routing::one_to_all<nigiri::direction::kForward>(tt, nullptr, q,
                                                               s);
    };

// A template so that the branch for the other Nigiri is discarded.
// `finish` = false leaves one_to_all_arrivals_ as the search wrote them (the
// caller then applies the finish rule itself, see the egress loop) and saves
// the pass over all rounds and locations.
// BoardSlack: Nigiri's experimental boarding slack in minutes (0 = stock).
template <bool Preds = false, std::uint8_t BoardSlack = 0U, typename TT>
nigiri::routing::raptor_state const& one_to_all_reuse(
    TT const& tt,
    nigiri::routing::query const& q,
    reuse_ctx& c,
    bool const finish = true) {
  namespace n = nigiri;
  namespace r = nigiri::routing;
  static_assert(BoardSlack == 0U || !kHasReusableOneToAll<TT>,
                "the boarding slack needs the search with a reused state");
  constexpr auto kVias = n::via_offset_t{0U};
  auto const ns = [](auto const a, auto const b) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
  };
  auto const t0 = clock_t_::now();
  if constexpr (kHasReusableOneToAll<TT>) {
    r::one_to_all<n::direction::kForward>(tt, nullptr, q, c.state_);
    c.scan_ns_ += ns(t0, clock_t_::now());
    c.worst_ = n::kInvalidDelta<n::direction::kForward>;  // already finished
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
                r::search_mode::kOneToAll, Preds, BoardSlack>{tt,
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
  c.base_ = base;
  c.worst_ = worst_at_dest;
  if (!finish) {
    c.init_ns_ += ns(t0, t1);
    c.scan_ns_ += ns(t1, t2);
    return c.state_;
  }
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

// ---------------------------------------------------- Range-RAPTOR window
// One raptor per origin handles the departures latest first, as Nigiri's own
// range search does: only next_start_time() resets between departures, so
// round times and round arrivals hold the best over this and all later
// departures; each departure gets a finished copy (strict improvement over
// earlier rounds, its own cap) in `out`, with exactly the layout one_to_all
// returns. Requires one Nigiri day base for the whole window (checked by the
// caller).
template <std::uint8_t BoardSlack = 0U>
using range_raptor_for =
    nigiri::routing::raptor<nigiri::direction::kForward,
                            false,
                            nigiri::via_offset_t{0U},
                            nigiri::routing::search_mode::kOneToAll,
                            false,
                            BoardSlack>;
using range_raptor_t = range_raptor_for<>;

void make_range_raptor(nigiri::timetable const&,
                       nigiri::routing::query const&,
                       nigiri::day_idx_t base,
                       reuse_ctx&,
                       std::optional<range_raptor_t>&);

void range_step(nigiri::timetable const&,
                nigiri::routing::query const&,
                range_raptor_t&,
                reuse_ctx const&,
                nigiri::routing::raptor_state& out);

// ------------------------------------------- experimental boardSlack60 rule
// A vehicle is boardable only if it departs more than 60 s after the ready
// time (R5's MINIMUM_BOARD_WAIT_SEC test, departure > ready + 60 s). Ready
// times are whole minutes (the floor of the exact time), so in minutes this
// is departure >= ready + 2: Nigiri's BoardSlack = 2. It applies at every
// boarding (after the access walk, a same-stop transfer or a footpath); the
// stored arrivals, MOTIS's transfers, same-stop minimum and footpaths are
// unchanged.
constexpr auto kBoardSlackMinutes = std::uint8_t{2U};
using range_raptor_board_slack_t = range_raptor_for<kBoardSlackMinutes>;

// Defined in search_board_slack.cc, the only translation unit that
// instantiates the search with the slack (a second instantiation in the
// files of the stock search would change how the stock search is compiled).
void make_range_raptor(nigiri::timetable const&,
                       nigiri::routing::query const&,
                       nigiri::day_idx_t base,
                       reuse_ctx&,
                       std::optional<range_raptor_board_slack_t>&);

void range_step(nigiri::timetable const&,
                nigiri::routing::query const&,
                range_raptor_board_slack_t&,
                reuse_ctx const&,
                nigiri::routing::raptor_state& out);

// Nigiri's day base of a departure: rounded to the nearest UTC day
// (std::chrono::round: ties at exactly 12:00 UTC go to the even day number).
nigiri::day_idx_t day_base(nigiri::timetable const&,
                           std::int64_t unix_minutes);

// ------------------------------------------------------------ settings
struct search_settings {
  std::int64_t dep_start_{};  // unix minutes
  std::uint32_t dep_count_{1U};
  std::int64_t dep_step_{1};
  std::uint16_t max_travel_{};  // inclusive cap, minutes
  std::uint8_t max_transfers_{nigiri::routing::kMaxTransfers};
  bool target_stops_{false};  // fastest arrival at every location
  bool egress_round0_{false};  // also admit walk origin -> stop -> dest
  bool reuse_state_{true};
  bool range_{false};
  bool journeys_{false};  // build the journey tree (one departure)
  bool native_preds_{false};
  bool compare_trees_{false};
  std::string_view journeys_fault_{};  // deliberate CLI validation faults
  nigiri::day_idx_t window_base_{};
  nigiri::routing::clasz_mask_t clasz_mask_{};
};

// Thread-local timing of the search phases (nanoseconds, summed).
struct search_timers {
  std::uint64_t init_ns_{}, kernel_ns_{}, reduce_ns_{}, queries_{};
};

// Per worker state, reused across origins.
template <typename T>
struct search_worker {
  static constexpr auto kUnreachableT = std::numeric_limits<T>::max();

  void resize(std::size_t const n_deps,
              std::size_t const n_dests,
              bool const with_transfers,
              bool const with_via) {
    auto const block = n_deps * n_dests;
    tt_buf_.resize(block);
    tr_buf_.resize(with_transfers ? block : 0U);
    via_buf_.resize(with_via ? block : 0U);
  }

  reuse_ctx rctx_;
  nigiri::routing::raptor_state range_out_;
  std::vector<T> tt_buf_;  // [dep][dest] travel minutes
  std::vector<std::uint8_t> tr_buf_;  // transfer codes, if requested
  std::vector<std::uint32_t> via_buf_;  // egress stops, if requested
  journey_ctx jc_;
  journey_ctx scan_jc_;  // allocated label storage only when comparing trees
};

// One origin: fills w.tt_buf_ (and tr/via if sized) for every departure.
// `direct_dest` / `direct_minutes`: the origin's departure-independent direct
// walks; `egress`: CSR by location of (destination, minutes), entries sorted
// by minutes (csr::sort_by_minutes). `n_egress_stops` is only used by the
// egress statistics. BoardSlack != 0 is instantiated only in
// search_board_slack.cc (route_origin_board_slack).
template <bool kStats, typename T, typename Stats, std::uint8_t BoardSlack = 0U>
void route_origin(nigiri::timetable const& tt,
                  search_settings const& s,
                  std::span<nigiri::routing::offset const> starts,
                  std::span<std::uint32_t const> direct_dest,
                  std::span<std::uint16_t const> direct_minutes,
                  csr const& egress,
                  std::uint32_t const n_dests,
                  std::uint64_t const n_egress_stops,
                  search_worker<T>& w,
                  search_timers& tm,
                  Stats& st) {
  namespace n = nigiri;
  using tt_t = T;
  constexpr auto kUnreachableT = search_worker<T>::kUnreachableT;
  auto const ns_since = [](auto const from) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(clock_t_::now() -
                                                             from)
            .count());
  };
  auto const with_transfers = !w.tr_buf_.empty();
  auto const with_via = !w.via_buf_.empty();
  auto const ti = clock_t_::now();
  std::fill(begin(w.tt_buf_), end(w.tt_buf_), kUnreachableT);
  std::fill(begin(w.tr_buf_), end(w.tr_buf_), kUnreachable);
  std::fill(begin(w.via_buf_), end(w.via_buf_), kNoStop);
  tm.init_ns_ += ns_since(ti);

  auto& rctx = w.rctx_;
  auto& jc = w.jc_;
  // --range: departures latest first through one raptor per origin
  auto ra = std::optional<range_raptor_for<BoardSlack>>{};
  for (auto ii = 0U; ii != s.dep_count_; ++ii) {
    auto const di = s.range_ ? s.dep_count_ - 1U - ii : ii;
    auto* row_tt = w.tt_buf_.data() + static_cast<std::size_t>(di) * n_dests;
    auto* row_tr =
        with_transfers
            ? w.tr_buf_.data() + static_cast<std::size_t>(di) * n_dests
            : nullptr;
    auto* row_via =
        with_via ? w.via_buf_.data() + static_cast<std::size_t>(di) * n_dests
                 : nullptr;
    // Departure-independent direct walk (destinations only).
    if (!s.target_stops_) {
      for (auto j = 0U; j != direct_dest.size(); ++j) {
        auto const d = direct_dest[j];
        auto const m = direct_minutes[j];
        if (m <= s.max_travel_ && m < row_tt[d]) {
          row_tt[d] = static_cast<tt_t>(m);
          if (row_tr) row_tr[d] = kDirectWalk;
          if (row_via) row_via[d] = kNoStop;
        }
      }
    }
    if (starts.empty()) {
      continue;
    }
    auto const start_time = n::unixtime_t{n::i32_minutes{
        static_cast<std::int32_t>(s.dep_start_ + di * s.dep_step_)}};
    auto q = n::routing::query{
        .start_time_ = start_time,
        .start_match_mode_ = n::routing::location_match_mode::kIntermodal,
        .start_ = {begin(starts), end(starts)},
        .max_transfers_ = s.max_transfers_,
        .max_travel_time_ =
            n::duration_t{static_cast<n::duration_t::rep>(s.max_travel_)},
        .prf_idx_ = 0U,
        .allowed_claszes_ = s.clasz_mask_,
    };
    auto const tk = clock_t_::now();
    auto const fresh = (s.reuse_state_ || s.range_)
                           ? n::routing::raptor_state{}
                           : n::routing::one_to_all<n::direction::kForward>(
                                 tt, nullptr, q);
    if (s.range_) {
      if (!ra.has_value()) {
        make_range_raptor(tt, q, s.window_base_, rctx, ra);
      }
      range_step(tt, q, *ra, rctx, w.range_out_);
    }
    // Destinations: the egress loop applies the finish rule itself, so the
    // reused search skips its finish pass.
    auto const& state =
        s.range_ ? w.range_out_
                 : (s.reuse_state_
                        ? (s.journeys_ && s.native_preds_
                               ? one_to_all_reuse<true, BoardSlack>(
                                     tt, q, rctx, s.target_stops_)
                               : one_to_all_reuse<false, BoardSlack>(
                                     tt, q, rctx, s.target_stops_))
                        : fresh);
    auto tr = clock_t_::now();
    tm.kernel_ns_ += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(tr - tk).count());
    ++tm.queries_;
    if (s.journeys_) {
      if (s.native_preds_ && !s.journeys_fault_.empty()) {
        auto& p = rctx.state_.one_to_all_preds_;
        auto const n_loc = static_cast<std::uint32_t>(tt.n_locations());
        for (auto k = 0U; k != n::routing::kMaxTransfers + 2U; ++k) {
          for (auto l = 0U; l != n_loc; ++l) {
            if (s.journeys_fault_ == "arrival-round") {
              p.arrival_[k][l].round_ ^= 1U;
            } else if (s.journeys_fault_ == "walk-from") {
              p.walk_[k][l].from_ = n::location_idx_t{
                  (to_idx(p.walk_[k][l].from_) + 1U) % n_loc};
            } else if (s.journeys_fault_ == "ride-transport") {
              p.ride_[k][l].t_ = n::transport_idx_t{
                  (to_idx(p.ride_[k][l].t_) + 1U) %
                  static_cast<std::uint32_t>(tt.transport_route_.size())};
            } else {
              ++p.ride_[k][l].board_;
            }
          }
        }
      }
      if (s.native_preds_) {
        jc.begin_native(tt, q, rctx.state_, rctx.base_);
      } else {
        jc.build(tt, q, rctx.state_, rctx.base_, rctx.worst_);
      }
      if (s.compare_trees_) {
        w.scan_jc_.build(tt, q, rctx.state_, rctx.base_, rctx.worst_);
      }
      auto const tj = clock_t_::now();
      jc.st_.tree_ns_ += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(tj - tr)
              .count());
      tr = tj;
    }

    if (s.target_stops_) {
      // Kernel output: fastest arrival at every location including round 0
      // (same as the stock /api/v6/one-to-all endpoint).
      for (auto l = 0U; l != tt.n_locations(); ++l) {
        auto const f = n::routing::get_fastest_one_to_all_offsets(
            tt, state, n::direction::kForward, n::location_idx_t{l},
            start_time, s.max_transfers_);
        if (f.k_ != std::numeric_limits<std::uint8_t>::max() &&
            f.duration_ >= 0 && f.duration_ <= s.max_travel_) {
          row_tt[l] = static_cast<tt_t>(f.duration_);
          if (row_tr) row_tr[l] = f.k_;
        }
      }
    } else {
      auto const& arrivals = state.one_to_all_arrivals_;
      auto const base_offset = static_cast<std::int64_t>(
          (std::chrono::time_point_cast<n::i32_minutes>(
               std::chrono::round<std::chrono::days>(start_time)) -
           start_time)
              .count());
      auto const first_egress_round = s.egress_round0_ ? 0U : 1U;
      auto const worst_delta = s.reuse_state_ && !s.range_
                                   ? rctx.worst_
                                   : n::kInvalidDelta<n::direction::kForward>;
      auto const max_travel = s.max_travel_;
      auto const max_transfers = s.max_transfers_;
      // Egress exactly as stock transit_durations: rounds k >= 1 only,
      // arrival at the stop (vehicle arrival, no final transfer buffer) plus
      // the egress connector; transfers = k - 1.
      for (auto l = 0U; l != tt.n_locations(); ++l) {
        if (egress.begin_[l] == egress.begin_[l + 1U]) {
          continue;
        }
        // Same values as nigiri::routing::for_each_one_to_all_round_time
        // (rounds 0..max_transfers+1, duration = arrival on the day base
        // round<days>(start) minus start), read directly to avoid a
        // std::function call per stop and round.
        // The finish rule of one_to_all, applied while reading: a round
        // counts iff its arrival is within the cap and earlier than every
        // lower round's (round 0 included). On finished arrivals this reads
        // the same entries as before.
        auto best = std::numeric_limits<std::int64_t>::max();
        auto best_k = std::uint8_t{0U};
        auto running = n::kInvalidDelta<n::direction::kForward>;
        for (auto k = 0U; k <= max_transfers + 1U; ++k) {
          auto const v = arrivals[k][l];
          if (v < running && v <= worst_delta) {
            running = v;
            if (k >= first_egress_round) {
              best = base_offset + static_cast<std::int64_t>(v);
              best_k = static_cast<std::uint8_t>(k);
            }
          }
        }
        if (best == std::numeric_limits<std::int64_t>::max()) {
          continue;
        }
        if (s.journeys_) {
          jc.check_base(l, static_cast<n::delta_t>(best - base_offset),
                        best_k);
          if (s.compare_trees_) {
            w.scan_jc_.check_base(l, static_cast<n::delta_t>(best - base_offset), best_k);
          }
        }
        if constexpr (kStats) {
          ++st.stops_reached_;
          st.links_total_ += egress.begin_[l + 1U] - egress.begin_[l];
        }
        auto const transfers = best_k == 0U
                                   ? kWalkViaStop
                                   : static_cast<std::uint8_t>(best_k - 1U);
        // Entries are sorted by minutes: the first one beyond the cap ends
        // this stop (exactly the entries the cap check skipped).
        for (auto j = egress.begin_[l]; j != egress.begin_[l + 1U]; ++j) {
          auto const total = best + egress.minutes_[j];
          if (total > max_travel) {
            break;
          }
          auto const d = egress.value_[j];
          if constexpr (kStats) {
            ++st.links_within_cap_;
          }
          // Lexicographic (travel time, transfers); a tie with a direct walk
          // keeps the walk (stock reports both, the reduction takes the walk
          // on ties).
          auto const better =
              total < row_tt[d] ||
              (row_tr != nullptr && total == row_tt[d] &&
               row_tr[d] != kDirectWalk && transfers < row_tr[d]);
          if (better) {
            if constexpr (kStats) {
              ++st.links_improved_;
            }
            row_tt[d] = static_cast<tt_t>(total);
            if (row_tr) row_tr[d] = transfers;
            if (row_via) row_via[d] = l;
          }
        }
      }
      if constexpr (kStats) {
        st.stops_with_egress_ += n_egress_stops;
      }
    }
    tm.reduce_ns_ += ns_since(tr);
  }
}

// route_origin with the experimental boardSlack60 rule (search_board_slack.cc;
// no statistics). Needs s.reuse_state_ or s.range_, and no journeys.
void route_origin_board_slack(nigiri::timetable const&,
                              search_settings const&,
                              std::span<nigiri::routing::offset const> starts,
                              std::span<std::uint32_t const> direct_dest,
                              std::span<std::uint16_t const> direct_minutes,
                              csr const& egress,
                              std::uint32_t n_dests,
                              search_worker<std::uint8_t>&,
                              search_timers&);
void route_origin_board_slack(nigiri::timetable const&,
                              search_settings const&,
                              std::span<nigiri::routing::offset const> starts,
                              std::span<std::uint32_t const> direct_dest,
                              std::span<std::uint16_t const> direct_minutes,
                              csr const& egress,
                              std::uint32_t n_dests,
                              search_worker<std::uint16_t>&,
                              search_timers&);

}  // namespace motis::accessibility
