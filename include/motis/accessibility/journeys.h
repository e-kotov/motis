#pragma once

#include <bit>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

#include "fmt/core.h"

#include "nigiri/for_each_meta.h"
#include "nigiri/location_routes.h"
#include "nigiri/routing/limits.h"
#include "nigiri/routing/query.h"
#include "nigiri/routing/raptor/raptor.h"
#include "nigiri/timetable.h"
#include "nigiri/types.h"

#include "motis/accessibility/journey_format.h"
#include "motis/accessibility/stream.h"

// One full journey per reachable (origin, destination) pair of a
// single-departure accessibility search. The arrival times stay those of the
// Nigiri search (the records are unchanged); this code adds the itinerary
// behind every arrival the egress loop uses.
//
// Nigiri's one-to-all search keeps arrival times per round and location but no
// predecessors. After each search the tree builder walks the same rounds
// again: round k scans the routes through every location whose round k-1
// arrival Nigiri kept, boards with Nigiri's rule (update_route /
// get_earliest_transport for a forward search without vias or real-time data)
// and records the transport and boarding stop of every arrival that improves a
// location. A walk label (a round-k arrival after a transfer or a footpath) is
// attached to the ride arrival of the same round whose time plus the transfer
// or footpath duration equals Nigiri's round time. The builder never changes
// or replaces a Nigiri value: a boarding whose round time has no such ride, an
// egress stop whose tree arrival or round differs from the value the egress
// loop read, and a journey whose ride count differs from the record's transfer
// code are counted, and any count above zero makes the run fail.
//
// Output goes through a Sink (see file_journey_sink): `pairs` hashes every
// journey and, when asked to emit, calls
//   sink.direct(origin, dest, dep_unix_minutes, minutes, transfer_code)
//   sink.transit(journey_ctx const&, origin, dest, dep_unix_minutes, minutes,
//                transfer_code, egress_stop, egress_minutes)
// For `transit`, journey_ctx::chain_ holds the label indices from the last
// label (at the egress stop) back to the access label; labels_ holds them.
namespace motis::accessibility {

struct jlabel {
  static constexpr auto kNone = std::uint32_t{0xFFFFFFFFU};
  enum kind : std::uint8_t { kAccess, kRide, kTransfer, kFootpath };
  std::uint32_t parent_{kNone};
  std::uint32_t loc_{};  // location reached
  std::uint32_t a_{};  // ride: transport; footpath: from; access: access stop
  nigiri::delta_t time_{};  // arrival at loc_, minutes after the day base
  std::uint16_t day_{};  // ride: first day of the transport
  std::uint16_t board_{};  // ride: stop index boarded
  std::uint16_t alight_{};  // ride: stop index left
  std::uint8_t kind_{};
  std::uint8_t rides_{};  // rides up to and including this label
};
static_assert(sizeof(jlabel) == 24);

struct journey_stats {
  std::uint64_t origins_{}, labels_{}, journeys_{}, direct_{}, legs_{},
      rides_{}, emitted_{};
  std::uint64_t bad_walk_parent_{}, bad_base_{}, bad_pair_{}, bad_rides_{},
      bad_ride_arrival_{};
  std::uint64_t sum_{}, xor_{};
  std::uint64_t tree_ns_{}, pairs_ns_{}, emit_ns_{};

  void merge(journey_stats const& o) {
    origins_ += o.origins_;
    labels_ += o.labels_;
    journeys_ += o.journeys_;
    direct_ += o.direct_;
    legs_ += o.legs_;
    rides_ += o.rides_;
    emitted_ += o.emitted_;
    bad_walk_parent_ += o.bad_walk_parent_;
    bad_ride_arrival_ += o.bad_ride_arrival_;
    bad_base_ += o.bad_base_;
    bad_pair_ += o.bad_pair_;
    bad_rides_ += o.bad_rides_;
    sum_ += o.sum_;
    xor_ ^= o.xor_;
    tree_ns_ += o.tree_ns_;
    pairs_ns_ += o.pairs_ns_;
    emit_ns_ += o.emit_ns_;
  }
  std::uint64_t bad() const {
    return bad_walk_parent_ + bad_base_ + bad_pair_ + bad_rides_ +
           bad_ride_arrival_;
  }
};

struct journey_ctx {
  static constexpr auto kInvalid =
      nigiri::kInvalidDelta<nigiri::direction::kForward>;

  std::vector<jlabel> labels_;
  std::vector<nigiri::delta_t> tmp_;  // best ride arrival per location so far
  std::vector<std::uint32_t> ride_label_;  // label of tmp_
  std::vector<std::uint8_t> ride_round_;  // round that set tmp_ (0: none)
  std::vector<std::uint8_t> open_;  // tmp_ is not yet Nigiri's final arrival
  std::vector<std::uint32_t> walk_label_;  // label of the last round time
  std::vector<std::uint8_t> walk_round_;  // its round + 1 (0: none)
  std::vector<std::uint32_t> walked_, walked_next_;  // labelled last round
  std::vector<nigiri::delta_t> base_time_;  // best arrival per base, rounds >= 1
  std::vector<std::uint32_t> base_label_;
  std::vector<std::uint8_t> base_round_;
  std::vector<std::uint64_t> route_mark_;
  std::vector<std::uint32_t> touched_;  // locations with a new ride label
  std::vector<std::uint32_t> chain_;
  nigiri::delta_t start_{};  // departure as a delta to the day base
  journey_stats st_;

  // The earliest transport of route r leaving stop_idx at or after
  // (day, mam), no later than `worst`: nigiri raptor::get_earliest_transport
  // for a forward search with lower bounds of zero.
  template <typename TT>
  static nigiri::transport earliest_transport(TT const& tt,
                                              nigiri::route_idx_t const r,
                                              nigiri::stop_idx_t const stop_idx,
                                              nigiri::day_idx_t const base,
                                              int const day_at_stop,
                                              int const mam_at_stop,
                                              nigiri::delta_t const worst) {
    namespace n = nigiri;
    auto const ev = tt.event_times_at_stop(r, stop_idx, n::event_type::kDep);
    auto const nn = static_cast<unsigned>(ev.size());
    auto lo = 0U;
    auto hi = nn;
    while (lo < hi) {
      auto const mid = lo + (hi - lo) / 2U;
      if (static_cast<int>(ev[mid].mam()) < mam_at_stop) {
        lo = mid + 1U;
      } else {
        hi = mid;
      }
    }
    auto const n_days =
        static_cast<int>(n::routing::kMaxTravelTime / std::chrono::days{1}) + 1;
    for (auto i = 0; i != n_days; ++i) {
      auto const day = day_at_stop + i;
      if (!tt.is_route_active(
              r, n::day_idx_t{static_cast<n::day_idx_t::value_t>(day)})) {
        continue;
      }
      auto const first = i == 0 ? lo : 0U;
      for (auto pos = first; pos != nn; ++pos) {
        auto const e = ev[pos];
        auto const ev_mam = static_cast<int>(e.mam());
        if (n::clamp((day - static_cast<int>(to_idx(base))) * 1440 + ev_mam) >
            worst) {
          return {};
        }
        if (i == 0 && mam_at_stop > ev_mam) {
          continue;
        }
        auto const start_day = n::day_idx_t{static_cast<n::day_idx_t::value_t>(
            day - static_cast<int>(e.days()))};
        auto const t = ev.transport(pos);
        if (!tt.is_transport_active(t, start_day)) {
          continue;
        }
        return {t, start_day};
      }
    }
    return {};
  }

  template <typename TT>
  void build(TT const& tt,
             nigiri::routing::query const& q,
             nigiri::routing::raptor_state const& state,
             nigiri::day_idx_t const base,
             nigiri::delta_t const worst) {
    namespace n = nigiri;
    namespace r = nigiri::routing;
    auto const n_loc = static_cast<std::uint32_t>(tt.n_locations());
    if (tmp_.size() != n_loc) {
      tmp_.resize(n_loc);
      ride_label_.resize(n_loc);
      ride_round_.resize(n_loc);
      open_.resize(n_loc);
      walk_label_.resize(n_loc);
      walk_round_.resize(n_loc);
      base_time_.resize(n_loc);
      base_label_.resize(n_loc);
      base_round_.resize(n_loc);
      route_mark_.resize((tt.n_routes() + 63U) / 64U);
    }
    labels_.clear();
    std::fill(begin(tmp_), end(tmp_), kInvalid);
    std::fill(begin(ride_round_), end(ride_round_), std::uint8_t{0U});
    std::fill(begin(walk_round_), end(walk_round_), std::uint8_t{0U});
    std::fill(begin(base_time_), end(base_time_), kInvalid);
    std::fill(begin(base_round_), end(base_round_), std::uint8_t{0U});

    // Round times without vias: one delta per location, one row per round.
    auto const* const rt = state.round_times_storage_.data();
    // Nigiri's best arrival by vehicle per location over all rounds. A
    // location whose tree arrival equals it cannot improve any more.
    auto const* const final_tmp = state.tmp_storage_.data();
    for (auto l = 0U; l != n_loc; ++l) {
      open_[l] = final_tmp[l] != kInvalid ? 1U : 0U;
    }
    auto const start_time = std::get<n::unixtime_t>(q.start_time_);
    auto const base_day = tt.internal_interval_days().from_ +
                          static_cast<int>(to_idx(base)) * date::days{1};
    start_ = n::unix_to_delta(base_day, start_time);

    // Round 0: the access stops, exactly the locations add_start reached.
    auto const each_start = [&](auto&& fn) {
      for (auto const& s : q.start_) {
        r::for_each_meta(tt, r::rt_virts(nullptr, q.prf_idx_),
                         q.start_match_mode_, s.target(),
                         [&](n::location_idx_t const x) { fn(s, x); });
      }
    };
    walked_.clear();
    each_start([&](auto const& s, n::location_idx_t const x) {
      auto const t = n::unix_to_delta(base_day, start_time + s.duration());
      if (walk_round_[to_idx(x)] == 0U && rt[to_idx(x)] == t) {
        walk_round_[to_idx(x)] = 1U;
        walked_.push_back(to_idx(x));
        walk_label_[to_idx(x)] = static_cast<std::uint32_t>(labels_.size());
        labels_.push_back({.parent_ = jlabel::kNone,
                           .loc_ = to_idx(x),
                           .a_ = to_idx(s.target()),
                           .time_ = t,
                           .kind_ = jlabel::kAccess,
                           .rides_ = 0U});
      }
    });

    auto const end_k =
        static_cast<unsigned>(std::min(q.max_transfers_, r::kMaxTransfers)) +
        2U;
    auto const& tts = q.transfer_time_settings_;
    for (auto k = 1U; k != end_k && !walked_.empty(); ++k) {
      // A round k-1 arrival can be boarded from iff Nigiri marked its station:
      // every start in round 0, later every round time within the cap. Those
      // are the locations labelled in the previous round.
      auto const* const prev = rt + static_cast<std::size_t>(k - 1U) * n_loc;
      auto const* const cur = prev + n_loc;
      std::fill(begin(route_mark_), end(route_mark_), std::uint64_t{0U});
      for (auto const l : walked_) {
        for (auto const x : tt.location_routes_[n::location_idx_t{l}]) {
          route_mark_[to_idx(x) / 64U] |= std::uint64_t{1U}
                                          << (to_idx(x) % 64U);
        }
      }

      touched_.clear();
      for (auto w = std::size_t{0U}; w != route_mark_.size(); ++w) {
        for (auto bits = route_mark_[w]; bits != 0U; bits &= bits - 1U) {
          auto const route = n::route_idx_t{static_cast<std::uint32_t>(
              w * 64U + static_cast<unsigned>(std::countr_zero(bits)))};
          if (!r::is_allowed(q.allowed_claszes_, tt.route_clasz_[route])) {
            continue;
          }
          auto const seq = tt.route_location_seq_[route];
          auto const rti = tt.route_times_[route];
          auto const* const offsets = &tt.pattern_offsets_[rti.pattern_start_];
          auto const n_stops = static_cast<unsigned>(seq.size());

          auto et = n::transport{};
          auto et_first = 0;
          n::delta const* et_offsets = nullptr;
          auto et_board = std::uint16_t{0U};
          auto et_parent = jlabel::kNone;
          auto const first_dep = [&](n::transport const t) {
            return static_cast<int>(
                n::clamp((static_cast<int>(to_idx(t.day_)) -
                          static_cast<int>(to_idx(base))) *
                             1440 +
                         static_cast<std::int16_t>(
                             tt.transport_first_dep_[t.t_idx_].count())));
          };
          auto const pattern_of = [&](n::transport const t) {
            return offsets + (rti.n_patterns_ == 1U
                                  ? 0U
                                  : static_cast<unsigned>(
                                        tt.transport_pattern_[t.t_idx_]));
          };
          auto const time_at = [&](int const first, n::delta const* const off,
                                   unsigned const stop_idx,
                                   n::event_type const ev_type) {
            return n::clamp(
                first + off[n::event_idx(static_cast<n::stop_idx_t>(stop_idx),
                                         ev_type) *
                            rti.n_patterns_]
                            .count());
          };

          // The scan ends at the last stop that can still improve; boarding
          // there or later has no effect.
          auto n_scan = n_stops;
          while (n_scan != 0U &&
                 open_[to_idx(n::stop{seq[n_scan - 1U]}.location_idx())] ==
                     0U) {
            --n_scan;
          }
          for (auto i = 0U; i < n_scan; ++i) {
            auto const stp = n::stop{seq[i]};
            auto const l = to_idx(stp.location_idx());
            auto const rides_here = et.is_valid() && stp.out_allowed();
            if (rides_here && open_[l] != 0U) {
              auto const by =
                  time_at(et_first, et_offsets, i, n::event_type::kArr);
              if (by <= worst && by < tmp_[l]) {
                tmp_[l] = by;
                open_[l] = by != final_tmp[l] ? 1U : 0U;
                auto const lab =
                    jlabel{.parent_ = et_parent,
                           .loc_ = l,
                           .a_ = to_idx(et.t_idx_),
                           .time_ = by,
                           .day_ = static_cast<std::uint16_t>(to_idx(et.day_)),
                           .board_ = et_board,
                           .alight_ = static_cast<std::uint16_t>(i),
                           .kind_ = jlabel::kRide,
                           .rides_ = static_cast<std::uint8_t>(
                               (et_parent == jlabel::kNone
                                    ? 0U
                                    : labels_[et_parent].rides_) +
                               1U)};
                if (ride_round_[l] == k) {
                  labels_[ride_label_[l]] = lab;
                } else {
                  ride_round_[l] = static_cast<std::uint8_t>(k);
                  ride_label_[l] = static_cast<std::uint32_t>(labels_.size());
                  labels_.push_back(lab);
                  touched_.push_back(l);
                }
              }
            }
            if (i == n_scan - 1U || !stp.in_allowed()) {
              continue;
            }
            auto const p = prev[l];
            if (p == kInvalid || (k != 1U && p > worst)) {
              continue;
            }
            if (walk_round_[l] != k) {  // a round time without a label
              ++st_.bad_walk_parent_;
              continue;
            }
            auto const et_dep = et.is_valid() ? time_at(et_first, et_offsets, i,
                                                        n::event_type::kDep)
                                              : kInvalid;
            if (p > et_dep) {
              continue;
            }
            auto const [day, mam] = n::split_day_mam(base, p);
            auto const cand =
                earliest_transport(tt, route, static_cast<n::stop_idx_t>(i),
                                   base, static_cast<int>(to_idx(day)),
                                   static_cast<int>(mam.count()), worst);
            if (!cand.is_valid()) {
              continue;
            }
            auto const cand_first = first_dep(cand);
            auto const* const cand_offsets = pattern_of(cand);
            // Nigiri replaces the boarded transport if the location has no
            // arrival yet or the candidate does not leave later. Only in
            // round 1 can a boardable location lack every arrival.
            auto const no_arrival_yet =
                k == 1U && !rides_here && tmp_[l] == kInvalid;
            if (no_arrival_yet || time_at(cand_first, cand_offsets, i,
                                          n::event_type::kDep) <= et_dep) {
              et = cand;
              et_first = cand_first;
              et_offsets = cand_offsets;
              et_board = static_cast<std::uint16_t>(i);
              et_parent = walk_label_[l];
            }
          }
        }
      }

      // Arrivals by vehicle count at the base location.
      for (auto const l : touched_) {
        auto const s = to_idx(tt.locations_.get_base_idx(n::location_idx_t{l}));
        if (tmp_[l] < base_time_[s]) {
          base_time_[s] = tmp_[l];
          base_label_[s] = ride_label_[l];
          base_round_[s] = static_cast<std::uint8_t>(k);
        }
      }

      // Walk labels of round k: Nigiri's round times within the cap. Each is
      // a ride arrival of this round plus the location's transfer time or a
      // footpath (a ride arrival of an earlier round was already relaxed
      // then and cannot improve a location now).
      walked_next_.clear();
      auto const walk = [&](std::uint32_t const from, std::uint32_t const to,
                            int const minutes, std::uint8_t const kind) {
        auto const v = n::clamp(tmp_[from] + minutes);
        if (cur[to] != v || v > worst || walk_round_[to] == k + 1U) {
          return;
        }
        walk_round_[to] = static_cast<std::uint8_t>(k + 1U);
        walk_label_[to] = static_cast<std::uint32_t>(labels_.size());
        walked_next_.push_back(to);
        labels_.push_back({.parent_ = ride_label_[from],
                           .loc_ = to,
                           .a_ = from,
                           .time_ = v,
                           .kind_ = kind,
                           .rides_ = labels_[ride_label_[from]].rides_});
        if (to_idx(tt.locations_.get_base_idx(n::location_idx_t{to})) == to &&
            v < base_time_[to]) {
          base_time_[to] = v;
          base_label_[to] = walk_label_[to];
          base_round_[to] = static_cast<std::uint8_t>(k);
        }
      };
      for (auto const l : touched_) {
        auto const t = tt.locations_.transfer_time_[n::location_idx_t{l}];
        if (t != n::kNoTransferAllowed) {
          walk(l, l,
               r::adjusted_transfer_time(tts, static_cast<int>(t.count())),
               jlabel::kTransfer);
        }
        for (auto const& fp :
             tt.locations_.footpaths_out_[q.prf_idx_][n::location_idx_t{l}]) {
          walk(l, to_idx(fp.target()),
               r::adjusted_transfer_time(
                   tts, static_cast<int>(fp.duration().count())),
               jlabel::kFootpath);
        }
      }
      std::swap(walked_, walked_next_);
    }
    // Every vehicle arrival of the Nigiri search has been rebuilt.
    for (auto l = 0U; l != n_loc; ++l) {
      st_.bad_ride_arrival_ += open_[l];
    }
    ++st_.origins_;
    st_.labels_ += labels_.size();
  }

  // Called by the egress loop for every stop it propagates from.
  void check_base(std::uint32_t const s,
                  nigiri::delta_t const arrival,
                  std::uint8_t const round) {
    if (base_time_[s] != arrival || base_round_[s] != round) {
      ++st_.bad_base_;
    }
  }

  static std::uint64_t mix(std::uint64_t const h, std::uint64_t const x) {
    auto y = (h ^ x) * 0x9E3779B97F4A7C15ULL;
    return y ^ (y >> 32U);
  }

  // One journey per reachable destination of the finished record: the chain
  // of labels from the egress stop back to the access stop is read out and
  // hashed (and handed to the sink if `emit`). The digest of a run is the
  // wrapping sum and the xor of the journey hashes.
  template <typename T, typename Sink>
  void pairs(std::uint32_t const o,
             std::int64_t const dep_unix_minutes,
             T const* const row_tt,
             std::uint8_t const* const row_tr,
             std::uint32_t const* const row_via,
             std::uint32_t const n_dests,
             bool const emit,
             Sink& sink) {
    constexpr auto kUnreachableT = std::numeric_limits<T>::max();
    for (auto d = 0U; d != n_dests; ++d) {
      if (row_tt[d] == kUnreachableT) {
        continue;
      }
      ++st_.journeys_;
      auto h = mix(mix(0x243F6A8885A308D3ULL, o),
                   (std::uint64_t{d} << 32U) | row_tt[d]);
      if (row_tr[d] == kDirectWalk) {
        ++st_.direct_;
        ++st_.legs_;
        h = mix(h, 0xD1U);
        st_.sum_ += h;
        st_.xor_ ^= h;
        if (emit) {
          sink.direct(o, d, dep_unix_minutes, static_cast<unsigned>(row_tt[d]),
                      static_cast<unsigned>(row_tr[d]));
          ++st_.emitted_;
        }
        continue;
      }
      auto const s = row_via[d];
      auto const egress = s == kNoStop
                              ? std::int64_t{-1}
                              : static_cast<std::int64_t>(row_tt[d]) -
                                    (static_cast<std::int64_t>(base_time_[s]) -
                                     static_cast<std::int64_t>(start_));
      if (egress < 0 || base_time_[s] == kInvalid ||
          static_cast<unsigned>(base_round_[s]) != row_tr[d] + 1U) {
        ++st_.bad_pair_;
        continue;
      }
      chain_.clear();
      for (auto id = base_label_[s]; id != jlabel::kNone;
           id = labels_[id].parent_) {
        chain_.push_back(id);
        auto const& x = labels_[id];
        h = mix(h, (std::uint64_t{x.loc_} << 32U) | x.a_);
        h = mix(h, (std::uint64_t{static_cast<std::uint16_t>(x.time_)}) |
                       (std::uint64_t{x.day_} << 16U) |
                       (std::uint64_t{x.board_} << 32U) |
                       (std::uint64_t{x.alight_} << 48U));
        h = mix(h, x.kind_);
      }
      h = mix(h,
              (std::uint64_t{s} << 32U) | static_cast<std::uint64_t>(egress));
      auto const& last = labels_[base_label_[s]];
      if (static_cast<unsigned>(last.rides_) != row_tr[d] + 1U ||
          labels_[chain_.back()].kind_ != jlabel::kAccess) {
        ++st_.bad_rides_;
        continue;
      }
      st_.legs_ += chain_.size() + 1U;
      st_.rides_ += last.rides_;
      st_.sum_ += h;
      st_.xor_ ^= h;
      if (!emit) {
        continue;
      }
      sink.transit(*this, o, d, dep_unix_minutes,
                   static_cast<unsigned>(row_tt[d]),
                   static_cast<unsigned>(row_tr[d]), s, egress);
      ++st_.emitted_;
    }
  }
};

// The CLI's --journeys-out line format:
// origin,dest,dep_unix_minutes,minutes,transfers,legs with legs separated by
// ';': A<stop>><location>+<min>, R<transport>/<first day>/<route>/<board stop
// index>/<alight stop index>, X<location>+<min>, F<from>><to>+<min>,
// E<stop>+<min>, or a single D+<min> for a direct walk.
struct file_journey_sink {
  // One piece of a row: the CSV text, or the tag and the same fields in the
  // same order as varints. Every writer call site names both, so the two
  // formats cannot disagree on a field.
  template <typename... I>
  void put(char const tag,
           fmt::format_string<I const&...> const csv,
           I const&... fields) {
    if (binary_) {
      out_.push_back(tag);
      (put_varint(out_, fields), ...);
    } else {
      fmt::format_to(std::back_inserter(out_), csv, fields...);
    }
  }

  void direct(std::uint32_t const o,
              std::uint32_t const d,
              std::int64_t const dep_unix_minutes,
              unsigned const minutes,
              unsigned const transfers) {
    put('D', "{},{},{},{},{},D+{}\n", o, d,
                   dep_unix_minutes, minutes, transfers, minutes);
  }

  void transit(journey_ctx const& jc,
               std::uint32_t const o,
               std::uint32_t const d,
               std::int64_t const dep_unix_minutes,
               unsigned const minutes,
               unsigned const transfers,
               std::uint32_t const s,
               std::int64_t const egress) {
    auto const& labels = jc.labels_;
    auto const& chain = jc.chain_;
    put('T', "{},{},{},{},{},", o, d,
                   dep_unix_minutes, minutes, transfers);
    for (auto i = chain.size(); i-- != 0U;) {
      auto const& x = labels[chain[i]];
      auto const since = [&]() {
        return static_cast<int>(x.time_) -
               static_cast<int>(labels[x.parent_].time_);
      };
      switch (x.kind_) {
        case jlabel::kAccess:
          put('A', "A{}>{}+{};", x.a_, x.loc_,
                         static_cast<int>(x.time_) -
                             static_cast<int>(jc.start_));
          break;
        case jlabel::kRide:
          put('R', "R{}/{}/{}/{}/{};", x.a_, x.day_,
              to_idx(tt_.transport_route_[nigiri::transport_idx_t{x.a_}]),
              x.board_, x.alight_);
          break;
        case jlabel::kTransfer:
          put('X', "X{}+{};", x.loc_, since());
          break;
        case jlabel::kFootpath:
          put('F', "F{}>{}+{};", x.a_, x.loc_,
                         since());
          break;
        default: put('?', "?;"); break;
      }
    }
    put('E', "E{}+{}\n", s, egress);
  }

  nigiri::timetable const& tt_;
  std::string& out_;
  bool binary_{false};
};

// Counts and hashes without emitting.
struct null_journey_sink {
  void direct(std::uint32_t, std::uint32_t, std::int64_t, unsigned, unsigned) {}
  void transit(journey_ctx const&,
               std::uint32_t,
               std::uint32_t,
               std::int64_t,
               unsigned,
               unsigned,
               std::uint32_t,
               std::int64_t) {}
};

}  // namespace motis::accessibility
