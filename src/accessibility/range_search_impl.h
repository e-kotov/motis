#pragma once

// Private to src/accessibility: the Range-RAPTOR window steps of search.cc
// (make_range_raptor, range_step) for any raptor type, instantiated only by
// search_board_slack.cc for the experimental boarding slack. The bodies are
// search.cc's, line for line; search.cc keeps its own copy so that the stock
// search is compiled exactly as before (instantiating this template there
// changed the generated code of the stock range step). Change both together.

#include <algorithm>
#include <array>
#include <optional>

#include "nigiri/for_each_meta.h"
#include "nigiri/routing/raptor/raptor.h"

#include "motis/accessibility/search.h"

namespace motis::accessibility::detail {

template <typename Raptor>
void make_range_raptor(nigiri::timetable const& tt,
                       nigiri::routing::query const& q,
                       nigiri::day_idx_t const base,
                       reuse_ctx& c,
                       std::optional<Raptor>& ra) {
  namespace n = nigiri;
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

template <typename Raptor>
void range_step(nigiri::timetable const& tt,
                nigiri::routing::query const& q,
                Raptor& ra,
                reuse_ctx const& c,
                nigiri::routing::raptor_state& out) {
  namespace n = nigiri;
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

}  // namespace motis::accessibility::detail
