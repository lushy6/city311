// Multithreaded scan of one or many CSV buffers sharing a single thread pool.
//
// The hard part is splitting a CSV into chunks: a quoted field may contain newlines, so a chunk
// cannot simply start after the next '\n' - that newline might be inside quotes. The trick:
//
//   1. Count the '"' characters in every chunk, in parallel. Every quote toggles "inside a
//      quoted field" and an escaped quote ("") toggles twice, so only the parity of each
//      chunk's quote count matters.
//   2. A running XOR of those parities says whether each chunk begins inside quotes.
//   3. From that known state, each chunk start walks forward to the first newline outside
//      quotes: that is the next true record boundary.
//   4. Chunks (byte ranges between consecutive boundaries) are handed to worker threads, each
//      filling its own Aggregates; the partial results are merged at the end.
//
// With several files, all files' chunks go into the same pools for steps 1 and 4, so the threads
// never idle at a file boundary. Each file keeps its own header, so files may even order their
// columns differently.
//
// Assumption: a '"' that is not at the start of a field (a malformed, unquoted stray quote) is
// treated as a quote toggle here but as plain text by CsvReader. Real 311 exports do not
// contain those, and tests/test_parallel.cpp checks the parallel result against the sequential
// one; use threads = 1 for an exact reference.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <string_view>
#include <thread>
#include <vector>

#include "city311/analysis.hpp"
#include "city311/csv.hpp"

namespace city311 {

namespace detail {

inline void scan_range(std::string_view range, const Columns& cols, Aggregates& out) {
  CsvReader reader(range);
  std::vector<std::string_view> fields;
  while (reader.next(fields)) {
    if (reader.unterminated() || fields.size() != cols.width) {
      out.add_bad();
    } else {
      out.add(fields, cols);
    }
  }
}

// Position just after the record terminator at or after p, or npos. `inside` is the quote state before p.
inline size_t boundary_after(std::string_view d, size_t p, bool inside) {
  for (; p < d.size(); ++p) {
    const char c = d[p];
    if (c == '"') {
      inside = !inside;
    } else if (!inside && (c == '\n' || (c == '\r' && (p + 1 >= d.size() || d[p + 1] != '\n')))) {
      return p + 1;
    }
  }
  return std::string_view::npos;
}

template <class Fn>
void run_parallel(unsigned threads, size_t tasks, Fn fn) {
  std::atomic<size_t> next{0};
  auto worker = [&](unsigned id) {
    for (size_t i = next.fetch_add(1); i < tasks; i = next.fetch_add(1)) fn(id, i);
  };
  std::vector<std::thread> pool;
  for (unsigned t = 1; t < threads; ++t) pool.emplace_back(worker, t);
  worker(0);
  for (auto& th : pool) th.join();
}

// Everything known about one file once its header has been read.
struct FilePlan {
  std::string_view body;           // data after the header line
  Columns cols;
  std::vector<size_t> start;       // chunk start offsets within body; start.back() == body.size()
  std::vector<unsigned char> parity;
  std::vector<size_t> boundary;    // true record boundaries, same shape as start
  [[nodiscard]] size_t chunks() const { return start.size() - 1; }
};

struct ChunkRef {
  size_t file, chunk;
};

}  // namespace detail

// Scans several buffers (each with its own header line) with one shared thread pool.
// `chunks_per_thread` controls load balancing; tests set it high on tiny inputs to stress the
// boundary logic.
inline Aggregates scan_buffers(const std::vector<std::string_view>& buffers, unsigned threads,
                               size_t chunks_per_thread = 4) {
  Aggregates total;
  std::vector<detail::FilePlan> plans;
  size_t total_bytes = 0;
  for (const std::string_view data : buffers) {
    CsvReader header_reader(data);
    std::vector<std::string_view> header;
    if (!header_reader.next(header)) continue;  // empty file
    detail::FilePlan plan;
    plan.cols = locate_columns(header);
    plan.body = data.substr(header_reader.position());
    if (plan.body.empty()) continue;
    total_bytes += plan.body.size();
    plans.push_back(std::move(plan));
  }
  if (plans.empty()) return total;

  threads = std::max(1u, threads);
  const size_t target_chunks = static_cast<size_t>(threads) * std::max<size_t>(1, chunks_per_thread);
  if (threads == 1 || target_chunks <= 1) {
    for (const auto& plan : plans) detail::scan_range(plan.body, plan.cols, total);
    return total;
  }

  // Chunks per file are proportional to its size (at least 1, at most one per byte).
  std::vector<detail::ChunkRef> all_chunks;
  for (size_t f = 0; f < plans.size(); ++f) {
    detail::FilePlan& plan = plans[f];
    const size_t share = static_cast<size_t>(static_cast<double>(target_chunks) * static_cast<double>(plan.body.size()) /
                                             static_cast<double>(total_bytes) + 0.5);
    const size_t chunks = std::clamp<size_t>(share, 1, plan.body.size());
    plan.start.resize(chunks + 1);
    for (size_t i = 0; i <= chunks; ++i) {
      plan.start[i] = plan.body.size() / chunks * i + std::min(i, plan.body.size() % chunks);
    }
    plan.parity.assign(chunks, 0);
    plan.boundary.assign(chunks + 1, 0);
    for (size_t c = 0; c < chunks; ++c) all_chunks.push_back({f, c});
  }

  // Steps 1-2: quote parity of every chunk of every file, in one parallel pass.
  detail::run_parallel(threads, all_chunks.size(), [&](unsigned, size_t t) {
    detail::FilePlan& plan = plans[all_chunks[t].file];
    const size_t c = all_chunks[t].chunk;
    plan.parity[c] = static_cast<unsigned char>(
        std::count(plan.body.begin() + static_cast<std::ptrdiff_t>(plan.start[c]),
                   plan.body.begin() + static_cast<std::ptrdiff_t>(plan.start[c + 1]), '"') & 1);
  });

  // Step 3: true record boundaries. boundary[i] is the first record start at or after start[i].
  for (detail::FilePlan& plan : plans) {
    const size_t chunks = plan.chunks();
    std::vector<bool> inside_at(chunks + 1, false);
    for (size_t i = 0; i < chunks; ++i) inside_at[i + 1] = inside_at[i] != (plan.parity[i] != 0);
    plan.boundary[0] = 0;
    plan.boundary[chunks] = plan.body.size();
    for (size_t i = 1; i < chunks; ++i) {
      // Begin one byte early so a chunk that starts exactly on a record start keeps that record.
      const size_t p = plan.start[i] - 1;
      const bool inside_before_p = inside_at[i] != (plan.body[p] == '"');
      const size_t after = detail::boundary_after(plan.body, p, inside_before_p);
      plan.boundary[i] = after == std::string_view::npos ? plan.body.size() : after;
    }
  }

  // Step 4: parallel scan of every [boundary[i], boundary[i+1]) of every file.
  std::vector<Aggregates> partial(threads);
  detail::run_parallel(threads, all_chunks.size(), [&](unsigned id, size_t t) {
    const detail::FilePlan& plan = plans[all_chunks[t].file];
    const size_t c = all_chunks[t].chunk;
    detail::scan_range(plan.body.substr(plan.boundary[c], plan.boundary[c + 1] - plan.boundary[c]), plan.cols, partial[id]);
  });
  for (auto& p : partial) total.merge(std::move(p));
  return total;
}

inline Aggregates scan_buffer(std::string_view data, unsigned threads, size_t chunks_per_thread = 4) {
  return scan_buffers({data}, threads, chunks_per_thread);
}

}  // namespace city311
