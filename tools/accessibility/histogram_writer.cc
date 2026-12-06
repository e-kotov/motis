// route --histograms and histogram-fixture (format, encoder: histograms.h).

#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>

#include "fmt/core.h"

#include "histograms.h"
#include "route_extensions.h"

namespace motis_accessibility {

static_assert(kHistogramMaxIterations == histograms::kMaxIterations);

struct histogram_writer {
  histogram_writer(std::filesystem::path const& path,
                   std::uint32_t const n_dests,
                   std::uint32_t const n_iterations,
                   std::uint32_t const cap)
      : n_dests_{n_dests}, n_iterations_{n_iterations}, cap_{cap} {
    out_.open(path, std::ios::binary);
    if (!out_) {
      throw std::runtime_error(
          fmt::format("--histograms: cannot open {}", path.string()));
    }
    auto const h = histograms::file_header(n_dests, n_iterations, cap);
    out_.write(h.data(), static_cast<std::streamsize>(h.size()));
  }

  template <typename T>
  void origin(std::uint32_t const o, T const* buf, T const unreachable) {
    auto const t0 = std::chrono::steady_clock::now();
    thread_local auto s = histograms::scratch{};
    thread_local auto rec = std::string{};
    rec.clear();
    histograms::encode_origin(o, buf, n_iterations_, n_dests_, unreachable,
                              cap_, s, rec);
    {
      auto const lock = std::lock_guard{mutex_};
      out_.write(rec.data(), static_cast<std::streamsize>(rec.size()));
      bytes_ += rec.size();
    }
    ns_ += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
  }

  std::uint32_t n_dests_, n_iterations_, cap_;
  std::ofstream out_;
  std::mutex mutex_;
  std::uint64_t bytes_{histograms::kHeaderBytes};
  std::atomic_uint64_t ns_{0U};
};

void histogram_writer_deleter::operator()(histogram_writer* w) const {
  delete w;
}

histogram_writer_ptr open_histograms(std::filesystem::path const& path,
                                     std::uint32_t const n_dests,
                                     std::uint32_t const n_iterations,
                                     std::uint32_t const cap) {
  return histogram_writer_ptr{
      new histogram_writer{path, n_dests, n_iterations, cap}};
}

void histogram_origin(histogram_writer& w,
                      std::uint32_t const origin,
                      std::uint8_t const* buf,
                      std::uint8_t const unreachable) {
  w.origin(origin, buf, unreachable);
}

void histogram_origin(histogram_writer& w,
                      std::uint32_t const origin,
                      std::uint16_t const* buf,
                      std::uint16_t const unreachable) {
  w.origin(origin, buf, unreachable);
}

void close_histograms(histogram_writer& w) {
  w.out_.close();
  if (!w.out_) {
    throw std::runtime_error("--histograms: write failed");
  }
}

std::uint64_t histogram_bytes(histogram_writer const& w) { return w.bytes_; }

double histogram_thread_ms(histogram_writer const& w) {
  return static_cast<double>(w.ns_.load()) / 1e6;
}

void write_histogram_fixture(std::string const& in_path,
                             std::string const& out_path) {
  auto in = std::ifstream{in_path};
  if (!in) {
    throw std::runtime_error(fmt::format("cannot open {}", in_path));
  }
  auto const text = std::string{std::istreambuf_iterator<char>{in},
                                std::istreambuf_iterator<char>{}};
  auto const bytes = histograms::encode_fixture(text);
  auto out = std::ofstream{out_path, std::ios::binary};
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  out.close();
  if (!out) {
    throw std::runtime_error("write failed");
  }
}

int histogram_fixture_command(int const ac, char** const av) {
  auto in = std::string{};
  auto out = std::string{};
  for (auto i = 2; i + 1 < ac; i += 2) {
    auto const k = std::string{av[i]};
    if (k == "--in") {
      in = av[i + 1];
    } else if (k == "--out") {
      out = av[i + 1];
    } else {
      throw std::runtime_error(fmt::format("unknown option {}", k));
    }
  }
  if (in.empty() || out.empty() || ac != 6) {
    throw std::runtime_error("usage: histogram-fixture --in F.txt --out H.bin");
  }
  write_histogram_fixture(in, out);
  return 0;
}

}  // namespace motis_accessibility
