#!/usr/bin/env Rscript
# Cross-platform R (.Call + LoadLibraryW/dlopen C11 shim) end-to-end smoke test
# Specifically verifies Windows MSVC 14.44 DLL <-> Rtools MinGW-w64 R load,
# full 4-op execution, mmap unmap (directory delete), FreeLibrary unload,
# reload/unload cycle, and clean process exit.

args <- commandArgs(trailingOnly = TRUE)
if (length(args) < 4) {
  stop("Usage: Rscript smoke_r.R <shim_lib> <motis_lib> <osm_pbf> <work_dir>")
}

shim_path  <- normalizePath(args[1], mustWork = TRUE)
motis_path <- normalizePath(args[2], mustWork = TRUE)
osm_pbf    <- normalizePath(args[3], mustWork = TRUE)
work_dir   <- normalizePath(args[4], mustWork = TRUE)
gtfs_zip   <- file.path(work_dir, "synthetic_gtfs.zip")
stopifnot(file.exists(gtfs_zip))

n_threads <- as.integer(Sys.getenv("SMOKE_THREADS", "2"))

dyn.load(shim_path)
ver <- .Call("c_mr_load", motis_path)
cat(sprintf("R %s (%s) | libmotis_routing %s | threads=%d\n",
            R.version.string, .Platform$OS.type, ver, n_threads))

# --- Op 1: mr_build_network ---
net_dir_r <- file.path(work_dir, "net-r")
if (dir.exists(net_dir_r)) unlink(net_dir_r, recursive = TRUE, force = TRUE)
dir.create(net_dir_r, recursive = TRUE, showWarnings = FALSE)

t0 <- proc.time()[["elapsed"]]
ok <- .Call("c_mr_build_network", osm_pbf, gtfs_zip, net_dir_r,
            "2026-10-12", 7L, 1L, 1L)
t_build <- proc.time()[["elapsed"]] - t0
stopifnot(isTRUE(ok))
cat(sprintf("[R Op 1] mr_build_network: %.3fs\n", t_build))

# --- Op 2: mr_open_network + info + 5x GC cycle ---
net <- .Call("c_mr_open_network", net_dir_r)
info <- .Call("c_mr_network_info", net)
cat(sprintf("[R Op 2] mr_open_network: stops=%.0f routes=%.0f trips=%.0f ways=%.0f shapes=%.0f matches=%.0f way_matches=%.0f\n",
            info[["n_stops"]], info[["n_routes"]], info[["n_trips"]], info[["n_osm_ways"]],
            info[["has_shapes"]], info[["has_matches"]], info[["has_way_matches"]]))
stopifnot(info[["n_stops"]] >= 3, info[["n_routes"]] >= 2, info[["n_trips"]] > 0,
          info[["n_osm_ways"]] > 0, info[["has_shapes"]] == 1)
.Call("c_mr_close_network", net)
rm(net); invisible(gc())

for (i in 1:5) {
  h <- .Call("c_mr_open_network", net_dir_r)
  rm(h)
}
invisible(gc())

# Re-open for Ops 3 & 4
net <- .Call("c_mr_open_network", net_dir_r)

o_lat <- as.double(c(49.873069, 49.873421, 49.874558, 49.876042))
o_lon <- as.double(c(8.651288,  8.651390,  8.651003,  8.650119))
d_lat <- as.double(c(49.873069, 49.874034, 49.874558, 49.875802, 49.876042))
d_lon <- as.double(c(8.651288,  8.651176,  8.651003,  8.650606,  8.650119))
opp_flat <- as.double(c(100, 200, 300, 400, 500, 10, 20, 30, 40, 50))

# --- Op 3: Destinations + direct-walk binary CSR mmap + TTM & Accessibility ---
dset <- .Call("c_mr_prepare_destinations", net, d_lat, d_lon, 1200L, n_threads)
dw_path <- file.path(work_dir, "direct-r.mrdw")
dw_tmp <- .Call("c_mr_prepare_direct_walks", net, o_lat, o_lon, dset, 1800L, n_threads, dw_path)
.Call("c_mr_free_direct_walks", dw_tmp)
rm(dw_tmp); invisible(gc())

dw_mm <- .Call("c_mr_open_direct_walks", dw_path)

dep_unix <- 1791957600.0
pcts <- as.integer(c(25L, 50L, 75L))
cutoffs <- as.integer(c(5L, 10L, 15L, 30L))

res_csr <- .Call("c_mr_matrix_acc", net, o_lat, o_lon, dset, dep_unix, 30L, 30L,
                 2L, dw_mm, pcts, cutoffs, opp_flat, 2L, n_threads, 0L)
res_otf <- .Call("c_mr_matrix_acc", net, o_lat, o_lon, dset, dep_unix, 30L, 30L,
                 1L, NULL, pcts, cutoffs, opp_flat, 2L, n_threads, 0L)

stopifnot(identical(res_csr$ttm, res_otf$ttm))
stopifnot(identical(res_csr$acc, res_otf$acc))

ttm_reached <- sum(!is.na(res_csr$ttm))
ttm_sum <- sum(res_csr$ttm, na.rm = TRUE)
acc_sum <- sum(res_csr$acc)
cat(sprintf("[R Op 3] TTM+Acc CSR==OTF=TRUE | reached=%d | ttm_sum=%d | acc_sum=%.1f\n",
            ttm_reached, ttm_sum, acc_sum))

# --- Op 4: Detailed itineraries + WKB validation ---
pair_f_lat <- as.double(c(49.873069, 49.876042))
pair_f_lon <- as.double(c(8.651288,  8.650119))
pair_t_lat <- as.double(c(49.876042, 49.873069))
pair_t_lon <- as.double(c(8.650119,  8.651288))

it <- .Call("c_mr_detailed_itins", net, pair_f_lat, pair_f_lon,
            pair_t_lat, pair_t_lon, dep_unix, 15L, n_threads)
legs <- it$legs
n_itins <- length(it$itin_total_sec)
n_legs <- length(legs$mode)
stopifnot(n_itins > 0, n_legs > 0)
stopifnot(any(legs$mode != "WALK"))
stopifnot(all(vapply(legs$wkb, function(r) length(r) >= 9 && r[1] == as.raw(1), logical(1))))
cat(sprintf("[R Op 4] mr_detailed_itineraries: itins=%d legs=%d itin_total_sum=%d itin_inveh_sum=%d wkb_bytes=%.0f\n",
            n_itins, n_legs, sum(it$itin_total_sec), sum(it$itin_in_vehicle_sec), it$wkb_total_bytes))

# --- Op 5: Error handling & cooperative cancel ---
err_ok <- tryCatch({
  .Call("c_mr_open_network", "/nonexistent/r/smoke/path")
  FALSE
}, error = function(e) {
  grepl("code=2", conditionMessage(e))
})
stopifnot(err_ok)

cancel_ok <- tryCatch({
  .Call("c_mr_matrix_acc", net, o_lat, o_lon, dset, dep_unix, 30L, 30L,
        2L, dw_mm, pcts, cutoffs, opp_flat, 2L, 1L, 2L)
  FALSE
}, error = function(e) {
  grepl("code=4", conditionMessage(e)) && grepl("cancelled", conditionMessage(e))
})
stopifnot(cancel_ok)
cat("[R Op 5] Error handling (code=2) & cooperative cancel (code=4): PASS\n")

# --- Exact bit-for-bit R vs Python parity ---
py_ref <- read.csv(file.path(work_dir, "py_checksums.csv"))
stopifnot(ttm_reached == py_ref$ttm_reached_count[1])
stopifnot(ttm_sum == py_ref$ttm_sum_reached[1])
stopifnot(abs(acc_sum - py_ref$acc_sum[1]) < 1e-6)
stopifnot(n_itins == py_ref$n_itineraries[1])
stopifnot(n_legs == py_ref$n_legs[1])
stopifnot(sum(it$itin_total_sec) == py_ref$itin_total_sum[1])
stopifnot(sum(it$itin_in_vehicle_sec) == py_ref$itin_inveh_sum[1])
stopifnot(it$wkb_total_bytes == py_ref$wkb_total_bytes[1])
cat("R_VS_PYTHON_EXACT_PARITY=TRUE\n")

# --- Op 6: Close handles + verify zero Windows mmap file locks + FreeLibrary/dlclose + reload cycle ---
.Call("c_mr_free_direct_walks", dw_mm)
.Call("c_mr_free_dest_set", dset)
.Call("c_mr_close_network", net)
rm(dw_mm, dset, net)
invisible(gc())

# Delete direct-walk mmap file & entire built network directory (fails on Windows if any handle leaked!)
unlink(dw_path, force = TRUE)
stopifnot(!file.exists(dw_path))
unlink(net_dir_r, recursive = TRUE, force = TRUE)
stopifnot(!dir.exists(net_dir_r))
cat("[R Op 6a] mmap unmap + unlink(net_dir, recursive=TRUE) zero file-lock check: PASS\n")

# Explicit FreeLibrary (Windows) / dlclose (POSIX)
stopifnot(isTRUE(.Call("c_mr_unload")))
cat("[R Op 6b] First FreeLibrary/dlclose unload: PASS\n")

# Reload + version check + second unload (verifies Boost.Thread TLS / static teardown safety)
ver2 <- .Call("c_mr_load", motis_path)
stopifnot(identical(ver2, ver))
stopifnot(isTRUE(.Call("c_mr_unload")))
cat("[R Op 6c] Reload + second FreeLibrary/dlclose unload: PASS\n")

dyn.unload(shim_path)
cat("R_SMOKE_ALL_PASS\n")
