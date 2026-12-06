#include "motis/accessibility/search.h"

#include "range_search_impl.h"

namespace n = nigiri;

namespace motis::accessibility {

void make_range_raptor(n::timetable const& tt,
                       n::routing::query const& q,
                       n::day_idx_t const base,
                       reuse_ctx& c,
                       std::optional<range_raptor_t>& ra) {
  detail::make_range_raptor(tt, q, base, c, ra);
}

void range_step(n::timetable const& tt,
                n::routing::query const& q,
                range_raptor_t& ra,
                reuse_ctx const& c,
                n::routing::raptor_state& out) {
  detail::range_step(tt, q, ra, c, out);
}

n::day_idx_t day_base(n::timetable const& tt, std::int64_t const m) {
  auto const t = n::unixtime_t{n::i32_minutes{static_cast<std::int32_t>(m)}};
  return n::day_idx_t{std::chrono::duration_cast<date::days>(
                          std::chrono::round<std::chrono::days>(t) -
                          tt.internal_interval().from_)
                          .count()};
}

}  // namespace motis::accessibility
