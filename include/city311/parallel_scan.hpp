// Multithreaded scan of one CSV buffer.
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

// Position just after the record terminator at p, or npos. `inside` is the quote state before p.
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

}  // namespace detail

// Scans `data` (header line included). `chunks_per_thread` controls load balancing; tests set it
// high on tiny inputs to stress the boundary logic.
inline Aggregates scan_buffer(std::string_view data, unsigned threads, size_t chunks_per_thread = 4) {
  Aggregates total;
  CsvReader header_reader(data);
  std::vector<std::string_view> header;
  if (!header_reader.next(header)) return total;  // empty input
  const Columns cols = locate_columns(header);
  const size_t body_start = header_reader.position();
  const std::string_view body = data.substr(body_start);

  threads = std::max(1u, threads);
  size_t chunks = std::min<size_t>(static_cast<size_t>(threads) * std::max<size_t>(1, chunks_per_thread), body.size());
  if (threads == 1 || chunks <= 1) {
    detail::scan_range(body, cols, total);
    return total;
  }

  // Chunk start offsets within `body`: start[0] = 0 and start[chunks] = body.size().
  std::vector<size_t> start(chunks + 1);
  for (size_t i = 0; i <= chunks; ++i) start[i] = body.size() / chunks * i + std::min(i, body.size() % chunks);

  // Step 1-2: quote parity per chunk, then the quote state at each chunk start.
  std::vector<unsigned char> parity(chunks);
  detail::run_parallel(threads, chunks, [&](unsigned, size_t i) {
    parity[i] = static_cast<unsigned char>(
        std::count(body.begin() + static_cast<std::ptrdiff_t>(start[i]),
                   body.begin() + static_cast<std::ptrdiff_t>(start[i + 1]), '"') & 1);
  });
  std::vector<bool> inside_at(chunks + 1, false);
  for (size_t i = 0; i < chunks; ++i) inside_at[i + 1] = inside_at[i] != (parity[i] != 0);

  // Step 3: true record boundaries. boundary[i] is the first record start at or after start[i].
  std::vector<size_t> boundary(chunks + 1);
  boundary[0] = 0;
  boundary[chunks] = body.size();
  for (size_t i = 1; i < chunks; ++i) {
    // Begin one byte early so a chunk that starts exactly on a record start keeps that record.
    const size_t p = start[i] - 1;
    const bool inside_before_p = inside_at[i] != (body[p] == '"');
    const size_t after = detail::boundary_after(body, p, inside_before_p);
    boundary[i] = after == std::string_view::npos ? body.size() : after;
  }

  // Step 4: parallel scan of [boundary[i], boundary[i+1]).
  std::vector<Aggregates> partial(threads);
  detail::run_parallel(threads, chunks, [&](unsigned id, size_t i) {
    detail::scan_range(body.substr(boundary[i], boundary[i + 1] - boundary[i]), cols, partial[id]);
  });
  for (auto& p : partial) total.merge(std::move(p));
  return total;
}

}  // namespace city311
