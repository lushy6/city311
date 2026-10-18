// Aggregations over NYC 311 rows. The same report is produced by bench/baseline_pandas.py so
// the C++ output can be diffed against an independent implementation.
//
// Rules shared by both implementations (they decide which rows count where):
//   * A row is "bad" if its width differs from the header's or it has an unterminated quote.
//     Bad rows are counted but contribute to nothing else.
//   * A timestamp is valid only if it starts with a real calendar "YYYY-MM-DDTHH:MM:SS".
//   * Month counts use created_date; rows with an invalid created_date are not in any month.
//   * Time-to-close needs both timestamps valid and closed >= created (a few rows are
//     recorded as closed before they were created; those are excluded, not clamped).
//   * An empty text value is reported as "(blank)".
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace city311 {

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's algorithm).
inline int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

inline bool is_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

// Parses the first 19 characters "YYYY-MM-DDTHH:MM:SS" (anything after, e.g. ".000", is ignored)
// to seconds since the epoch, treating the wall-clock value as UTC. False if malformed.
inline bool parse_timestamp(std::string_view s, int64_t& out) {
  if (s.size() < 19) return false;
  auto digit = [&](size_t i) { return s[i] >= '0' && s[i] <= '9'; };
  for (size_t i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18}) {
    if (!digit(i)) return false;
  }
  if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':') return false;
  auto num = [&](size_t i, size_t n) {
    int v = 0;
    for (size_t k = 0; k < n; ++k) v = v * 10 + (s[i + k] - '0');
    return v;
  };
  const int year = num(0, 4), month = num(5, 2), day = num(8, 2);
  const int hour = num(11, 2), minute = num(14, 2), second = num(17, 2);
  static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12 || day < 1) return false;
  if (day > kDays[month - 1] + (month == 2 && is_leap(year) ? 1 : 0)) return false;
  if (hour > 23 || minute > 59 || second > 59) return false;
  out = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400 +
        hour * 3600 + minute * 60 + second;
  return true;
}

struct Columns {
  size_t created = 0, closed = 0, agency = 0, complaint_type = 0, borough = 0;
  size_t width = 0;  // number of columns in the header
};

inline Columns locate_columns(const std::vector<std::string_view>& header) {
  Columns c;
  c.width = header.size();
  auto find = [&](std::string_view name) {
    for (size_t i = 0; i < header.size(); ++i) {
      if (header[i] == name) return i;
    }
    throw std::runtime_error("missing column: " + std::string(name));
  };
  c.created = find("created_date");
  c.closed = find("closed_date");
  c.agency = find("agency");
  c.complaint_type = find("complaint_type");
  c.borough = find("borough");
  return c;
}

struct BoroughStats {
  uint64_t rows = 0;
  std::vector<int64_t> close_seconds;  // time to close, for rows where it is defined
};

// Hash map keyed by std::string that can be probed with a string_view, so the hot loop only
// allocates the first time a key is seen (C++20 heterogeneous lookup).
struct StringHash {
  using is_transparent = void;
  size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
template <class V>
using StringMap = std::unordered_map<std::string, V, StringHash, std::equal_to<>>;

template <class V>
V& slot(StringMap<V>& map, std::string_view key) {
  auto it = map.find(key);
  if (it == map.end()) it = map.emplace(std::string(key), V{}).first;
  return it->second;
}

struct Aggregates {
  uint64_t rows = 0;      // well-formed data rows
  uint64_t bad_rows = 0;  // wrong width or unterminated quote
  StringMap<BoroughStats> borough;
  StringMap<uint64_t> agency, complaint_type, month;

  static std::string_view label(std::string_view v) { return v.empty() ? std::string_view("(blank)") : v; }

  void add_bad() { ++bad_rows; }

  void add(const std::vector<std::string_view>& f, const Columns& c) {
    ++rows;
    BoroughStats& b = slot(borough, label(f[c.borough]));
    ++b.rows;
    ++slot(agency, label(f[c.agency]));
    ++slot(complaint_type, label(f[c.complaint_type]));

    int64_t created = 0, closed = 0;
    const bool has_created = parse_timestamp(f[c.created], created);
    if (has_created) ++slot(month, f[c.created].substr(0, 7));
    if (has_created && parse_timestamp(f[c.closed], closed) && closed >= created) {
      b.close_seconds.push_back(closed - created);
    }
  }

  // Combines another partial result into this one (used to join per-thread results).
  void merge(Aggregates&& o) {
    rows += o.rows;
    bad_rows += o.bad_rows;
    for (auto& [k, v] : o.borough) {
      BoroughStats& mine = slot(borough, k);
      mine.rows += v.rows;
      mine.close_seconds.insert(mine.close_seconds.end(), v.close_seconds.begin(), v.close_seconds.end());
    }
    for (auto& [k, v] : o.agency) slot(agency, k) += v;
    for (auto& [k, v] : o.complaint_type) slot(complaint_type, k) += v;
    for (auto& [k, v] : o.month) slot(month, k) += v;
  }
};

namespace detail {

inline std::vector<std::pair<std::string, uint64_t>> by_count_desc(const StringMap<uint64_t>& m) {
  std::vector<std::pair<std::string, uint64_t>> v(m.begin(), m.end());
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
    return a.second != b.second ? a.second > b.second : a.first < b.first;
  });
  return v;
}

// Median of integers; for an even count, the mean of the two middle values (like numpy).
inline double median(std::vector<int64_t>& v) {
  const size_t n = v.size();
  const size_t mid = n / 2;
  std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
  const int64_t hi = v[mid];
  if (n % 2 == 1) return static_cast<double>(hi);
  const int64_t lo = *std::max_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid));
  return (static_cast<double>(lo) + static_cast<double>(hi)) / 2.0;
}

}  // namespace detail

// Deterministic tab-separated report. Identical text from both implementations means they agree.
inline void write_report(Aggregates& a, std::ostream& out) {
  out << "rows\t" << a.rows << "\n";
  out << "bad_rows\t" << a.bad_rows << "\n";

  std::vector<std::pair<std::string, uint64_t>> boroughs;
  for (const auto& [k, v] : a.borough) boroughs.emplace_back(k, v.rows);
  std::sort(boroughs.begin(), boroughs.end(), [](const auto& x, const auto& y) {
    return x.second != y.second ? x.second > y.second : x.first < y.first;
  });
  out << std::fixed << std::setprecision(3);
  for (const auto& [name, rows] : boroughs) {
    BoroughStats& b = slot(a.borough, name);
    out << "borough\t" << name << "\t" << rows << "\t" << b.close_seconds.size() << "\t";
    if (b.close_seconds.empty()) {
      out << "NA";
    } else {
      out << detail::median(b.close_seconds) / 3600.0;
    }
    out << "\n";
  }
  for (const auto& [k, v] : detail::by_count_desc(a.agency)) out << "agency\t" << k << "\t" << v << "\n";
  for (const auto& [k, v] : detail::by_count_desc(a.complaint_type)) out << "complaint_type\t" << k << "\t" << v << "\n";
  std::vector<std::pair<std::string, uint64_t>> months(a.month.begin(), a.month.end());
  std::sort(months.begin(), months.end());
  for (const auto& [k, v] : months) out << "month\t" << k << "\t" << v << "\n";
}

}  // namespace city311
