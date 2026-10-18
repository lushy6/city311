// The parallel scanner must produce exactly the sequential result, even when chunk boundaries
// land inside quoted fields, between \r and \n, or on a record start. The input is random but
// seeded, and chunks are made tiny so boundaries hit every awkward spot.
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
  sequential_row_count_is_right();
  tiny_and_degenerate_inputs();
  one_giant_quoted_record_spanning_many_chunks();
  if (failures == 0) std::cout << "test_parallel: all checks passed\n";
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
