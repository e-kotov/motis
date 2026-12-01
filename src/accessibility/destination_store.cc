#include "motis/accessibility/destination_store.h"

#include <cstring>
#include <string_view>

#include "cista/hash.h"

namespace motis::accessibility {

std::size_t destination_set::bytes() const {
  auto n = sizeof(*this) + id_.size() +
           coords_.size() * sizeof(geo::latlng) + egress_.bytes();
  for (auto i = 0U; i != opportunities_.size(); ++i) {
    n += opportunity_names_[i].size() + opportunities_[i].size() * 8U;
  }
  return n;
}

bool destination_set::same_content(destination_set const& o) const {
  return coords_.size() == o.coords_.size() &&
         std::equal(begin(coords_), end(coords_), begin(o.coords_),
                    [](geo::latlng const& a, geo::latlng const& b) {
                      return a.lat_ == b.lat_ && a.lng_ == b.lng_;
                    }) &&
         pedestrian_speed_ == o.pedestrian_speed_ &&
         max_matching_distance_ == o.max_matching_distance_ &&
         max_post_transit_seconds_ == o.max_post_transit_seconds_ &&
         opportunity_names_ == o.opportunity_names_ &&
         opportunities_ == o.opportunities_;
}

std::uint64_t content_hash(destination_set const& s,
                           std::uint64_t const data_salt) {
  auto h = cista::BASE_HASH;
  auto const add = [&](void const* p, std::size_t const n) {
    h = cista::hash(std::string_view{static_cast<char const*>(p), n}, h);
  };
  auto const add_v = [&](auto const& v) { add(&v, sizeof(v)); };
  add_v(data_salt);
  auto const n = static_cast<std::uint64_t>(s.coords_.size());
  add_v(n);
  for (auto const& c : s.coords_) {
    add_v(c.lat_);
    add_v(c.lng_);
  }
  add_v(s.pedestrian_speed_);
  add_v(s.max_matching_distance_);
  add_v(s.max_post_transit_seconds_);
  auto const n_opp = static_cast<std::uint64_t>(s.opportunities_.size());
  add_v(n_opp);
  for (auto i = 0U; i != s.opportunities_.size(); ++i) {
    auto const len = static_cast<std::uint64_t>(s.opportunity_names_[i].size());
    add_v(len);
    add(s.opportunity_names_[i].data(), s.opportunity_names_[i].size());
    add(s.opportunities_[i].data(), s.opportunities_[i].size() * 8U);
  }
  return h;
}

std::shared_ptr<destination_set const> destination_store::get(
    std::string const& id) {
  auto const lock = std::lock_guard{mutex_};
  for (auto it = begin(lru_); it != end(lru_); ++it) {
    if ((*it)->id_ == id) {
      lru_.splice(begin(lru_), lru_, it);
      return lru_.front();
    }
  }
  return nullptr;
}

std::pair<std::shared_ptr<destination_set const>, bool> destination_store::put(
    std::shared_ptr<destination_set const> s) {
  auto const lock = std::lock_guard{mutex_};
  for (auto it = begin(lru_); it != end(lru_); ++it) {
    if ((*it)->id_ == s->id_) {
      if ((*it)->same_content(*s)) {
        lru_.splice(begin(lru_), lru_, it);
        return {lru_.front(), true};
      }
      // A hash collision with different content: the newer set wins.
      stored_destinations_ -= (*it)->coords_.size();
      lru_.erase(it);
      break;
    }
  }
  while (!lru_.empty() &&
         (lru_.size() + 1U > max_sets_ ||
          stored_destinations_ + s->coords_.size() > max_destinations_)) {
    stored_destinations_ -= lru_.back()->coords_.size();
    lru_.pop_back();
  }
  stored_destinations_ += s->coords_.size();
  lru_.push_front(std::move(s));
  return {lru_.front(), false};
}

destination_store::listing destination_store::list() const {
  auto const lock = std::lock_guard{mutex_};
  return {.sets_ = {begin(lru_), end(lru_)},
          .stored_destinations_ = stored_destinations_};
}

}  // namespace motis::accessibility
