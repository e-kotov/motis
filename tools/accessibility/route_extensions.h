#pragma once

// Additions to `motis-accessibility` kept out of main.cc, so that main.cc and
// the code the compiler generates for its routing worker are as before them
// (the worker's speed depends on its exact code and placement). main() only
// dispatches: `route --histograms` (histogram_worker.cc, a copy of cmd_route
// and its worker plus the histogram call), `histogram-fixture` and the
// histogram writer (histogram_writer.cc, format in histograms.h), and the
// overwrite check of `route` (route_files.cc).

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nigiri {
struct timetable;
}  // namespace nigiri

namespace motis_accessibility {

// --histograms counts are u16
inline constexpr auto kHistogramMaxIterations = std::uint32_t{65535U};

struct histogram_writer;
struct histogram_writer_deleter {
  void operator()(histogram_writer*) const;
};
using histogram_writer_ptr =
    std::unique_ptr<histogram_writer, histogram_writer_deleter>;

// Opens the file and writes its header; throws on failure.
histogram_writer_ptr open_histograms(std::filesystem::path const&,
                                     std::uint32_t n_dests,
                                     std::uint32_t n_iterations,
                                     std::uint32_t cap);
// One origin: buf holds n_iterations x n_dests travel minutes
// (iteration-major), `unreachable` for an unreached iteration. Thread-safe.
void histogram_origin(histogram_writer&,
                      std::uint32_t origin,
                      std::uint8_t const* buf,
                      std::uint8_t unreachable);
void histogram_origin(histogram_writer&,
                      std::uint32_t origin,
                      std::uint16_t const* buf,
                      std::uint16_t unreachable);
void close_histograms(histogram_writer&);  // throws on a failed write
std::uint64_t histogram_bytes(histogram_writer const&);
double histogram_thread_ms(histogram_writer const&);

// `histogram-fixture --in F.txt --out H.bin`
void write_histogram_fixture(std::string const& in, std::string const& out);
int histogram_fixture_command(int ac, char** av);

// `route` with --histograms (histogram_worker.cc); av as passed to main().
int route_with_histograms(int ac, char** av);

// `route --histograms`: the whole routing loop after option parsing and the
// connector tables (histogram_worker.cc). Returns the exit status.
struct connector_table {
  std::vector<std::uint32_t> const* begin_;
  std::vector<std::uint32_t> const* value_;
  std::vector<std::uint16_t> const* minutes_;
};
struct histogram_route {
  nigiri::timetable const* tt_;
  connector_table access_, egress_, direct_;
  std::vector<std::uint32_t> const* origin_list_;
  std::uint32_t n_dests_, origin_from_, origin_to_;
  std::int64_t dep_start_;
  std::uint32_t dep_count_;
  std::int64_t dep_step_;
  std::uint16_t max_travel_;
  std::uint8_t max_transfers_;
  bool range_, reuse_state_, egress_round0_;
  std::string egress_rounds_;
  unsigned n_threads_;
  bool pin_threads_;
  std::vector<int> cpus_;
  std::uint32_t window_base_;  // Nigiri day index of the window
  std::uint16_t clasz_mask_;
  std::string r5r_dir_;  // empty: no r5r-style outputs
  std::vector<int> percentiles_, cutoffs_min_;
  std::string decay_spec_;
  std::vector<std::vector<double>> const* opportunities_;
  std::vector<std::string> const* opportunity_names_;
  bool write_ttm_;
  std::filesystem::path histograms_path_;
  std::string timing_path_;
  double load_ms_, connectors_ms_;
};
int run_with_histograms(histogram_route const&);

// The overwrite check of `route` (route_files.cc). check_route_args takes the
// parsed options (option name without "--" -> value) and checks --out,
// --r5r-out (ttm.bin unless --r5r-no-ttm, accessibility.csv), --histograms and
// --timing-json against each other and against --access, --egress, --direct,
// --opportunities and everything below --data. Throws if one clashes.
void check_route_args(std::map<std::string, std::string> const& options);
using named_paths = std::vector<std::pair<std::string, std::filesystem::path>>;
std::filesystem::path resolve_path(std::filesystem::path const&);
void check_route_files(named_paths const& outputs,
                       named_paths inputs,
                       named_paths const& input_dirs);

}  // namespace motis_accessibility
