#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "city311/analysis.hpp"

namespace {

int failures = 0;

#define CHECK(cond)                                                             \
  do {                                                                          \
    if (!(cond)) {                                                              \
      std::cerr << __FILE__ << ":" << __LINE__ << " CHECK failed: " #cond "\n"; \
      ++failures;                                                               \
    }                                                                           \
  } while (0)

using city311::parse_timestamp;

void epoch_and_known_dates() {
  int64_t t = -1;
  CHECK(parse_timestamp("1970-01-01T00:00:00", t) && t == 0);
  CHECK(parse_timestamp("1970-01-02T00:00:00.000", t) && t == 86400);
  CHECK(parse_timestamp("2000-03-01T00:00:00", t) && t == 951868800);   // after leap day
  CHECK(parse_timestamp("2024-02-29T12:30:45", t) && t == 1709209845);  // leap day
  CHECK(parse_timestamp("1969-12-31T23:59:59", t) && t == -1);          // before the epoch
}

void rejects_malformed_timestamps() {
  int64_t t = 0;
  CHECK(!parse_timestamp("", t));
  CHECK(!parse_timestamp("2025-10-01", t));
  CHECK(!parse_timestamp("2025-10-01 02:06:37", t));   // space instead of 'T'
  CHECK(!parse_timestamp("2025-13-01T00:00:00", t));   // month 13
  CHECK(!parse_timestamp("2025-02-29T00:00:00", t));   // not a leap year
  CHECK(!parse_timestamp("1900-02-29T00:00:00", t));   // century, not leap
  CHECK(!parse_timestamp("2000-02-30T00:00:00", t));
  CHECK(!parse_timestamp("2025-10-01T24:00:00", t));
  CHECK(!parse_timestamp("2025-10-01T00:60:00", t));
  CHECK(!parse_timestamp("2025-1a-01T00:00:00", t));
}

city311::Columns test_columns() {
  const std::vector<std::string_view> header = {"created_date", "closed_date", "agency", "complaint_type", "borough"};
  return city311::locate_columns(header);
}

void missing_column_throws() {
  bool threw = false;
  try {
    city311::locate_columns({"created_date", "agency"});
  } catch (const std::runtime_error&) {
    threw = true;
  }
  CHECK(threw);
}

std::string report_of(city311::Aggregates& a) {
  std::ostringstream out;
  city311::write_report(a, out);
  return out.str();
}

void closing_rules_and_labels() {
  const auto cols = test_columns();
  city311::Aggregates a;
  using V = std::vector<std::string_view>;
  a.add(V{"2025-10-01T00:00:00.000", "2025-10-01T02:00:00.000", "NYPD", "Noise", "BRONX"}, cols);  // 2 h
  a.add(V{"2025-10-01T00:00:00.000", "2025-10-01T04:00:00.000", "NYPD", "Noise", "BRONX"}, cols);  // 4 h
  a.add(V{"2025-10-01T05:00:00.000", "2025-10-01T01:00:00.000", "NYPD", "Noise", "BRONX"}, cols);  // closed first: excluded
  a.add(V{"2025-10-01T05:00:00.000", "", "", "Noise", ""}, cols);                                  // open, blanks
  const std::string r = report_of(a);
  CHECK(r.find("rows\t4\n") != std::string::npos);
  CHECK(r.find("borough\tBRONX\t3\t2\t3.000\n") != std::string::npos);  // median of 2 h and 4 h
  CHECK(r.find("borough\t(blank)\t1\t0\tNA\n") != std::string::npos);
  CHECK(r.find("agency\tNYPD\t3\n") != std::string::npos);
  CHECK(r.find("agency\t(blank)\t1\n") != std::string::npos);
  CHECK(r.find("month\t2025-10\t4\n") != std::string::npos);
}

void invalid_created_date_is_not_in_any_month() {
  const auto cols = test_columns();
  city311::Aggregates a;
  a.add(std::vector<std::string_view>{"garbage", "2025-10-01T02:00:00", "NYPD", "Noise", "BRONX"}, cols);
  const std::string r = report_of(a);
  CHECK(r.find("rows\t1\n") != std::string::npos);
  CHECK(r.find("month\t") == std::string::npos);
  CHECK(r.find("borough\tBRONX\t1\t0\tNA\n") != std::string::npos);
}

void odd_median_and_merge_equals_single_pass() {
  const auto cols = test_columns();
  using V = std::vector<std::string_view>;
  const std::vector<V> rows = {
      {"2025-10-01T00:00:00", "2025-10-01T01:00:00", "A", "x", "BRONX"},
      {"2025-10-01T00:00:00", "2025-10-01T09:00:00", "A", "y", "BRONX"},
      {"2025-11-01T00:00:00", "2025-11-01T05:00:00", "B", "x", "BRONX"},
      {"2025-11-02T00:00:00", "2025-11-02T07:00:00", "B", "y", "QUEENS"},
  };
  city311::Aggregates whole;
  for (const auto& r : rows) whole.add(r, cols);

  city311::Aggregates left, right;
  for (size_t i = 0; i < rows.size(); ++i) (i % 2 == 0 ? left : right).add(rows[i], cols);
  right.add_bad();
  left.merge(std::move(right));
  whole.add_bad();

  const std::string expected = report_of(whole);
  CHECK(report_of(left) == expected);
  CHECK(expected.find("borough\tBRONX\t3\t3\t5.000\n") != std::string::npos);  // median of 1, 5, 9 h
  CHECK(expected.find("bad_rows\t1\n") != std::string::npos);
}

}  // namespace

int main() {
  epoch_and_known_dates();
  rejects_malformed_timestamps();
  missing_column_throws();
  closing_rules_and_labels();
  invalid_created_date_is_not_in_any_month();
  odd_median_and_merge_equals_single_pass();
  if (failures == 0) std::cout << "test_analysis: all checks passed\n";
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
