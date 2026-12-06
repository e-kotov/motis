#ifndef MOTIS_ROUTING_H
#define MOTIS_ROUTING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(MOTIS_ROUTING_DYNAMIC_LOAD)
#  define MR_API
#elif defined(_WIN32)
#  if defined(MOTIS_ROUTING_BUILDING)
#    define MR_API __declspec(dllexport)
#  else
#    define MR_API __declspec(dllimport)
#  endif
#else
#  define MR_API __attribute__((visibility("default")))
#endif

typedef enum mr_status {
  MR_OK = 0,
  MR_ERR_INVALID_ARG = 1,
  MR_ERR_IO = 2,
  MR_ERR_RUNTIME = 3,
  MR_ERR_CANCELLED = 4,
  MR_ERR_INTERNAL = 5
} mr_status;

typedef enum mr_direct_mode {
  MR_DIRECT_NONE = 0,
  MR_DIRECT_ON_THE_FLY = 1,
  MR_DIRECT_CSR = 2
} mr_direct_mode;

typedef enum mr_decay_type {
  MR_DECAY_STEP = 0,
  MR_DECAY_EXPONENTIAL = 1,
  MR_DECAY_LINEAR = 2,
  MR_DECAY_LOGISTIC = 3
} mr_decay_type;

typedef enum mr_street_mode {
  MR_STREET_WALK = 0,
  MR_STREET_BIKE = 1,
  MR_STREET_CAR = 2
} mr_street_mode;

/* Return non-zero to request cooperative cancellation. */
typedef int (*mr_cancel_fn)(void* user_data);

typedef struct mr_network mr_network;
typedef struct mr_destination_set mr_destination_set;
typedef struct mr_direct_walks mr_direct_walks;
typedef struct mr_itineraries mr_itineraries;

MR_API const char* mr_version(void);
MR_API const char* mr_last_error(void);

/* --- 1. Graph preparation (setup_r5 equivalent) --- */
typedef struct mr_build_options {
  const char* osm_pbf_path;         /* required */
  const char* gtfs_path;            /* optional (NULL for street-only) */
  const char* out_dir;              /* required */
  const char* first_day;            /* optional "YYYY-MM-DD"; NULL -> 2026-10-15 */
  int32_t num_days;                 /* <= 0 -> 365 */
  int32_t with_shapes;              /* 1 = extract GTFS shapes */
  int32_t osr_footpaths;            /* 1 = OSR routed footpaths during import */
  double max_matching_distance_m;   /* <= 0 -> 25.0 */
  int32_t silence_logs;             /* 1 = redirect std::clog/std::cout during build */
} mr_build_options;

MR_API mr_status mr_build_network(const mr_build_options* opts);

/* --- 2. Zero-copy mmap network open / close --- */
typedef struct mr_network_info {
  uint64_t n_stops;
  uint64_t n_routes;
  uint64_t n_trips;
  uint64_t n_osm_ways;
  uint64_t n_osm_nodes;
  int64_t interval_from_unix_sec;
  int64_t interval_to_unix_sec;
  int32_t has_timetable;
  int32_t has_osr;
  int32_t has_shapes;
  int32_t has_matches;
  int32_t has_way_matches;
} mr_network_info;

MR_API mr_status mr_open_network(const char* data_dir, mr_network** out_net);
MR_API void mr_close_network(mr_network* net);
MR_API mr_status mr_get_network_info(const mr_network* net,
                                     mr_network_info* out_info);

/* --- 3. Destination preparation + 2-mode direct walks + TTM/accessibility --- */
typedef struct mr_dest_options {
  int32_t max_egress_sec;           /* <= 0 -> 1200 */
  double max_matching_distance_m;   /* <= 0 -> 25.0 */
  float pedestrian_speed_mps;       /* <= 0 -> 1.2f */
  int32_t n_threads;                /* <= 0 -> 1 */
  mr_cancel_fn cancel_fn;
  void* cancel_ud;
} mr_dest_options;

MR_API mr_status mr_prepare_destinations(const mr_network* net,
                                         const double* dest_lats,
                                         const double* dest_lons,
                                         uint32_t n_dests,
                                         const mr_dest_options* opts,
                                         mr_destination_set** out_set);
MR_API void mr_free_destination_set(mr_destination_set* set);
MR_API mr_status mr_destination_set_stats(const mr_destination_set* set,
                                          uint32_t* out_n_dests,
                                          uint64_t* out_n_egress_edges,
                                          uint64_t* out_bytes);

MR_API mr_status mr_prepare_direct_walks(const mr_network* net,
                                         const double* orig_lats,
                                         const double* orig_lons,
                                         uint32_t n_origs,
                                         const mr_destination_set* dests,
                                         int32_t max_direct_sec,
                                         double max_matching_distance_m,
                                         float pedestrian_speed_mps,
                                         int32_t n_threads,
                                         const char* save_path,
                                         mr_cancel_fn cancel_fn,
                                         void* cancel_ud,
                                         mr_direct_walks** out_direct);

MR_API mr_status mr_open_direct_walks(const char* path,
                                      mr_direct_walks** out_direct);
MR_API void mr_free_direct_walks(mr_direct_walks* dw);
MR_API mr_status mr_direct_walks_stats(const mr_direct_walks* dw,
                                       uint32_t* out_n_origs,
                                       uint32_t* out_n_dests,
                                       uint64_t* out_n_edges,
                                       uint64_t* out_bytes,
                                       int32_t* out_is_mmap);

typedef struct mr_matrix_options {
  int64_t departure_unix_sec;
  int32_t window_minutes;           /* <= 1 -> single departure */
  int32_t step_minutes;             /* <= 0 -> 1 */
  int32_t max_travel_time_min;      /* <= 0 -> 120 */
  int32_t max_access_sec;           /* <= 0 -> 1200 */
  int32_t max_direct_sec;           /* <= 0 -> max_travel_time_min * 60 */
  int32_t max_transfers;            /* < 0 -> 5 */
  double max_matching_distance_m;   /* <= 0 -> 25.0 */
  float pedestrian_speed_mps;       /* <= 0 -> 1.2f */
  mr_direct_mode direct_mode;
  const mr_direct_walks* direct_csr;
  const int32_t* percentiles;       /* NULL -> single {50} */
  uint32_t n_percentiles;
  const int32_t* cutoffs_min;       /* strictly increasing; required if out_acc != NULL */
  uint32_t n_cutoffs;
  mr_decay_type decay_type;
  double decay_value;               /* sd (logistic), half-life (exp), width (linear) */
  int32_t n_threads;                /* <= 0 -> 1 */
  mr_cancel_fn cancel_fn;
  void* cancel_ud;
} mr_matrix_options;

MR_API mr_status mr_compute_matrix_accessibility(
    const mr_network* net,
    const double* orig_lats,
    const double* orig_lons,
    uint32_t n_origs,
    const mr_destination_set* dests,
    const mr_matrix_options* opts,
    const double* opportunities,    /* [n_opp * n_dests] row-major, optional */
    uint32_t n_opp,
    uint16_t* out_ttm,              /* [n_origs * n_dests * n_pct], optional; 0xFFFF = unreached */
    double* out_acc);               /* [n_origs * n_opp * n_pct * n_cutoffs], optional */

MR_API mr_status mr_street_matrix(const mr_network* net,
                                  const double* orig_lats,
                                  const double* orig_lons,
                                  uint32_t n_origs,
                                  const double* dest_lats,
                                  const double* dest_lons,
                                  uint32_t n_dests,
                                  mr_street_mode mode,
                                  int32_t max_duration_sec,
                                  double max_matching_distance_m,
                                  float speed_mps,
                                  int32_t n_threads,
                                  mr_cancel_fn cancel_fn,
                                  void* cancel_ud,
                                  int32_t* out_sec,
                                  double* out_dist_m);

/* --- 4. Individual routes (r5r::detailed_itineraries equivalent, zero JSON) --- */
typedef struct mr_itinerary_options {
  int64_t departure_unix_sec;
  int32_t window_minutes;           /* 0 = exact; >0 = search window */
  int32_t max_travel_time_min;      /* <= 0 -> 120 */
  int32_t max_access_sec;           /* <= 0 -> 1200 */
  int32_t max_egress_sec;           /* <= 0 -> 1200 */
  int32_t max_direct_sec;           /* <= 0 -> 1800 */
  int32_t max_transfers;            /* < 0 -> 5 */
  double max_matching_distance_m;   /* <= 0 -> 25.0 */
  float pedestrian_speed_mps;       /* <= 0 -> 1.2f */
  int32_t include_geometry;         /* 1 = emit lat/lon coords + WKB LineStrings */
  int32_t include_direct_walk;      /* 1 = include direct walk option */
  int32_t n_threads;                /* <= 0 -> 1 */
  mr_cancel_fn cancel_fn;
  void* cancel_ud;
} mr_itinerary_options;

typedef struct mr_itineraries_view {
  uint32_t n_itineraries;
  const uint32_t* itin_pair_idx;
  const uint32_t* itin_option_idx;
  const int64_t* itin_dep_unix_sec;
  const int64_t* itin_arr_unix_sec;
  const int32_t* itin_total_sec;
  const int32_t* itin_walk_sec;
  const int32_t* itin_wait_sec;
  const int32_t* itin_in_vehicle_sec;
  const double* itin_total_dist_m;
  const int32_t* itin_n_transfers;
  const uint32_t* itin_leg_offset;
  const uint32_t* itin_leg_count;

  uint32_t n_legs;
  const uint32_t* leg_itin_idx;
  const uint32_t* leg_idx;
  const char* const* leg_mode;
  const char* const* leg_from_stop_id;
  const char* const* leg_to_stop_id;
  const char* const* leg_route_id;
  const char* const* leg_route_short_name;
  const char* const* leg_trip_id;
  const int64_t* leg_dep_unix_sec;
  const int64_t* leg_arr_unix_sec;
  const int32_t* leg_duration_sec;
  const int32_t* leg_wait_sec;
  const double* leg_distance_m;
  const uint32_t* leg_geom_pt_offset;
  const uint32_t* leg_geom_pt_count;
  const uint64_t* leg_wkb_offset;
  const uint32_t* leg_wkb_size;

  uint64_t n_geom_pts;
  const double* geom_lats;
  const double* geom_lons;

  uint64_t wkb_total_bytes;
  const uint8_t* wkb_bytes;
} mr_itineraries_view;

MR_API mr_status mr_detailed_itineraries(const mr_network* net,
                                         const double* from_lats,
                                         const double* from_lons,
                                         const double* to_lats,
                                         const double* to_lons,
                                         uint32_t n_pairs,
                                         const mr_itinerary_options* opts,
                                         mr_itineraries** out_itins);
MR_API mr_status mr_get_itineraries_view(const mr_itineraries* itins,
                                         mr_itineraries_view* out_view);
MR_API void mr_free_itineraries(mr_itineraries* itins);

#ifdef __cplusplus
}
#endif

#endif /* MOTIS_ROUTING_H */
