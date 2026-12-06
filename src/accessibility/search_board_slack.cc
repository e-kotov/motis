// The accessibility search with the experimental boardSlack60 rule. This is
// the only translation unit that instantiates the search with Nigiri's
// boarding slack: the stock search is compiled exactly as without the rule.

#include <type_traits>

#include "utl/verify.h"

#include "motis/accessibility/search.h"

#include "range_search_impl.h"

namespace n = nigiri;

namespace motis::accessibility {

void make_range_raptor(n::timetable const& tt,
                       n::routing::query const& q,
                       n::day_idx_t const base,
                       reuse_ctx& c,
                       std::optional<range_raptor_board_slack_t>& ra) {
  detail::make_range_raptor(tt, q, base, c, ra);
}

void range_step(n::timetable const& tt,
                n::routing::query const& q,
                range_raptor_board_slack_t& ra,
                reuse_ctx const& c,
                n::routing::raptor_state& out) {
  detail::range_step(tt, q, ra, c, out);
}

namespace {

template <typename T>
void route_board_slack(n::timetable const& tt,
                       search_settings const& s,
                       std::span<n::routing::offset const> starts,
                       std::span<std::uint32_t const> direct_dest,
                       std::span<std::uint16_t const> direct_minutes,
                       csr const& egress,
                       std::uint32_t const n_dests,
                       search_worker<T>& w,
                       search_timers& tm) {
  // The other paths (Nigiri's own one_to_all, the journey rebuild) would
  // search without the slack.
  utl::verify(s.reuse_state_ || s.range_,
              "boardSlack60 needs the reused or the range search");
  utl::verify(!s.journeys_, "boardSlack60 does not support journeys");
  auto no_stats = std::false_type{};
  route_origin<false, T, std::false_type, kBoardSlackMinutes>(
      tt, s, starts, direct_dest, direct_minutes, egress, n_dests, 0U, w, tm,
      no_stats);
}

}  // namespace

void route_origin_board_slack(n::timetable const& tt,
                              search_settings const& s,
                              std::span<n::routing::offset const> starts,
                              std::span<std::uint32_t const> direct_dest,
                              std::span<std::uint16_t const> direct_minutes,
                              csr const& egress,
                              std::uint32_t const n_dests,
                              search_worker<std::uint8_t>& w,
                              search_timers& tm) {
  route_board_slack(tt, s, starts, direct_dest, direct_minutes, egress, n_dests,
                    w, tm);
}

void route_origin_board_slack(n::timetable const& tt,
                              search_settings const& s,
                              std::span<n::routing::offset const> starts,
                              std::span<std::uint32_t const> direct_dest,
                              std::span<std::uint16_t const> direct_minutes,
                              csr const& egress,
                              std::uint32_t const n_dests,
                              search_worker<std::uint16_t>& w,
                              search_timers& tm) {
  route_board_slack(tt, s, starts, direct_dest, direct_minutes, egress, n_dests,
                    w, tm);
}

}  // namespace motis::accessibility
