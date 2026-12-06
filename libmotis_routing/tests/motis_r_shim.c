/* Cross-platform pure C11 R .Call + dynamic-loader shim for libmotis_routing
 * (torch/lantern pattern: LoadLibraryW/GetProcAddress/FreeLibrary on Windows,
 * dlopen/dlsym/dlclose on macOS and Linux).
 * Zero C++, zero Boost, zero CRAN-forbidden symbols.
 */
#define R_NO_REMAP
#define STRICT_R_HEADERS
#define MOTIS_ROUTING_DYNAMIC_LOAD 1

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  ifdef ERROR
#    undef ERROR
#  endif
#else
#  include <dlfcn.h>
#endif

#include <R.h>
#include <Rinternals.h>
#include <R_ext/Rdynload.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "motis_routing.h"

typedef const char* (*fn_version_t)(void);
typedef const char* (*fn_last_error_t)(void);
typedef mr_status (*fn_build_network_t)(const mr_build_options*);
typedef mr_status (*fn_open_network_t)(const char*, mr_network**);
typedef void (*fn_close_network_t)(mr_network*);
typedef mr_status (*fn_get_network_info_t)(const mr_network*, mr_network_info*);
typedef mr_status (*fn_prepare_destinations_t)(const mr_network*, const double*,
    const double*, uint32_t, const mr_dest_options*, mr_destination_set**);
typedef void (*fn_free_destination_set_t)(mr_destination_set*);
typedef mr_status (*fn_destination_set_stats_t)(const mr_destination_set*,
    uint32_t*, uint64_t*, uint64_t*);
typedef mr_status (*fn_prepare_direct_walks_t)(const mr_network*, const double*,
    const double*, uint32_t, const mr_destination_set*, int32_t, double, float,
    int32_t, const char*, mr_cancel_fn, void*, mr_direct_walks**);
typedef mr_status (*fn_open_direct_walks_t)(const char*, mr_direct_walks**);
typedef void (*fn_free_direct_walks_t)(mr_direct_walks*);
typedef mr_status (*fn_direct_walks_stats_t)(const mr_direct_walks*, uint32_t*,
    uint32_t*, uint64_t*, uint64_t*, int32_t*);
typedef mr_status (*fn_compute_matrix_acc_t)(const mr_network*, const double*,
    const double*, uint32_t, const mr_destination_set*, const mr_matrix_options*,
    const double*, uint32_t, uint16_t*, double*);
typedef mr_status (*fn_street_matrix_t)(const mr_network*, const double*,
    const double*, uint32_t, const double*, const double*, uint32_t,
    mr_street_mode, int32_t, double, float, int32_t, mr_cancel_fn, void*,
    int32_t*, double*);
typedef mr_status (*fn_detailed_itins_t)(const mr_network*, const double*,
    const double*, const double*, const double*, uint32_t,
    const mr_itinerary_options*, mr_itineraries**);
typedef mr_status (*fn_get_itins_view_t)(const mr_itineraries*,
    mr_itineraries_view*);
typedef void (*fn_free_itins_t)(mr_itineraries*);

static struct {
  void* handle;
  fn_version_t version;
  fn_last_error_t last_error;
  fn_build_network_t build_network;
  fn_open_network_t open_network;
  fn_close_network_t close_network;
  fn_get_network_info_t get_network_info;
  fn_prepare_destinations_t prepare_destinations;
  fn_free_destination_set_t free_destination_set;
  fn_destination_set_stats_t destination_set_stats;
  fn_prepare_direct_walks_t prepare_direct_walks;
  fn_open_direct_walks_t open_direct_walks;
  fn_free_direct_walks_t free_direct_walks;
  fn_direct_walks_stats_t direct_walks_stats;
  fn_compute_matrix_acc_t compute_matrix_acc;
  fn_street_matrix_t street_matrix;
  fn_detailed_itins_t detailed_itins;
  fn_get_itins_view_t get_itins_view;
  fn_free_itins_t free_itins;
} g_mr = {0};

static uintptr_t must_sym(void* h, const char* name) {
#ifdef _WIN32
  FARPROC p = GetProcAddress((HMODULE)h, name);
  if (!p) {
    DWORD err = GetLastError();
    Rf_error("GetProcAddress('%s') failed (Win32 error %lu)",
             name, (unsigned long)err);
  }
  return (uintptr_t)p;
#else
  void* p = dlsym(h, name);
  if (!p) Rf_error("dlsym('%s') failed: %s", name, dlerror());
  return (uintptr_t)p;
#endif
}

static void require_loaded(void) {
  if (!g_mr.handle) Rf_error("libmotis_routing is not loaded; call c_mr_load()");
}

static void check_status(mr_status st, const char* where) {
  if (st != MR_OK) {
    const char* msg = g_mr.last_error ? g_mr.last_error() : "";
    Rf_error("%s failed (code=%d): %s", where, (int)st, msg ? msg : "");
  }
}

/* Simulated interrupt counter for deterministic cancel testing from R */
typedef struct {
  int limit;
  int count;
} cancel_test_state;

static int cancel_after_n(void* ud) {
  cancel_test_state* s = (cancel_test_state*)ud;
  if (s->limit <= 0) return 0;
  s->count++;
  return s->count >= s->limit ? 1 : 0;
}

/* Finalizers for R external pointers */
static void fin_network(SEXP ptr) {
  mr_network* p = (mr_network*)R_ExternalPtrAddr(ptr);
  if (p && g_mr.close_network) {
    g_mr.close_network(p);
    R_ClearExternalPtr(ptr);
  }
}

static void fin_dest_set(SEXP ptr) {
  mr_destination_set* p = (mr_destination_set*)R_ExternalPtrAddr(ptr);
  if (p && g_mr.free_destination_set) {
    g_mr.free_destination_set(p);
    R_ClearExternalPtr(ptr);
  }
}

static void fin_direct_walks(SEXP ptr) {
  mr_direct_walks* p = (mr_direct_walks*)R_ExternalPtrAddr(ptr);
  if (p && g_mr.free_direct_walks) {
    g_mr.free_direct_walks(p);
    R_ClearExternalPtr(ptr);
  }
}

SEXP c_mr_load(SEXP so_path_s) {
  const char* path = CHAR(STRING_ELT(so_path_s, 0));
  if (g_mr.handle) {
    return Rf_mkString(g_mr.version());
  }
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  if (wlen <= 0) Rf_error("MultiByteToWideChar failed for '%s'", path);
  wchar_t* wpath = (wchar_t*)malloc((size_t)wlen * sizeof(wchar_t));
  if (!wpath) Rf_error("out of memory converting library path");
  MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, wlen);
  HMODULE hmod = LoadLibraryW(wpath);
  DWORD err = hmod ? 0 : GetLastError();
  free(wpath);
  if (!hmod) {
    Rf_error("LoadLibraryW('%s') failed (Win32 error %lu)",
             path, (unsigned long)err);
  }
  void* h = (void*)hmod;
#else
  void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!h) Rf_error("dlopen('%s') failed: %s", path, dlerror());
#endif
  g_mr.handle = h;
  g_mr.version = (fn_version_t)must_sym(h, "mr_version");
  g_mr.last_error = (fn_last_error_t)must_sym(h, "mr_last_error");
  g_mr.build_network = (fn_build_network_t)must_sym(h, "mr_build_network");
  g_mr.open_network = (fn_open_network_t)must_sym(h, "mr_open_network");
  g_mr.close_network = (fn_close_network_t)must_sym(h, "mr_close_network");
  g_mr.get_network_info = (fn_get_network_info_t)must_sym(h, "mr_get_network_info");
  g_mr.prepare_destinations = (fn_prepare_destinations_t)must_sym(h, "mr_prepare_destinations");
  g_mr.free_destination_set = (fn_free_destination_set_t)must_sym(h, "mr_free_destination_set");
  g_mr.destination_set_stats = (fn_destination_set_stats_t)must_sym(h, "mr_destination_set_stats");
  g_mr.prepare_direct_walks = (fn_prepare_direct_walks_t)must_sym(h, "mr_prepare_direct_walks");
  g_mr.open_direct_walks = (fn_open_direct_walks_t)must_sym(h, "mr_open_direct_walks");
  g_mr.free_direct_walks = (fn_free_direct_walks_t)must_sym(h, "mr_free_direct_walks");
  g_mr.direct_walks_stats = (fn_direct_walks_stats_t)must_sym(h, "mr_direct_walks_stats");
  g_mr.compute_matrix_acc = (fn_compute_matrix_acc_t)must_sym(h, "mr_compute_matrix_accessibility");
  g_mr.street_matrix = (fn_street_matrix_t)must_sym(h, "mr_street_matrix");
  g_mr.detailed_itins = (fn_detailed_itins_t)must_sym(h, "mr_detailed_itineraries");
  g_mr.get_itins_view = (fn_get_itins_view_t)must_sym(h, "mr_get_itineraries_view");
  g_mr.free_itins = (fn_free_itins_t)must_sym(h, "mr_free_itineraries");
  return Rf_mkString(g_mr.version());
}

SEXP c_mr_unload(void) {
  if (!g_mr.handle) {
    return Rf_ScalarLogical(1);
  }
  void* h = g_mr.handle;
  memset(&g_mr, 0, sizeof(g_mr));
#ifdef _WIN32
  BOOL ok = FreeLibrary((HMODULE)h);
  if (!ok) {
    DWORD err = GetLastError();
    Rf_error("FreeLibrary failed (Win32 error %lu)", (unsigned long)err);
  }
#else
  int rc = dlclose(h);
  if (rc != 0) {
    Rf_error("dlclose failed: %s", dlerror());
  }
#endif
  return Rf_ScalarLogical(1);
}

SEXP c_mr_build_network(SEXP osm_s, SEXP gtfs_s, SEXP out_s, SEXP first_day_s,
                        SEXP num_days_s, SEXP with_shapes_s, SEXP osr_fp_s) {
  require_loaded();
  mr_build_options o;
  memset(&o, 0, sizeof(o));
  o.osm_pbf_path = CHAR(STRING_ELT(osm_s, 0));
  o.gtfs_path = Rf_isNull(gtfs_s) ? NULL : CHAR(STRING_ELT(gtfs_s, 0));
  o.out_dir = CHAR(STRING_ELT(out_s, 0));
  o.first_day = Rf_isNull(first_day_s) ? NULL : CHAR(STRING_ELT(first_day_s, 0));
  o.num_days = Rf_asInteger(num_days_s);
  o.with_shapes = Rf_asInteger(with_shapes_s);
  o.osr_footpaths = Rf_asInteger(osr_fp_s);
  o.max_matching_distance_m = 25.0;
  o.silence_logs = 1;
  check_status(g_mr.build_network(&o), "mr_build_network");
  return Rf_ScalarLogical(1);
}

SEXP c_mr_open_network(SEXP dir_s) {
  require_loaded();
  mr_network* net = NULL;
  check_status(g_mr.open_network(CHAR(STRING_ELT(dir_s, 0)), &net), "mr_open_network");
  SEXP ext = PROTECT(R_MakeExternalPtr(net, R_NilValue, R_NilValue));
  R_RegisterCFinalizerEx(ext, fin_network, TRUE);
  UNPROTECT(1);
  return ext;
}

SEXP c_mr_close_network(SEXP net_s) {
  require_loaded();
  fin_network(net_s);
  return Rf_ScalarLogical(1);
}

SEXP c_mr_network_info(SEXP net_s) {
  require_loaded();
  mr_network* net = (mr_network*)R_ExternalPtrAddr(net_s);
  mr_network_info info;
  check_status(g_mr.get_network_info(net, &info), "mr_get_network_info");
  SEXP out = PROTECT(Rf_allocVector(REALSXP, 8));
  SEXP nms = PROTECT(Rf_allocVector(STRSXP, 8));
  double* d = REAL(out);
  d[0] = (double)info.n_stops;        SET_STRING_ELT(nms, 0, Rf_mkChar("n_stops"));
  d[1] = (double)info.n_routes;       SET_STRING_ELT(nms, 1, Rf_mkChar("n_routes"));
  d[2] = (double)info.n_trips;        SET_STRING_ELT(nms, 2, Rf_mkChar("n_trips"));
  d[3] = (double)info.n_osm_ways;     SET_STRING_ELT(nms, 3, Rf_mkChar("n_osm_ways"));
  d[4] = (double)info.n_osm_nodes;    SET_STRING_ELT(nms, 4, Rf_mkChar("n_osm_nodes"));
  d[5] = (double)info.has_shapes;     SET_STRING_ELT(nms, 5, Rf_mkChar("has_shapes"));
  d[6] = (double)info.has_matches;    SET_STRING_ELT(nms, 6, Rf_mkChar("has_matches"));
  d[7] = (double)info.has_way_matches;SET_STRING_ELT(nms, 7, Rf_mkChar("has_way_matches"));
  Rf_setAttrib(out, R_NamesSymbol, nms);
  UNPROTECT(2);
  return out;
}

SEXP c_mr_prepare_destinations(SEXP net_s, SEXP lats_s, SEXP lons_s,
                               SEXP max_egress_s, SEXP n_threads_s) {
  require_loaded();
  mr_network* net = (mr_network*)R_ExternalPtrAddr(net_s);
  uint32_t n = (uint32_t)Rf_length(lats_s);
  mr_dest_options o;
  memset(&o, 0, sizeof(o));
  o.max_egress_sec = Rf_asInteger(max_egress_s);
  o.max_matching_distance_m = 25.0;
  o.pedestrian_speed_mps = 1.2f;
  o.n_threads = Rf_asInteger(n_threads_s);
  mr_destination_set* ds = NULL;
  check_status(g_mr.prepare_destinations(net, REAL(lats_s), REAL(lons_s), n, &o, &ds),
               "mr_prepare_destinations");
  SEXP ext = PROTECT(R_MakeExternalPtr(ds, R_NilValue, R_NilValue));
  R_RegisterCFinalizerEx(ext, fin_dest_set, TRUE);
  UNPROTECT(1);
  return ext;
}

SEXP c_mr_free_dest_set(SEXP ds_s) {
  require_loaded();
  fin_dest_set(ds_s);
  return Rf_ScalarLogical(1);
}

SEXP c_mr_prepare_direct_walks(SEXP net_s, SEXP olat_s, SEXP olon_s, SEXP dset_s,
                               SEXP max_direct_s, SEXP n_threads_s, SEXP save_path_s) {
  require_loaded();
  mr_network* net = (mr_network*)R_ExternalPtrAddr(net_s);
  mr_destination_set* ds = (mr_destination_set*)R_ExternalPtrAddr(dset_s);
  uint32_t n = (uint32_t)Rf_length(olat_s);
  const char* spath = Rf_isNull(save_path_s) ? NULL : CHAR(STRING_ELT(save_path_s, 0));
  mr_direct_walks* dw = NULL;
  check_status(g_mr.prepare_direct_walks(net, REAL(olat_s), REAL(olon_s), n, ds,
                                         Rf_asInteger(max_direct_s), 25.0, 1.2f,
                                         Rf_asInteger(n_threads_s), spath,
                                         NULL, NULL, &dw),
               "mr_prepare_direct_walks");
  SEXP ext = PROTECT(R_MakeExternalPtr(dw, R_NilValue, R_NilValue));
  R_RegisterCFinalizerEx(ext, fin_direct_walks, TRUE);
  UNPROTECT(1);
  return ext;
}

SEXP c_mr_open_direct_walks(SEXP path_s) {
  require_loaded();
  mr_direct_walks* dw = NULL;
  check_status(g_mr.open_direct_walks(CHAR(STRING_ELT(path_s, 0)), &dw),
               "mr_open_direct_walks");
  SEXP ext = PROTECT(R_MakeExternalPtr(dw, R_NilValue, R_NilValue));
  R_RegisterCFinalizerEx(ext, fin_direct_walks, TRUE);
  UNPROTECT(1);
  return ext;
}

SEXP c_mr_free_direct_walks(SEXP dw_s) {
  require_loaded();
  fin_direct_walks(dw_s);
  return Rf_ScalarLogical(1);
}

SEXP c_mr_matrix_acc(SEXP net_s, SEXP olat_s, SEXP olon_s, SEXP dset_s,
                     SEXP dep_unix_s, SEXP win_min_s, SEXP max_tt_s,
                     SEXP direct_mode_s, SEXP dw_s, SEXP pcts_s, SEXP cutoffs_s,
                     SEXP opp_s, SEXP n_opp_s, SEXP n_threads_s,
                     SEXP cancel_limit_s) {
  require_loaded();
  mr_network* net = (mr_network*)R_ExternalPtrAddr(net_s);
  mr_destination_set* ds = (mr_destination_set*)R_ExternalPtrAddr(dset_s);
  mr_direct_walks* dw = Rf_isNull(dw_s) ? NULL : (mr_direct_walks*)R_ExternalPtrAddr(dw_s);

  uint32_t n_orig = (uint32_t)Rf_length(olat_s);
  uint32_t n_dest = 0;
  uint64_t edges = 0, bytes = 0;
  check_status(g_mr.destination_set_stats(ds, &n_dest, &edges, &bytes), "dest_stats");

  uint32_t n_pct = (uint32_t)Rf_length(pcts_s);
  uint32_t n_cut = (uint32_t)Rf_length(cutoffs_s);
  uint32_t n_opp = (uint32_t)Rf_asInteger(n_opp_s);

  cancel_test_state cts = {Rf_asInteger(cancel_limit_s), 0};

  mr_matrix_options o;
  memset(&o, 0, sizeof(o));
  o.departure_unix_sec = (int64_t)Rf_asReal(dep_unix_s);
  o.window_minutes = Rf_asInteger(win_min_s);
  o.step_minutes = 1;
  o.max_travel_time_min = Rf_asInteger(max_tt_s);
  o.max_access_sec = 1200;
  o.max_direct_sec = 1800;
  o.max_transfers = 4;
  o.max_matching_distance_m = 25.0;
  o.pedestrian_speed_mps = 1.2f;
  o.direct_mode = (mr_direct_mode)Rf_asInteger(direct_mode_s);
  o.direct_csr = dw;
  o.percentiles = INTEGER(pcts_s);
  o.n_percentiles = n_pct;
  o.cutoffs_min = INTEGER(cutoffs_s);
  o.n_cutoffs = n_cut;
  o.decay_type = MR_DECAY_STEP;
  o.n_threads = Rf_asInteger(n_threads_s);
  if (cts.limit > 0) {
    o.cancel_fn = cancel_after_n;
    o.cancel_ud = &cts;
  }

  size_t ttm_len = (size_t)n_orig * n_dest * n_pct;
  size_t acc_len = (size_t)n_orig * n_opp * n_pct * n_cut;

  uint16_t* ttm_u16 = (uint16_t*)malloc(ttm_len * sizeof(uint16_t));
  if (!ttm_u16) Rf_error("out of memory allocating ttm buffer");

  SEXP acc_sexp = PROTECT(Rf_allocVector(REALSXP, (R_xlen_t)acc_len));
  mr_status st = g_mr.compute_matrix_acc(net, REAL(olat_s), REAL(olon_s), n_orig,
                                         ds, &o, REAL(opp_s), n_opp,
                                         ttm_u16, REAL(acc_sexp));
  if (st != MR_OK) {
    free(ttm_u16);
    UNPROTECT(1);
    check_status(st, "mr_compute_matrix_accessibility");
  }

  SEXP ttm_sexp = PROTECT(Rf_allocVector(INTSXP, (R_xlen_t)ttm_len));
  int* ti = INTEGER(ttm_sexp);
  for (size_t i = 0; i < ttm_len; ++i) {
    ti[i] = (ttm_u16[i] == 0xFFFFU) ? NA_INTEGER : (int)ttm_u16[i];
  }
  free(ttm_u16);

  SEXP res = PROTECT(Rf_allocVector(VECSXP, 2));
  SEXP nms = PROTECT(Rf_allocVector(STRSXP, 2));
  SET_VECTOR_ELT(res, 0, ttm_sexp); SET_STRING_ELT(nms, 0, Rf_mkChar("ttm"));
  SET_VECTOR_ELT(res, 1, acc_sexp); SET_STRING_ELT(nms, 1, Rf_mkChar("acc"));
  Rf_setAttrib(res, R_NamesSymbol, nms);
  UNPROTECT(4);
  return res;
}

SEXP c_mr_detailed_itins(SEXP net_s, SEXP flat_s, SEXP flon_s,
                         SEXP tlat_s, SEXP tlon_s, SEXP dep_unix_s,
                         SEXP win_min_s, SEXP n_threads_s) {
  require_loaded();
  mr_network* net = (mr_network*)R_ExternalPtrAddr(net_s);
  uint32_t n_pairs = (uint32_t)Rf_length(flat_s);

  mr_itinerary_options o;
  memset(&o, 0, sizeof(o));
  o.departure_unix_sec = (int64_t)Rf_asReal(dep_unix_s);
  o.window_minutes = Rf_asInteger(win_min_s);
  o.max_travel_time_min = 90;
  o.max_access_sec = 1200;
  o.max_egress_sec = 1200;
  o.max_direct_sec = 1800;
  o.max_transfers = 4;
  o.max_matching_distance_m = 25.0;
  o.pedestrian_speed_mps = 1.2f;
  o.include_geometry = 1;
  o.include_direct_walk = 1;
  o.n_threads = Rf_asInteger(n_threads_s);

  mr_itineraries* itins = NULL;
  check_status(g_mr.detailed_itins(net, REAL(flat_s), REAL(flon_s),
                                   REAL(tlat_s), REAL(tlon_s), n_pairs, &o, &itins),
               "mr_detailed_itineraries");
  mr_itineraries_view v;
  mr_status st = g_mr.get_itins_view(itins, &v);
  if (st != MR_OK) {
    g_mr.free_itins(itins);
    check_status(st, "mr_get_itineraries_view");
  }

  uint32_t nl = v.n_legs;
  uint32_t ni = v.n_itineraries;
  SEXP col_pair   = PROTECT(Rf_allocVector(INTSXP, nl));
  SEXP col_opt    = PROTECT(Rf_allocVector(INTSXP, nl));
  SEXP col_leg    = PROTECT(Rf_allocVector(INTSXP, nl));
  SEXP col_mode   = PROTECT(Rf_allocVector(STRSXP, nl));
  SEXP col_route  = PROTECT(Rf_allocVector(STRSXP, nl));
  SEXP col_trip   = PROTECT(Rf_allocVector(STRSXP, nl));
  SEXP col_dur    = PROTECT(Rf_allocVector(INTSXP, nl));
  SEXP col_wait   = PROTECT(Rf_allocVector(INTSXP, nl));
  SEXP col_dist   = PROTECT(Rf_allocVector(REALSXP, nl));
  SEXP col_tot    = PROTECT(Rf_allocVector(INTSXP, nl));
  SEXP col_tr     = PROTECT(Rf_allocVector(INTSXP, nl));
  SEXP col_wkb    = PROTECT(Rf_allocVector(VECSXP, nl));

  for (uint32_t i = 0; i < nl; ++i) {
    uint32_t ii = v.leg_itin_idx[i];
    INTEGER(col_pair)[i] = (int)v.itin_pair_idx[ii] + 1;
    INTEGER(col_opt)[i]  = (int)v.itin_option_idx[ii] + 1;
    INTEGER(col_leg)[i]  = (int)v.leg_idx[i] + 1;
    SET_STRING_ELT(col_mode, i, Rf_mkChar(v.leg_mode[i]));
    SET_STRING_ELT(col_route, i, Rf_mkChar(v.leg_route_short_name[i]));
    SET_STRING_ELT(col_trip, i, Rf_mkChar(v.leg_trip_id[i]));
    INTEGER(col_dur)[i]  = v.leg_duration_sec[i];
    INTEGER(col_wait)[i] = v.leg_wait_sec[i];
    REAL(col_dist)[i]    = v.leg_distance_m[i];
    INTEGER(col_tot)[i]  = v.itin_total_sec[ii];
    INTEGER(col_tr)[i]   = v.itin_n_transfers[ii];

    uint32_t wsz = v.leg_wkb_size[i];
    SEXP raw = PROTECT(Rf_allocVector(RAWSXP, wsz));
    if (wsz > 0) {
      memcpy(RAW(raw), v.wkb_bytes + v.leg_wkb_offset[i], wsz);
    }
    SET_VECTOR_ELT(col_wkb, i, raw);
    UNPROTECT(1);
  }

  SEXP itin_tot = PROTECT(Rf_allocVector(INTSXP, ni));
  SEXP itin_inveh = PROTECT(Rf_allocVector(INTSXP, ni));
  for (uint32_t i = 0; i < ni; ++i) {
    INTEGER(itin_tot)[i] = v.itin_total_sec[i];
    INTEGER(itin_inveh)[i] = v.itin_in_vehicle_sec[i];
  }
  double wkb_total = (double)v.wkb_total_bytes;

  g_mr.free_itins(itins);

  SEXP df = PROTECT(Rf_allocVector(VECSXP, 12));
  SEXP df_nms = PROTECT(Rf_allocVector(STRSXP, 12));
  const char* names[12] = {"pair_id","option","leg","mode","route","trip_id",
                           "duration_sec","wait_sec","distance_m","total_sec",
                           "n_transfers","wkb"};
  SEXP cols[12] = {col_pair,col_opt,col_leg,col_mode,col_route,col_trip,
                   col_dur,col_wait,col_dist,col_tot,col_tr,col_wkb};
  for (int k = 0; k < 12; ++k) {
    SET_VECTOR_ELT(df, k, cols[k]);
    SET_STRING_ELT(df_nms, k, Rf_mkChar(names[k]));
  }
  Rf_setAttrib(df, R_NamesSymbol, df_nms);

  SEXP out = PROTECT(Rf_allocVector(VECSXP, 4));
  SEXP out_nms = PROTECT(Rf_allocVector(STRSXP, 4));
  SET_VECTOR_ELT(out, 0, df);                       SET_STRING_ELT(out_nms, 0, Rf_mkChar("legs"));
  SET_VECTOR_ELT(out, 1, itin_tot);                 SET_STRING_ELT(out_nms, 1, Rf_mkChar("itin_total_sec"));
  SET_VECTOR_ELT(out, 2, itin_inveh);               SET_STRING_ELT(out_nms, 2, Rf_mkChar("itin_in_vehicle_sec"));
  SET_VECTOR_ELT(out, 3, Rf_ScalarReal(wkb_total)); SET_STRING_ELT(out_nms, 3, Rf_mkChar("wkb_total_bytes"));
  Rf_setAttrib(out, R_NamesSymbol, out_nms);

  UNPROTECT(18);
  return out;
}

static const R_CallMethodDef CallEntries[] = {
  {"c_mr_load", (DL_FUNC)&c_mr_load, 1},
  {"c_mr_unload", (DL_FUNC)&c_mr_unload, 0},
  {"c_mr_build_network", (DL_FUNC)&c_mr_build_network, 7},
  {"c_mr_open_network", (DL_FUNC)&c_mr_open_network, 1},
  {"c_mr_close_network", (DL_FUNC)&c_mr_close_network, 1},
  {"c_mr_network_info", (DL_FUNC)&c_mr_network_info, 1},
  {"c_mr_prepare_destinations", (DL_FUNC)&c_mr_prepare_destinations, 5},
  {"c_mr_free_dest_set", (DL_FUNC)&c_mr_free_dest_set, 1},
  {"c_mr_prepare_direct_walks", (DL_FUNC)&c_mr_prepare_direct_walks, 7},
  {"c_mr_open_direct_walks", (DL_FUNC)&c_mr_open_direct_walks, 1},
  {"c_mr_free_direct_walks", (DL_FUNC)&c_mr_free_direct_walks, 1},
  {"c_mr_matrix_acc", (DL_FUNC)&c_mr_matrix_acc, 15},
  {"c_mr_detailed_itins", (DL_FUNC)&c_mr_detailed_itins, 8},
  {NULL, NULL, 0}
};

void R_init_motis_r_shim(DllInfo* dll) {
  R_registerRoutines(dll, NULL, CallEntries, NULL, NULL);
  R_useDynamicSymbols(dll, FALSE);
}
