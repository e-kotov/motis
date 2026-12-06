#pragma once

#include <atomic>
#include <memory>

#include "net/web_server/query_router.h"

#include "motis/accessibility/destination_store.h"
#include "motis/endpoints/routing.h"
#include "motis/fwd.h"

namespace motis::accessibility {
struct floor_egress_cache;
}  // namespace motis::accessibility

namespace motis::ep {

// POST /api/experimental/destination-sets  (prepare an ordered destination set)
// GET  /api/experimental/destination-sets  (list the stored sets)
// POST /api/experimental/accessibility     (matrix, percentiles, accessibility
//                                          or journeys for many origins)
// The calculation is the one of `motis-accessibility route` (include/motis/
// accessibility/). Each request runs on the server worker thread that serves
// it; at most `max_concurrent_` accessibility requests run at once, others
// get 429.
struct accessibility_ep {
  accessibility_ep(config const&, routing, tag_lookup const*);

  net::reply prepare(net::route_request const&) const;
  net::reply list(net::route_request const&) const;
  net::reply compute(net::route_request const&) const;

  config const& config_;
  routing routing_;
  tag_lookup const* tags_;
  std::shared_ptr<motis::accessibility::destination_store> store_;
  std::shared_ptr<std::atomic_uint> in_flight_;
  unsigned max_concurrent_;
  // experimental floorWalks rule: floored egress walks of the stored sets,
  // computed on first use (the stored sets keep the stock minutes)
  std::shared_ptr<motis::accessibility::floor_egress_cache> floor_egress_;
};

}  // namespace motis::ep
