// The parallel scanner must produce exactly the sequential result, even when chunk boundaries
// land inside quoted fields, between \r and \n, or on a record start. The input is random but
// seeded, and chunks are made tiny so boundaries hit every awkward spot.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "city311/analysis.hpp"
#include "city311/parallel_scan.hpp"

namespace {

int failures = 0;

#define CHECK(cond)                                                             \
  do {                                                                          \
    if (!(cond)) {                                                              \
      std::cerr << __FILE__ << ":" << __LINE__ << " CHECK failed: " #cond "\n"; \
      ++failures;                                                               \
    }                                                                           \
  } while (0)

std::string report(std::string_view data, unsigned threads, size_t chunks_per_thread) {
  city311::Aggregates a = city311::scan_buffer(data, threads, chunks_per_thread);
  std::ostringstream out;
  city311::write_report(a, out);
  return out.str();
}

std::string quote(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    out += c;
    if (c == '"') out += '"';
  }
  return out + "\"";
}

// Builds a CSV in the 311 layout (only the five columns the scanner reads) full of awkward fields.
std::string make_csv(unsigned seed, size_t rows, const std::string& eol) {
  std::mt19937 rng(seed);
  auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };
  const std::vector<std::string> agencies = {"NYPD", "HPD", "DSNY", "", "DEP"};
  const std::vector<std::string> complaints = {
      "Noise", "Heat/Hot Water", "Rodent", "multi\nline complaint", "comma, inside", "say \"hi\"",
      "both,\n\"mixed\"\n", "", "plain"};
  const std::vector<std::string> boroughs = {"BRONX", "QUEENS", "BROOKLYN", "Unspecified", ""};

  std::string csv = "created_date,closed_date,agency,complaint_type,borough" + eol;
  for (size_t i = 0; i < rows; ++i) {
    char created[32], closed[32];
    std::snprintf(created, sizeof created, "2025-%02zu-%02zuT%02zu:%02zu:00.000", 1 + pick(12), 1 + pick(28), pick(24), pick(60));
    std::snprintf(closed, sizeof closed, "2025-%02zu-%02zuT%02zu:%02zu:00.000", 1 + pick(12), 1 + pick(28), pick(24), pick(60));
    const size_t kind = pick(20);
    if (kind == 0) {  // wrong width
      csv += std::string(created) + ",only,three" + eol;
      continue;
    }
    csv += (kind == 1 ? "garbage" : std::string(created)) + ",";
    csv += (kind == 2 ? "" : std::string(closed)) + ",";
    csv += quote(agencies[pick(agencies.size())]) + ",";
    csv += quote(complaints[pick(complaints.size())]) + ",";
    csv += boroughs[pick(boroughs.size())] + eol;
  }
  return csv;
}

// Same kind of data, but the five columns are written in a seeded random order, so a header-per-file
// bug (reusing one file's column positions for another) cannot go unnoticed.
std::string make_csv_permuted(unsigned seed, size_t rows, const std::string& eol) {
  std::mt19937 rng(seed * 7919u + 13u);
  std::vector<size_t> order = {0, 1, 2, 3, 4};
  std::shuffle(order.begin(), order.end(), rng);
  const std::vector<std::string> names = {"created_date", "closed_date", "agency", "complaint_type", "borough"};
  const std::vector<std::string> agencies = {"NYPD", "HPD", "", "DEP"};
  const std::vector<std::string> complaints = {"Noise", "multi\nline", "comma, inside", "say \"hi\"", "plain"};
  const std::vector<std::string> boroughs = {"BRONX", "QUEENS", "", "BROOKLYN"};
  auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };

  std::string csv;
  for (size_t i = 0; i < order.size(); ++i) csv += (i ? "," : "") + names[order[i]];
  csv += eol;
  for (size_t r = 0; r < rows; ++r) {
    char created[32], closed[32];
    std::snprintf(created, sizeof created, "2025-%02zu-%02zuT%02zu:00:00", 1 + pick(12), 1 + pick(28), pick(24));
    std::snprintf(closed, sizeof closed, "2025-%02zu-%02zuT%02zu:30:00", 1 + pick(12), 1 + pick(28), pick(24));
    const std::vector<std::string> cells = {created, closed, quote(agencies[pick(agencies.size())]),
                                            quote(complaints[pick(complaints.size())]), boroughs[pick(boroughs.size())]};
    for (size_t i = 0; i < order.size(); ++i) csv += (i ? "," : "") + cells[order[i]];
    csv += eol;
  }
  return csv;
}

std::string report_of_files(const std::vector<std::string>& files, unsigned threads, size_t chunks_per_thread) {
  std::vector<std::string_view> views(files.begin(), files.end());
  city311::Aggregates a = city311::scan_buffers(views, threads, chunks_per_thread);
  std::ostringstream out;
  city311::write_report(a, out);
  return out.str();
}

void shared_pool_over_many_files_matches_per_file_results() {
  for (unsigned seed = 1; seed <= 30; ++seed) {
    const std::string eol = seed % 2 ? "\n" : "\r\n";
    std::vector<std::string> files = {
        make_csv(seed, 30 + seed * 5, eol),
        make_csv_permuted(seed, 10 + seed * 11, eol),  // different column order
        make_csv_permuted(seed + 100, 3, eol),         // tiny file next to big ones
        std::string("created_date,closed_date,agency,complaint_type,borough") + eol,  // header only
        "",                                                                           // empty file
        make_csv(seed + 200, 60, eol),
    };
    // Reference: each file scanned on its own, sequentially, then merged.
    city311::Aggregates merged;
    for (const std::string& f : files) merged.merge(city311::scan_buffer(f, 1));
    std::ostringstream ref;
    city311::write_report(merged, ref);

    CHECK(report_of_files(files, 1, 4) == ref.str());
    for (unsigned threads : {2u, 3u, 8u}) {
      for (size_t per_thread : {1u, 4u, 32u}) {
        if (report_of_files(files, threads, per_thread) != ref.str()) {
          std::cerr << "multi-file mismatch: seed " << seed << " threads " << threads << " chunks/thread " << per_thread << "\n";
          ++failures;
        }
      }
    }
  }
}

void parallel_matches_sequential() {
  for (const std::string eol : {"\n", "\r\n"}) {
    for (unsigned seed = 1; seed <= 40; ++seed) {
      const std::string csv = make_csv(seed, 40 + seed * 7, eol);
      const std::string expected = report(csv, 1, 4);
      for (unsigned threads : {2u, 3u, 4u, 8u}) {
        for (size_t per_thread : {1u, 4u, 16u, 64u}) {
          if (report(csv, threads, per_thread) != expected) {
            std::cerr << "mismatch: seed " << seed << " threads " << threads << " chunks/thread " << per_thread
                      << " eol " << (eol == "\n" ? "LF" : "CRLF") << "\n";
            ++failures;
          }
        }
      }
    }
  }
}

void sequential_row_count_is_right() {
  // Independent of the scanner: the generator knows how many wrong-width rows it wrote.
  const std::string csv = make_csv(7, 500, "\n");
  city311::Aggregates a = city311::scan_buffer(csv, 1);
  CHECK(a.rows + a.bad_rows == 500);
  CHECK(a.bad_rows > 0);
}

void tiny_and_degenerate_inputs() {
  CHECK(report("", 4, 4) == report("", 1, 4));
  const std::string header_only = "created_date,closed_date,agency,complaint_type,borough\n";
  CHECK(report(header_only, 4, 4) == report(header_only, 1, 4));
  const std::string one = header_only + "2025-01-01T00:00:00,2025-01-01T01:00:00,A,x,BRONX\n";
  CHECK(report(one, 8, 64) == report(one, 1, 4));
  const std::string no_trailing_eol = header_only + "2025-01-01T00:00:00,2025-01-01T01:00:00,A,x,BRONX";
  CHECK(report(no_trailing_eol, 8, 64) == report(no_trailing_eol, 1, 4));
}

void one_giant_quoted_record_spanning_many_chunks() {
  std::string big(5000, 'x');
  big.insert(2500, "\n,\n\"\"");
  const std::string csv = "created_date,closed_date,agency,complaint_type,borough\n"
                          "2025-01-01T00:00:00,2025-01-01T02:00:00,A," + quote(big) + ",BRONX\n"
                          "2025-01-02T00:00:00,2025-01-02T04:00:00,B,y,QUEENS\n";
  const std::string expected = report(csv, 1, 4);
  for (unsigned threads : {2u, 4u, 8u}) CHECK(report(csv, threads, 64) == expected);
  CHECK(expected.find("rows\t2\n") != std::string::npos);
}

}  // namespace

int main() {
  parallel_matches_sequential();
  shared_pool_over_many_files_matches_per_file_results();
  sequential_row_count_is_right();
  tiny_and_degenerate_inputs();
  one_giant_quoted_record_spanning_many_chunks();
  if (failures == 0) std::cout << "test_parallel: all checks passed\n";
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
