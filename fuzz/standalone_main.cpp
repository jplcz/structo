// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Replays fuzz inputs through LLVMFuzzerTestOneInput without libFuzzer: each argument is a file, or a directory
// whose regular files are all run. Used to run the seed corpora as regression tests with any compiler and on any
// architecture, and to reproduce a crash file found elsewhere.
//
// `--mutations N` also runs N changed copies of each input, the same ones on every host.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size);

namespace {

using bytes = std::vector<std::uint8_t>;

/// xorshift64
std::uint64_t next(std::uint64_t &state) {
  state ^= state << 13U;
  state ^= state >> 7U;
  state ^= state << 17U;
  return state;
}

/// A changed copy of @p input: bytes replaced, a part cut out or repeated, or the end cut off.
bytes mutate(const bytes &input, std::uint64_t &state) {
  bytes out = input;
  const auto at = [&](std::size_t size) { return static_cast<std::size_t>(next(state) % size); };
  for (std::size_t n = 1 + at(3); n != 0 && !out.empty(); --n) {
    const std::size_t from = at(out.size());
    const std::size_t size = 1 + at(std::min<std::size_t>(out.size() - from, 32));
    const auto begin = out.begin() + static_cast<std::ptrdiff_t>(from);
    switch (next(state) % 5U) {
    case 0:
      out.at(from) = static_cast<std::uint8_t>(next(state));
      break;
    case 1:
      std::fill_n(begin, size, static_cast<std::uint8_t>(next(state) % 2U == 0 ? 0xFF : 0));
      break;
    case 2:
      out.erase(begin, begin + static_cast<std::ptrdiff_t>(size));
      break;
    case 3: {
      const bytes part(begin, begin + static_cast<std::ptrdiff_t>(size));
      out.insert(out.begin() + static_cast<std::ptrdiff_t>(from), part.begin(), part.end());
      break;
    }
    default:
      if (next(state) % 4U == 0)
        out.resize(from);
      else
        out.at(from) = static_cast<std::uint8_t>(out.at(from) ^ (1U << (next(state) % 8U)));
      break;
    }
  }
  out.shrink_to_fit(); // so that ASan sees a read behind its end
  return out;
}

bool run_file(const std::filesystem::path &path, unsigned long mutations) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "cannot read %s\n", path.string().c_str());
    return false;
  }
  const std::vector<char> text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const bytes data(text.begin(), text.end());
  std::fprintf(stderr, "running %s (%zu bytes)\n", path.string().c_str(), data.size());
  LLVMFuzzerTestOneInput(data.data(), data.size());
  std::uint64_t state = 0x9E37'79B9'7F4A'7C15U ^ data.size();
  for (unsigned long i = 0; i < mutations; ++i) {
    const bytes changed = mutate(data, state);
    LLVMFuzzerTestOneInput(changed.data(), changed.size());
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  std::size_t runs = 0;
  bool ok = true;
  unsigned long mutations = 0;
  const std::vector<std::string> args(argv + 1, argv + argc);
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args.at(i) == "--mutations" && i + 1 < args.size()) {
      mutations = std::strtoul(args.at(++i).c_str(), nullptr, 10);
      continue;
    }
    const std::filesystem::path path(args.at(i));
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    if (std::filesystem::is_directory(path, ec)) {
      for (const auto &entry : std::filesystem::directory_iterator(path)) {
        if (entry.is_regular_file())
          files.push_back(entry.path());
      }
      std::sort(files.begin(), files.end());
    } else {
      files.push_back(path);
    }
    for (const auto &file : files) {
      ok = run_file(file, mutations) && ok;
      ++runs;
    }
  }
  std::fprintf(stderr, "%zu inputs run\n", runs);
  return ok && runs > 0 ? 0 : 1;
}
