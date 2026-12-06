#include "motis/osr/parameters.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

#include "utl/verify.h"

#include "osr/routing/profiles/bike.h"
#include "osr/routing/profiles/bike_sharing.h"
#include "osr/routing/profiles/car.h"
#include "osr/routing/profiles/car_parking.h"
#include "osr/routing/profiles/car_sharing.h"
#include "osr/routing/profiles/ferry.h"
#include "osr/routing/profiles/foot.h"
#include "osr/routing/profiles/hgv.h"
#include "osr/routing/profiles/railway.h"

namespace motis {

namespace {

std::uint16_t meters_to_centimeters(float const m) {
  auto const cm = std::lround(static_cast<double>(m) * 100.0);
  return static_cast<std::uint16_t>(std::clamp<long>(
      cm, 0L, static_cast<long>(std::numeric_limits<std::uint16_t>::max())));
}

std::uint16_t tons_to_100kg(float const t) {
  auto const x = std::lround(static_cast<double>(t) * 10.0);
  return static_cast<std::uint16_t>(std::clamp<long>(
      x, 0L, static_cast<long>(std::numeric_limits<std::uint16_t>::max())));
}

}  // namespace

osr::profile_parameters to_profile_parameters(
    osr::search_profile const p,
    osr_parameters const& params,
    std::function<bool(geo::latlng const&)> vehicle_return_allowed) {
  auto const wheelchair_speed = params.use_wheelchair_
                                    ? params.pedestrian_speed_
                                    : osr_parameters::kWheelchairSpeed;
  switch (p) {
    case osr::search_profile::kFoot:
      return osr::foot<false, osr::elevator_tracking>::parameters{
          .speed_meters_per_second_ = params.pedestrian_speed_};
    case osr::search_profile::kWheelchair:
      return osr::foot<true, osr::elevator_tracking>::parameters{
          .speed_meters_per_second_ = wheelchair_speed};
    case osr::search_profile::kBike:
      return osr::bike<osr::bike_costing::kSafe,
                       osr::kElevationNoCost>::parameters{
          .speed_meters_per_second_ = params.cycling_speed_};
    case osr::search_profile::kBikeFast:
      return osr::bike<osr::bike_costing::kFast,
                       osr::kElevationNoCost>::parameters{
          .speed_meters_per_second_ = params.cycling_speed_};
    case osr::search_profile::kBikeElevationLow:
      return osr::bike<osr::bike_costing::kSafe,
                       osr::kElevationLowCost>::parameters{
          .speed_meters_per_second_ = params.cycling_speed_};
    case osr::search_profile::kBikeElevationHigh:
      return osr::bike<osr::bike_costing::kSafe,
                       osr::kElevationHighCost>::parameters{
          .speed_meters_per_second_ = params.cycling_speed_};
    case osr::search_profile::kCar: return osr::car::parameters{};
    case osr::search_profile::kHgv:
      return osr::hgv::parameters{
          .height_cm_ = meters_to_centimeters(params.hgv_height_meters_),
          .width_cm_ = meters_to_centimeters(params.hgv_width_meters_),
          .length_cm_ = meters_to_centimeters(params.hgv_length_meters_),
          .weight_100kg_ = tons_to_100kg(params.hgv_weight_tons_),
          .hazmat_ = params.hgv_hazmat_,
          .hazmat_water_ = params.hgv_hazmat_water_,
          .axle_count_ = params.hgv_axle_count_,
          .axle_load_100kg_ = tons_to_100kg(params.hgv_axle_load_tons_),
          .trailer_ = params.hgv_trailer_,
          .top_speed_km_h_ = params.hgv_top_speed_km_h_,
          .low_emission_zone_access_ = params.hgv_low_emission_zone_access_};
    case osr::search_profile::kCarDropOff:
      return osr::car_parking<false, false>::parameters{
          .car_ = {},
          .foot_ = {.speed_meters_per_second_ = params.pedestrian_speed_}};
    case osr::search_profile::kCarDropOffWheelchair:
      return osr::car_parking<true, false>::parameters{
          .car_ = {}, .foot_ = {.speed_meters_per_second_ = wheelchair_speed}};
    case osr::search_profile::kCarParking:
      return osr::car_parking<false, true>::parameters{
          .car_ = {},
          .foot_ = {.speed_meters_per_second_ = params.pedestrian_speed_}};
    case osr::search_profile::kCarParkingWheelchair:
      return osr::car_parking<true, true>::parameters{
          .car_ = {}, .foot_ = {.speed_meters_per_second_ = wheelchair_speed}};
    case osr::search_profile::kBikeSharing:
      return osr::bike_sharing::parameters{
          .bike_ = {.speed_meters_per_second_ = params.cycling_speed_},
          .foot_ = {.speed_meters_per_second_ = params.pedestrian_speed_},
          .vehicle_return_allowed_ = std::move(vehicle_return_allowed)};
    case osr::search_profile::kCarSharing:
      return osr::car_sharing<osr::track_node_tracking>::parameters{
          .car_ = {},
          .foot_ = {.speed_meters_per_second_ = params.pedestrian_speed_},
          .vehicle_return_allowed_ = std::move(vehicle_return_allowed)};
    case osr::search_profile::kBus: return osr::bus::parameters{};
    case osr::search_profile::kRailway: return osr::railway::parameters{};
    case osr::search_profile::kFerry: return osr::ferry::parameters{};
  }
  throw utl::fail("{} is not a valid profile", static_cast<std::uint8_t>(p));
}

}  // namespace motis
