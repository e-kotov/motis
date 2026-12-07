#pragma once

#include <atomic>
#include <chrono>
#include <memory>

#include "net/web_server/query_router.h"

#include "motis/accessibility/destination_store.h"
#include "motis/endpoints/routing.h"
#include "motis/fwd.h"

namespace boost::json {
class object;
}  // namespace boost::json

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
  // A request with `experimentalRules`: src/experimental/accessibility_endpoint.cc
  net::reply compute_experimental(net::route_request const&,
                                  boost::json::object const& body,
                                  std::chrono::steady_clock::time_point
                                      deadline) const;

  config const& config_;
  routing routing_;
  tag_lookup const* tags_;
  std::shared_ptr<motis::accessibility::destination_store> store_;
  std::shared_ptr<std::atomic_uint> in_flight_;
  unsigned max_concurrent_;
};

}  // namespace motis::ep
