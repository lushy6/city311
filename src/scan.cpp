// scan: aggregate NYC 311 CSV files, optionally across several threads.
// usage: scan [--threads N] [--out report.tsv] file.csv [file.csv ...]
// Default thread count is the number of hardware threads. --threads 1 is the exact sequential path.
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "city311/analysis.hpp"
#include "city311/mapped_file.hpp"
#include "city311/parallel_scan.hpp"

namespace {

using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point t) {
  return std::chrono::duration<double>(Clock::now() - t).count();
}

}  // namespace

int main(int argc, char** argv) {
  std::string out_path;
  std::vector<std::string> files;
  unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--out" && i + 1 < argc) {
      out_path = argv[++i];
    } else if (arg == "--threads" && i + 1 < argc) {
      const long n = std::strtol(argv[++i], nullptr, 10);
      if (n < 1 || n > 1024) {
        std::cerr << "error: --threads must be between 1 and 1024\n";
        return EXIT_FAILURE;
      }
      threads = static_cast<unsigned>(n);
    } else {
      files.push_back(arg);
    }
  }
  if (files.empty()) {
    std::cerr << "usage: scan [--threads N] [--out report.tsv] file.csv [file.csv ...]\n";
    return EXIT_FAILURE;
  }

  try {
    const auto start = Clock::now();
    // Map every file first, then scan all of them with one shared thread pool.
    std::vector<std::unique_ptr<city311::MappedFile>> mapped;
    std::vector<std::string_view> views;
    uint64_t bytes = 0;
    for (const std::string& path : files) {
      mapped.push_back(std::make_unique<city311::MappedFile>(path));
      views.push_back(mapped.back()->view());
      bytes += mapped.back()->size();
    }
    city311::Aggregates total = city311::scan_buffers(views, threads);
    const double total_s = seconds_since(start);

    std::ofstream file_out;
    if (!out_path.empty()) file_out.open(out_path, std::ios::binary);
    city311::write_report(total, out_path.empty() ? std::cout : file_out);

    std::cerr << "scan: " << total.rows << " rows, " << bytes / (1024.0 * 1024.0) << " MiB, " << threads
              << " thread(s), " << total_s << " s\n";
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
