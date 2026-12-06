// The overwrite check of `route`: no output may be another output or an
// existing input.

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "fmt/core.h"

#include "route_extensions.h"

namespace fs = std::filesystem;

namespace motis_accessibility {

// The path a file operation on p reaches: absolute, with every symlink
// followed, also where the link or its target does not exist yet (a dangling
// link is resolved to the path its target would have), and "." / ".."
// applied after resolving what precedes them. At most 40 links.
fs::path resolve_path(fs::path const& p) {
  auto const abs = fs::absolute(p);
  auto rest = std::vector<fs::path>{};  // components still to resolve, reversed
  for (auto const& c : abs.relative_path()) {
    rest.push_back(c);
  }
  std::reverse(begin(rest), end(rest));
  auto out = abs.root_path();
  auto links = 0;
  while (!rest.empty()) {
    auto const c = rest.back();
    rest.pop_back();
    if (c.empty() || c == ".") {
      continue;
    }
    if (c == "..") {
      out = out.parent_path();
      continue;
    }
    auto const next = out / c;
    auto ec = std::error_code{};
    if (!fs::is_symlink(fs::symlink_status(next, ec)) || ec) {
      out = next;
      continue;
    }
    if (++links > 40) {
      throw std::runtime_error(
          fmt::format("{}: too many levels of symbolic links", p.string()));
    }
    auto const target = fs::read_symlink(next);
    auto const rel = target.relative_path();
    auto const parts = std::vector<fs::path>(rel.begin(), rel.end());
    rest.insert(end(rest), parts.rbegin(), parts.rend());
    if (target.is_absolute()) {
      out = target.root_path();
    }
  }
  return out;
}

namespace {

std::string fold_case(fs::path const& p) {
  auto s = p.string();
  std::transform(begin(s), end(s), begin(s), [](unsigned char const c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

struct resolved {
  std::string name_;
  fs::path path_, resolved_;
  std::string folded_;
};

std::vector<resolved> resolve_all(named_paths const& v) {
  auto r = std::vector<resolved>{};
  for (auto const& [name, p] : v) {
    auto const rp = resolve_path(p);
    r.push_back({name, p, rp, fold_case(rp)});
  }
  return r;
}

// "" if a and b are different files, else why they are not
std::string clash(resolved const& a, resolved const& b) {
  auto ec = std::error_code{};
  if (a.resolved_ == b.resolved_ || fs::equivalent(a.path_, b.path_, ec)) {
    return "are the same file";
  }
  if (a.folded_ == b.folded_) {
    return "differ only in letter case (the same file on a case-insensitive "
           "file system)";
  }
  return {};
}

}  // namespace

// Rejects, before any output is opened (so a rejected command writes
// nothing), an output that is the same file as another output or as an
// existing input: the same resolve_path(), the same existing file (hard
// links), or the same path up to letter case (one file on a case-insensitive
// file system). Input directories (--data) contribute every entry below
// them, symlinks followed, so an output may not replace a data file or
// directory; a new file inside an input directory is allowed.
void check_route_files(named_paths const& outputs,
                       named_paths inputs,
                       named_paths const& input_dirs) {
  constexpr auto kMaxEntries = 100'000;
  for (auto const& [name, dir] : input_dirs) {
    inputs.emplace_back(name, dir);
    auto n = 0;
    for (auto it = fs::recursive_directory_iterator{
             dir, fs::directory_options::follow_directory_symlink};
         it != fs::recursive_directory_iterator{}; ++it) {
      if (++n > kMaxEntries) {
        throw std::runtime_error(
            fmt::format("{}: more than {} entries", name, kMaxEntries));
      }
      auto const rel = it->path().lexically_relative(dir).string();
      inputs.emplace_back(fmt::format("{} {}", name, rel), it->path());
    }
  }
  auto const out = resolve_all(outputs);
  auto const in = resolve_all(inputs);
  for (auto i = 0U; i != out.size(); ++i) {
    for (auto j = i + 1U; j != out.size(); ++j) {
      if (auto const why = clash(out[i], out[j]); !why.empty()) {
        throw std::runtime_error(fmt::format("{} and {} {} ({})", out[i].name_,
                                             out[j].name_, why,
                                             out[i].resolved_.string()));
      }
    }
    for (auto const& x : in) {
      if (auto const why = clash(out[i], x); !why.empty()) {
        throw std::runtime_error(fmt::format("output {} and input {} {} ({})",
                                             out[i].name_, x.name_, why,
                                             out[i].resolved_.string()));
      }
    }
  }
}

void check_route_args(std::map<std::string, std::string> const& o) {
  auto const get = [&](char const* k) -> std::string const* {
    auto const it = o.find(k);
    return it == end(o) ? nullptr : &it->second;
  };
  auto outputs = named_paths{};
  if (auto const v = get("out")) {
    outputs.emplace_back("--out", *v);
  }
  if (auto const v = get("r5r-out")) {
    if (get("r5r-no-ttm") == nullptr) {
      outputs.emplace_back("--r5r-out ttm.bin", fs::path{*v} / "ttm.bin");
    }
    outputs.emplace_back("--r5r-out accessibility.csv",
                         fs::path{*v} / "accessibility.csv");
  }
  if (auto const v = get("histograms")) {
    outputs.emplace_back("--histograms", *v);
  }
  if (auto const v = get("timing-json")) {
    outputs.emplace_back("--timing-json", *v);
  }
  auto inputs = named_paths{};
  for (auto const* const k : {"access", "egress", "direct", "opportunities"}) {
    if (auto const v = get(k)) {
      inputs.emplace_back(fmt::format("--{}", k), *v);
    }
  }
  auto dirs = named_paths{};
  if (auto const v = get("data")) {
    dirs.emplace_back("--data", *v);
  }
  check_route_files(outputs, std::move(inputs), dirs);
}

}  // namespace motis_accessibility
