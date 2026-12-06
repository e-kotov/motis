#pragma once

// Additions to `motis-accessibility route` kept out of main.cc, so that adding
// them changes as little as possible of the code the compiler generates for
// the routing worker in main.cc (whose speed depends on its exact code and
// placement): --histograms (histogram_writer.cc, format in histograms.h) and
// the output/input overwrite check (route_files.cc).

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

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

// The overwrite check of `route` (route_files.cc).
using named_paths = std::vector<std::pair<std::string, std::filesystem::path>>;
std::filesystem::path resolve_path(std::filesystem::path const&);
void check_route_files(named_paths const& outputs,
                       named_paths inputs,
                       named_paths const& input_dirs);

}  // namespace motis_accessibility
