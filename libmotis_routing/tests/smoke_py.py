#!/usr/bin/env python3
"""Cross-platform Python (ctypes, stdlib-only) smoke test for libmotis_routing.

Tests all 4 analytical operations + error handling + cooperative cancellation +
clean Windows mmap unmap (directory delete) + explicit DLL unload on Windows.
"""

import array
import csv
import ctypes
import io
import json
import os
import platform
import shutil
import struct
import sys
import time
import zipfile
from pathlib import Path

c_void_p = ctypes.c_void_p
c_char_p = ctypes.c_char_p
c_int32 = ctypes.c_int32
c_uint32 = ctypes.c_uint32
c_int64 = ctypes.c_int64
c_uint64 = ctypes.c_uint64
c_uint16 = ctypes.c_uint16
c_uint8 = ctypes.c_uint8
c_float = ctypes.c_float
c_double = ctypes.c_double
CANCEL_CB = ctypes.CFUNCTYPE(ctypes.c_int, c_void_p)


class MRBuildOptions(ctypes.Structure):
    _fields_ = [
        ("osm_pbf_path", c_char_p),
        ("gtfs_path", c_char_p),
        ("out_dir", c_char_p),
        ("first_day", c_char_p),
        ("num_days", c_int32),
        ("with_shapes", c_int32),
        ("osr_footpaths", c_int32),
        ("max_matching_distance_m", c_double),
        ("silence_logs", c_int32),
    ]


class MRNetworkInfo(ctypes.Structure):
    _fields_ = [
        ("n_stops", c_uint64),
        ("n_routes", c_uint64),
        ("n_trips", c_uint64),
        ("n_osm_ways", c_uint64),
        ("n_osm_nodes", c_uint64),
        ("interval_from_unix_sec", c_int64),
        ("interval_to_unix_sec", c_int64),
        ("has_timetable", c_int32),
        ("has_osr", c_int32),
        ("has_shapes", c_int32),
        ("has_matches", c_int32),
        ("has_way_matches", c_int32),
    ]


class MRDestOptions(ctypes.Structure):
    _fields_ = [
        ("max_egress_sec", c_int32),
        ("max_matching_distance_m", c_double),
        ("pedestrian_speed_mps", c_float),
        ("n_threads", c_int32),
        ("cancel_fn", CANCEL_CB),
        ("cancel_ud", c_void_p),
    ]


class MRMatrixOptions(ctypes.Structure):
    _fields_ = [
        ("departure_unix_sec", c_int64),
        ("window_minutes", c_int32),
        ("step_minutes", c_int32),
        ("max_travel_time_min", c_int32),
        ("max_access_sec", c_int32),
        ("max_direct_sec", c_int32),
        ("max_transfers", c_int32),
        ("max_matching_distance_m", c_double),
        ("pedestrian_speed_mps", c_float),
        ("direct_mode", c_int32),
        ("direct_csr", c_void_p),
        ("percentiles", ctypes.POINTER(c_int32)),
        ("n_percentiles", c_uint32),
        ("cutoffs_min", ctypes.POINTER(c_int32)),
        ("n_cutoffs", c_uint32),
        ("decay_type", c_int32),
        ("decay_value", c_double),
        ("n_threads", c_int32),
        ("cancel_fn", CANCEL_CB),
        ("cancel_ud", c_void_p),
    ]


class MRItineraryOptions(ctypes.Structure):
    _fields_ = [
        ("departure_unix_sec", c_int64),
        ("window_minutes", c_int32),
        ("max_travel_time_min", c_int32),
        ("max_access_sec", c_int32),
        ("max_egress_sec", c_int32),
        ("max_direct_sec", c_int32),
        ("max_transfers", c_int32),
        ("max_matching_distance_m", c_double),
        ("pedestrian_speed_mps", c_float),
        ("include_geometry", c_int32),
        ("include_direct_walk", c_int32),
        ("n_threads", c_int32),
        ("cancel_fn", CANCEL_CB),
        ("cancel_ud", c_void_p),
    ]


class MRItinerariesView(ctypes.Structure):
    _fields_ = [
        ("n_itineraries", c_uint32),
        ("itin_pair_idx", ctypes.POINTER(c_uint32)),
        ("itin_option_idx", ctypes.POINTER(c_uint32)),
        ("itin_dep_unix_sec", ctypes.POINTER(c_int64)),
        ("itin_arr_unix_sec", ctypes.POINTER(c_int64)),
        ("itin_total_sec", ctypes.POINTER(c_int32)),
        ("itin_walk_sec", ctypes.POINTER(c_int32)),
        ("itin_wait_sec", ctypes.POINTER(c_int32)),
        ("itin_in_vehicle_sec", ctypes.POINTER(c_int32)),
        ("itin_total_dist_m", ctypes.POINTER(c_double)),
        ("itin_n_transfers", ctypes.POINTER(c_int32)),
        ("itin_leg_offset", ctypes.POINTER(c_uint32)),
        ("itin_leg_count", ctypes.POINTER(c_uint32)),
        ("n_legs", c_uint32),
        ("leg_itin_idx", ctypes.POINTER(c_uint32)),
        ("leg_idx", ctypes.POINTER(c_uint32)),
        ("leg_mode", ctypes.POINTER(c_char_p)),
        ("leg_from_stop_id", ctypes.POINTER(c_char_p)),
        ("leg_to_stop_id", ctypes.POINTER(c_char_p)),
        ("leg_route_id", ctypes.POINTER(c_char_p)),
        ("leg_route_short_name", ctypes.POINTER(c_char_p)),
        ("leg_trip_id", ctypes.POINTER(c_char_p)),
        ("leg_dep_unix_sec", ctypes.POINTER(c_int64)),
        ("leg_arr_unix_sec", ctypes.POINTER(c_int64)),
        ("leg_duration_sec", ctypes.POINTER(c_int32)),
        ("leg_wait_sec", ctypes.POINTER(c_int32)),
        ("leg_distance_m", ctypes.POINTER(c_double)),
        ("leg_geom_pt_offset", ctypes.POINTER(c_uint32)),
        ("leg_geom_pt_count", ctypes.POINTER(c_uint32)),
        ("leg_wkb_offset", ctypes.POINTER(c_uint64)),
        ("leg_wkb_size", ctypes.POINTER(c_uint32)),
        ("n_geom_pts", c_uint64),
        ("geom_lats", ctypes.POINTER(c_double)),
        ("geom_lons", ctypes.POINTER(c_double)),
        ("wkb_total_bytes", c_uint64),
        ("wkb_bytes", ctypes.POINTER(c_uint8)),
    ]


def bind_lib(lib_path: Path):
    lib = ctypes.CDLL(str(lib_path))
    lib.mr_version.restype = c_char_p
    lib.mr_last_error.restype = c_char_p
    lib.mr_build_network.argtypes = [ctypes.POINTER(MRBuildOptions)]
    lib.mr_build_network.restype = c_int32
    lib.mr_open_network.argtypes = [c_char_p, ctypes.POINTER(c_void_p)]
    lib.mr_open_network.restype = c_int32
    lib.mr_close_network.argtypes = [c_void_p]
    lib.mr_get_network_info.argtypes = [c_void_p, ctypes.POINTER(MRNetworkInfo)]
    lib.mr_get_network_info.restype = c_int32
    lib.mr_prepare_destinations.argtypes = [
        c_void_p, ctypes.POINTER(c_double), ctypes.POINTER(c_double), c_uint32,
        ctypes.POINTER(MRDestOptions), ctypes.POINTER(c_void_p),
    ]
    lib.mr_prepare_destinations.restype = c_int32
    lib.mr_free_destination_set.argtypes = [c_void_p]
    lib.mr_destination_set_stats.argtypes = [
        c_void_p, ctypes.POINTER(c_uint32), ctypes.POINTER(c_uint64), ctypes.POINTER(c_uint64),
    ]
    lib.mr_destination_set_stats.restype = c_int32
    lib.mr_prepare_direct_walks.argtypes = [
        c_void_p, ctypes.POINTER(c_double), ctypes.POINTER(c_double), c_uint32,
        c_void_p, c_int32, c_double, c_float, c_int32, c_char_p,
        CANCEL_CB, c_void_p, ctypes.POINTER(c_void_p),
    ]
    lib.mr_prepare_direct_walks.restype = c_int32
    lib.mr_open_direct_walks.argtypes = [c_char_p, ctypes.POINTER(c_void_p)]
    lib.mr_open_direct_walks.restype = c_int32
    lib.mr_free_direct_walks.argtypes = [c_void_p]
    lib.mr_direct_walks_stats.argtypes = [
        c_void_p, ctypes.POINTER(c_uint32), ctypes.POINTER(c_uint32),
        ctypes.POINTER(c_uint64), ctypes.POINTER(c_uint64), ctypes.POINTER(c_int32),
    ]
    lib.mr_direct_walks_stats.restype = c_int32
    lib.mr_compute_matrix_accessibility.argtypes = [
        c_void_p, ctypes.POINTER(c_double), ctypes.POINTER(c_double), c_uint32,
        c_void_p, ctypes.POINTER(MRMatrixOptions),
        ctypes.POINTER(c_double), c_uint32,
        ctypes.POINTER(c_uint16), ctypes.POINTER(c_double),
    ]
    lib.mr_compute_matrix_accessibility.restype = c_int32
    lib.mr_street_matrix.argtypes = [
        c_void_p, ctypes.POINTER(c_double), ctypes.POINTER(c_double), c_uint32,
        ctypes.POINTER(c_double), ctypes.POINTER(c_double), c_uint32,
        c_int32, c_int32, c_double, c_float, c_int32,
        CANCEL_CB, c_void_p, ctypes.POINTER(c_int32), ctypes.POINTER(c_double),
    ]
    lib.mr_street_matrix.restype = c_int32
    lib.mr_detailed_itineraries.argtypes = [
        c_void_p, ctypes.POINTER(c_double), ctypes.POINTER(c_double),
        ctypes.POINTER(c_double), ctypes.POINTER(c_double), c_uint32,
        ctypes.POINTER(MRItineraryOptions), ctypes.POINTER(c_void_p),
    ]
    lib.mr_detailed_itineraries.restype = c_int32
    lib.mr_get_itineraries_view.argtypes = [c_void_p, ctypes.POINTER(MRItinerariesView)]
    lib.mr_get_itineraries_view.restype = c_int32
    lib.mr_free_itineraries.argtypes = [c_void_p]
    return lib


def check(lib, rc, label):
    if rc != 0:
        err = lib.mr_last_error()
        msg = err.decode("utf-8", errors="replace") if err else ""
        raise RuntimeError(f"{label} failed (rc={rc}): {msg}")


def write_synthetic_gtfs(gtfs_zip_path: Path):
    """Create a tiny valid GTFS zip aligned to deps/osr/test/darmstadt-willy-luisenplatz-highway-busway.osm.pbf."""
    agency = "agency_id,agency_name,agency_url,agency_timezone\nA1,Test Transit,https://example.org,UTC\n"
    stops = (
        "stop_id,stop_name,stop_lat,stop_lon\n"
        "S1,Luisenplatz South,49.873069,8.651288\n"
        "S2,Mid Corridor,49.874558,8.651003\n"
        "S3,Willy-Brandt-Platz,49.876042,8.650119\n"
    )
    routes = (
        "route_id,agency_id,route_short_name,route_long_name,route_type\n"
        "R1,A1,B1,South-North Bus,3\n"
        "R2,A1,B2,North-South Bus,3\n"
    )
    calendar = (
        "service_id,monday,tuesday,wednesday,thursday,friday,saturday,sunday,start_date,end_date\n"
        "DAILY,1,1,1,1,1,1,1,20261001,20261031\n"
    )

    shape_pts_nb = [
        (49.873069, 8.651288),
        (49.873237, 8.651378),
        (49.873421, 8.651390),
        (49.874034, 8.651176),
        (49.874558, 8.651003),
        (49.875263, 8.650774),
        (49.875802, 8.650606),
        (49.876022, 8.650454),
        (49.876042, 8.650119),
    ]
    shape_pts_sb = list(reversed(shape_pts_nb))

    shapes_lines = ["shape_id,shape_pt_lat,shape_pt_lon,shape_pt_sequence"]
    for idx, (lat, lon) in enumerate(shape_pts_nb, 1):
        shapes_lines.append(f"SH_NB,{lat:.6f},{lon:.6f},{idx}")
    for idx, (lat, lon) in enumerate(shape_pts_sb, 1):
        shapes_lines.append(f"SH_SB,{lat:.6f},{lon:.6f},{idx}")

    trips_lines = ["route_id,service_id,trip_id,shape_id"]
    st_lines = ["trip_id,arrival_time,departure_time,stop_id,stop_sequence"]

    def fmt_t(total_min):
        h = total_min // 60
        m = total_min % 60
        return f"{h:02d}:{m:02d}:00"

    # Departures every 5 minutes from 06:00 to 09:00 UTC
    for t_min in range(360, 541, 5):
        tid_nb = f"T_NB_{t_min}"
        trips_lines.append(f"R1,DAILY,{tid_nb},SH_NB")
        st_lines.append(f"{tid_nb},{fmt_t(t_min)},{fmt_t(t_min)},S1,1")
        st_lines.append(f"{tid_nb},{fmt_t(t_min + 1)},{fmt_t(t_min + 1)},S2,2")
        st_lines.append(f"{tid_nb},{fmt_t(t_min + 2)},{fmt_t(t_min + 2)},S3,3")

        tid_sb = f"T_SB_{t_min}"
        trips_lines.append(f"R2,DAILY,{tid_sb},SH_SB")
        st_lines.append(f"{tid_sb},{fmt_t(t_min)},{fmt_t(t_min)},S3,1")
        st_lines.append(f"{tid_sb},{fmt_t(t_min + 1)},{fmt_t(t_min + 1)},S2,2")
        st_lines.append(f"{tid_sb},{fmt_t(t_min + 2)},{fmt_t(t_min + 2)},S1,3")

    with zipfile.ZipFile(gtfs_zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("agency.txt", agency)
        zf.writestr("stops.txt", stops)
        zf.writestr("routes.txt", routes)
        zf.writestr("calendar.txt", calendar)
        zf.writestr("shapes.txt", "\n".join(shapes_lines) + "\n")
        zf.writestr("trips.txt", "\n".join(trips_lines) + "\n")
        zf.writestr("stop_times.txt", "\n".join(st_lines) + "\n")


def c_arr(ctype, values):
    return (ctype * len(values))(*values)


def main():
    if len(sys.argv) < 4:
        print(f"Usage: {sys.argv[0]} <lib_path> <osm_pbf_path> <work_dir>", file=sys.stderr)
        sys.exit(2)

    lib_path = Path(sys.argv[1]).resolve()
    osm_pbf = Path(sys.argv[2]).resolve()
    work_dir = Path(sys.argv[3]).resolve()
    work_dir.mkdir(parents=True, exist_ok=True)

    gtfs_zip = work_dir / "synthetic_gtfs.zip"
    write_synthetic_gtfs(gtfs_zip)

    net_dir = work_dir / "net-py"
    net_dir_tmp = work_dir / "net-py-delete-test"
    dw_path = work_dir / "direct-py.mrdw"
    n_threads = int(os.environ.get("SMOKE_THREADS", "2"))

    lib = bind_lib(lib_path)
    ver = lib.mr_version().decode("utf-8")
    print(f"Python {sys.version.split()[0]} ({platform.system()} {platform.machine()}) | libmotis_routing {ver} | threads={n_threads}")

    # --- Op 1: Build network ---
    bopts = MRBuildOptions(
        osm_pbf_path=str(osm_pbf).encode("utf-8"),
        gtfs_path=str(gtfs_zip).encode("utf-8"),
        out_dir=str(net_dir).encode("utf-8"),
        first_day=b"2026-10-12",
        num_days=7,
        with_shapes=1,
        osr_footpaths=1,
        max_matching_distance_m=25.0,
        silence_logs=1,
    )
    t0 = time.perf_counter()
    check(lib, lib.mr_build_network(ctypes.byref(bopts)), "mr_build_network")
    t_build = time.perf_counter() - t0
    print(f"[Py Op 1] mr_build_network: {t_build:.3f}s")

    # Also build a throwaway copy to test clean mmap close + directory delete on Windows
    bopts_tmp = MRBuildOptions(
        osm_pbf_path=str(osm_pbf).encode("utf-8"),
        gtfs_path=str(gtfs_zip).encode("utf-8"),
        out_dir=str(net_dir_tmp).encode("utf-8"),
        first_day=b"2026-10-12",
        num_days=7,
        with_shapes=1,
        osr_footpaths=1,
        max_matching_distance_m=25.0,
        silence_logs=1,
    )
    check(lib, lib.mr_build_network(ctypes.byref(bopts_tmp)), "mr_build_network(tmp)")

    # --- Op 2: Open / info / 5x cycle / close + delete file-lock check ---
    net_tmp = c_void_p()
    check(lib, lib.mr_open_network(str(net_dir_tmp).encode("utf-8"), ctypes.byref(net_tmp)), "open_tmp")
    lib.mr_close_network(net_tmp)
    shutil.rmtree(net_dir_tmp)
    assert not net_dir_tmp.exists(), "Failed to delete network directory after mr_close_network (file lock leak!)"
    print("[Py Op 2a] mr_close_network + shutil.rmtree (Windows mmap lock check): PASS")

    for _ in range(5):
        h = c_void_p()
        check(lib, lib.mr_open_network(str(net_dir).encode("utf-8"), ctypes.byref(h)), "open_cycle")
        lib.mr_close_network(h)

    net = c_void_p()
    t0 = time.perf_counter()
    check(lib, lib.mr_open_network(str(net_dir).encode("utf-8"), ctypes.byref(net)), "mr_open_network")
    t_open = time.perf_counter() - t0
    info = MRNetworkInfo()
    check(lib, lib.mr_get_network_info(net, ctypes.byref(info)), "mr_get_network_info")
    print(
        f"[Py Op 2b] mr_open_network: {t_open*1000:.2f} ms | stops={info.n_stops} "
        f"routes={info.n_routes} trips={info.n_trips} ways={info.n_osm_ways} "
        f"nodes={info.n_osm_nodes} shapes={info.has_shapes} matches={info.has_matches} "
        f"way_matches={info.has_way_matches}"
    )
    assert info.n_stops >= 3
    assert info.n_routes >= 2
    assert info.n_trips > 0
    assert info.n_osm_ways > 0
    assert info.has_shapes == 1
    assert info.has_matches == 1
    assert info.has_way_matches == 1

    # --- Op 3: Destinations + 2-mode direct walks + TTM + Accessibility ---
    # 4 points along the corridor (near S1, S2, S3, and an offset street point)
    o_lats = [49.873069, 49.873421, 49.874558, 49.876042]
    o_lons = [8.651288,  8.651390,  8.651003,  8.650119]
    d_lats = [49.873069, 49.874034, 49.874558, 49.875802, 49.876042]
    d_lons = [8.651288,  8.651176,  8.651003,  8.650606,  8.650119]
    opp_flat = [100.0, 200.0, 300.0, 400.0, 500.0, 10.0, 20.0, 30.0, 40.0, 50.0]

    n_orig = len(o_lats)
    n_dest = len(d_lats)
    n_opp = 2

    c_o_lat = c_arr(c_double, o_lats)
    c_o_lon = c_arr(c_double, o_lons)
    c_d_lat = c_arr(c_double, d_lats)
    c_d_lon = c_arr(c_double, d_lons)
    c_opp = c_arr(c_double, opp_flat)

    dopts = MRDestOptions(
        max_egress_sec=1200,
        max_matching_distance_m=25.0,
        pedestrian_speed_mps=1.2,
        n_threads=n_threads,
        cancel_fn=CANCEL_CB(0),
        cancel_ud=None,
    )
    dset = c_void_p()
    check(lib, lib.mr_prepare_destinations(net, c_d_lat, c_d_lon, n_dest, ctypes.byref(dopts), ctypes.byref(dset)), "mr_prepare_destinations")
    dn, dedges, dbytes = c_uint32(), c_uint64(), c_uint64()
    check(lib, lib.mr_destination_set_stats(dset, ctypes.byref(dn), ctypes.byref(dedges), ctypes.byref(dbytes)), "dest_stats")
    assert dn.value == n_dest and dedges.value > 0

    dw = c_void_p()
    check(lib, lib.mr_prepare_direct_walks(
        net, c_o_lat, c_o_lon, n_orig, dset, 1800, 25.0, 1.2, n_threads,
        str(dw_path).encode("utf-8"), CANCEL_CB(0), None, ctypes.byref(dw),
    ), "mr_prepare_direct_walks")
    lib.mr_free_direct_walks(dw)

    dw_mm = c_void_p()
    check(lib, lib.mr_open_direct_walks(str(dw_path).encode("utf-8"), ctypes.byref(dw_mm)), "mr_open_direct_walks")
    dw_no, dw_nd, dw_ne, dw_nb, dw_ismm = c_uint32(), c_uint32(), c_uint64(), c_uint64(), c_int32()
    check(lib, lib.mr_direct_walks_stats(dw_mm, ctypes.byref(dw_no), ctypes.byref(dw_nd), ctypes.byref(dw_ne), ctypes.byref(dw_nb), ctypes.byref(dw_ismm)), "dw_stats")
    assert dw_ismm.value == 1

    # 2026-10-14 06:00:00 UTC = 1791957600
    dep_unix = 1791957600
    pcts = [25, 50, 75]
    cutoffs = [5, 10, 15, 30]
    c_pcts = c_arr(c_int32, pcts)
    c_cutoffs = c_arr(c_int32, cutoffs)

    ttm_len = n_orig * n_dest * len(pcts)
    acc_len = n_orig * n_opp * len(pcts) * len(cutoffs)
    ttm_csr = (c_uint16 * ttm_len)()
    acc_csr = (c_double * acc_len)()
    ttm_otf = (c_uint16 * ttm_len)()
    acc_otf = (c_double * acc_len)()

    mopts_csr = MRMatrixOptions(
        departure_unix_sec=dep_unix, window_minutes=30, step_minutes=1,
        max_travel_time_min=30, max_access_sec=1200, max_direct_sec=1800,
        max_transfers=4, max_matching_distance_m=25.0, pedestrian_speed_mps=1.2,
        direct_mode=2, direct_csr=dw_mm,
        percentiles=c_pcts, n_percentiles=len(pcts),
        cutoffs_min=c_cutoffs, n_cutoffs=len(cutoffs),
        decay_type=0, decay_value=0.0, n_threads=n_threads,
        cancel_fn=CANCEL_CB(0), cancel_ud=None,
    )
    check(lib, lib.mr_compute_matrix_accessibility(
        net, c_o_lat, c_o_lon, n_orig, dset, ctypes.byref(mopts_csr),
        c_opp, n_opp, ttm_csr, acc_csr,
    ), "mr_compute_matrix_accessibility(CSR)")

    mopts_otf = MRMatrixOptions(
        departure_unix_sec=dep_unix, window_minutes=30, step_minutes=1,
        max_travel_time_min=30, max_access_sec=1200, max_direct_sec=1800,
        max_transfers=4, max_matching_distance_m=25.0, pedestrian_speed_mps=1.2,
        direct_mode=1, direct_csr=None,
        percentiles=c_pcts, n_percentiles=len(pcts),
        cutoffs_min=c_cutoffs, n_cutoffs=len(cutoffs),
        decay_type=0, decay_value=0.0, n_threads=n_threads,
        cancel_fn=CANCEL_CB(0), cancel_ud=None,
    )
    check(lib, lib.mr_compute_matrix_accessibility(
        net, c_o_lat, c_o_lon, n_orig, dset, ctypes.byref(mopts_otf),
        c_opp, n_opp, ttm_otf, acc_otf,
    ), "mr_compute_matrix_accessibility(OTF)")

    ttm_csr_list = list(ttm_csr)
    ttm_otf_list = list(ttm_otf)
    acc_csr_list = list(acc_csr)
    acc_otf_list = list(acc_otf)
    assert ttm_csr_list == ttm_otf_list, "CSR vs OTF TTM mismatch!"
    assert acc_csr_list == acc_otf_list, "CSR vs OTF accessibility mismatch!"

    reached_vals = [v for v in ttm_csr_list if v < 0xFFFF]
    assert len(reached_vals) > 0, "No TTM cells reached!"
    acc_sum = sum(acc_csr_list)
    assert acc_sum > 0.0, "Zero accessibility!"
    print(f"[Py Op 3] TTM+Acc CSR==OTF=True | egress_edges={dedges.value} | dw_edges={dw_ne.value} | reached={len(reached_vals)}/{ttm_len} | ttm_sum={sum(reached_vals)} | acc_sum={acc_sum:.1f}")

    # Street matrix check (WALK)
    st_sec = (c_int32 * (n_orig * n_dest))()
    st_dist = (c_double * (n_orig * n_dest))()
    check(lib, lib.mr_street_matrix(
        net, c_o_lat, c_o_lon, n_orig, c_d_lat, c_d_lon, n_dest,
        0, 1800, 25.0, 1.2, n_threads, CANCEL_CB(0), None, st_sec, st_dist,
    ), "mr_street_matrix(WALK)")
    st_reached = sum(1 for x in st_sec if x >= 0)
    assert st_reached > 0
    print(f"[Py Op 3d] WALK street matrix: reached={st_reached}/{n_orig*n_dest}")

    # --- Op 4: Detailed itineraries (with geometry + WKB validation) ---
    pair_f_lat = c_arr(c_double, [49.873069, 49.876042])
    pair_f_lon = c_arr(c_double, [8.651288,  8.650119])
    pair_t_lat = c_arr(c_double, [49.876042, 49.873069])
    pair_t_lon = c_arr(c_double, [8.650119,  8.651288])
    iopts = MRItineraryOptions(
        departure_unix_sec=dep_unix, window_minutes=15,
        max_travel_time_min=30, max_access_sec=1200, max_egress_sec=1200,
        max_direct_sec=1800, max_transfers=4, max_matching_distance_m=25.0,
        pedestrian_speed_mps=1.2, include_geometry=1, include_direct_walk=1,
        n_threads=n_threads, cancel_fn=CANCEL_CB(0), cancel_ud=None,
    )
    itins = c_void_p()
    check(lib, lib.mr_detailed_itineraries(
        net, pair_f_lat, pair_f_lon, pair_t_lat, pair_t_lon, 2,
        ctypes.byref(iopts), ctypes.byref(itins),
    ), "mr_detailed_itineraries")
    view = MRItinerariesView()
    check(lib, lib.mr_get_itineraries_view(itins, ctypes.byref(view)), "mr_get_itineraries_view")

    assert view.n_itineraries > 0 and view.n_legs > 0
    wkb_raw = ctypes.string_at(view.wkb_bytes, view.wkb_total_bytes)
    n_transit_legs = 0
    n_shaped_legs = 0
    for li in range(view.n_legs):
        mode = view.leg_mode[li].decode("utf-8")
        w_off = view.leg_wkb_offset[li]
        w_sz = view.leg_wkb_size[li]
        n_pts = view.leg_geom_pt_count[li]
        assert w_sz == 9 + 16 * n_pts, f"WKB size mismatch on leg {li}"
        if w_sz >= 9:
            bo, wtype, wpts = struct.unpack("<BII", wkb_raw[w_off:w_off + 9])
            assert bo == 1 and wtype == 2 and wpts == n_pts
        if mode != "WALK":
            n_transit_legs += 1
            if n_pts > 2:
                n_shaped_legs += 1

    assert n_transit_legs > 0, "Expected at least one transit leg!"
    assert n_shaped_legs > 0, "Expected GTFS shape points (>2) on transit leg!"
    itin_total_sum = sum(view.itin_total_sec[i] for i in range(view.n_itineraries))
    itin_inveh_sum = sum(view.itin_in_vehicle_sec[i] for i in range(view.n_itineraries))
    wkb_total_bytes = int(view.wkb_total_bytes)
    print(
        f"[Py Op 4] mr_detailed_itineraries: itins={view.n_itineraries} legs={view.n_legs} "
        f"(transit={n_transit_legs}, shaped_gtfs={n_shaped_legs}) wkb_bytes={wkb_total_bytes}"
    )

    # Write reference checksums for exact R parity check
    with open(work_dir / "py_checksums.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow([
            "ttm_reached_count", "ttm_sum_reached", "acc_sum",
            "n_itineraries", "n_legs", "itin_total_sum", "itin_inveh_sum", "wkb_total_bytes",
        ])
        w.writerow([
            len(reached_vals), sum(reached_vals), f"{acc_sum:.6f}",
            int(view.n_itineraries), int(view.n_legs), int(itin_total_sum), int(itin_inveh_sum), wkb_total_bytes,
        ])

    lib.mr_free_itineraries(itins)

    # --- Op 5: Error handling & cooperative cancel ---
    bad_net = c_void_p()
    rc_bad = lib.mr_open_network(b"/nonexistent/motis/smoke/dir", ctypes.byref(bad_net))
    assert rc_bad == 2 and len(lib.mr_last_error()) > 0

    calls = [0]
    def cancel_after_2(_ud):
        calls[0] += 1
        return 1 if calls[0] >= 2 else 0

    cancel_cb = CANCEL_CB(cancel_after_2)
    mopts_cancel = MRMatrixOptions(
        departure_unix_sec=dep_unix, window_minutes=30, step_minutes=1,
        max_travel_time_min=30, max_access_sec=1200, max_direct_sec=1800,
        max_transfers=4, max_matching_distance_m=25.0, pedestrian_speed_mps=1.2,
        direct_mode=2, direct_csr=dw_mm,
        percentiles=c_pcts, n_percentiles=len(pcts),
        cutoffs_min=c_cutoffs, n_cutoffs=len(cutoffs),
        decay_type=0, decay_value=0.0, n_threads=1,
        cancel_fn=cancel_cb, cancel_ud=None,
    )
    rc_cancel = lib.mr_compute_matrix_accessibility(
        net, c_o_lat, c_o_lon, n_orig, dset, ctypes.byref(mopts_cancel),
        c_opp, n_opp, ttm_csr, acc_csr,
    )
    assert rc_cancel == 4, f"Expected MR_ERR_CANCELLED (4), got {rc_cancel}"
    print(f"[Py Op 5] Error handling (rc={rc_bad}) & cooperative cancel (rc={rc_cancel}): PASS")

    # Clean release of all handles before optional FreeLibrary
    lib.mr_free_direct_walks(dw_mm)
    lib.mr_free_destination_set(dset)
    lib.mr_close_network(net)

    # Verify direct-walk mmap file can be deleted cleanly on Windows
    dw_path.unlink()
    assert not dw_path.exists()

    # Explicit Windows DLL unload test in Python too
    if sys.platform == "win32":
        import _ctypes
        _ctypes.FreeLibrary(lib._handle)
        print("[Py Op 6] Windows _ctypes.FreeLibrary(libmotis_routing.dll): PASS")

    print("PYTHON_SMOKE_ALL_PASS")


if __name__ == "__main__":
    main()
