// RFC 4180 CSV reader over an in-memory buffer.
//
// NYC 311 exports contain quoted fields, doubled quotes ("") inside quoted fields and raw
// newlines inside quoted fields, so splitting on '\n' or ',' gives wrong record counts.
// This reader is a small state machine over a string_view: fields are views into the
// buffer, except quoted fields that contain "" which are unescaped into per-record storage.
#pragma once

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace city311 {

class CsvReader {
 public:
  explicit CsvReader(std::string_view data) : data_(data) {}

  // Reads the next record into `fields`. The views stay valid until the next call.
  // Returns false at end of input. A record whose last quoted field never closes sets
  // unterminated() and is still returned, so callers can count and skip it.
  bool next(std::vector<std::string_view>& fields) {
    fields.clear();
    scratch_.clear();
    if (pos_ >= data_.size()) return false;
    unterminated_ = false;

    for (;;) {
      if (pos_ < data_.size() && data_[pos_] == '"') {
        fields.push_back(read_quoted());
      } else {
        const size_t start = pos_;
        while (pos_ < data_.size() && data_[pos_] != ',' && data_[pos_] != '\n' && data_[pos_] != '\r') {
          ++pos_;
        }
        fields.push_back(data_.substr(start, pos_ - start));
      }
      if (pos_ >= data_.size()) break;
      const char c = data_[pos_];
      if (c == ',') {
        ++pos_;
        if (pos_ >= data_.size()) {  // trailing comma at EOF: one more empty field
          fields.emplace_back();
          break;
        }
        continue;
      }
      // end of record: consume \n, \r or \r\n
      if (c == '\r' && pos_ + 1 < data_.size() && data_[pos_ + 1] == '\n') ++pos_;
      ++pos_;
      break;
    }
    ++record_number_;
    return true;
  }

  [[nodiscard]] bool unterminated() const { return unterminated_; }
  [[nodiscard]] size_t record_number() const { return record_number_; }
  [[nodiscard]] size_t position() const { return pos_; }

 private:
  std::string_view read_quoted() {
    ++pos_;  // opening quote
    const size_t start = pos_;
    bool has_escape = false;
    for (;;) {
      const size_t q = data_.find('"', pos_);
      if (q == std::string_view::npos) {  // never closed: take the rest as the field
        unterminated_ = true;
        pos_ = data_.size();
        return data_.substr(start);
      }
      if (q + 1 < data_.size() && data_[q + 1] == '"') {  // escaped quote
        has_escape = true;
        pos_ = q + 2;
        continue;
      }
      pos_ = q + 1;  // closing quote
      const std::string_view raw = data_.substr(start, q - start);
      if (!has_escape) return raw;
      std::string& out = scratch_.emplace_back();
      out.reserve(raw.size());
      for (size_t i = 0; i < raw.size(); ++i) {
        out.push_back(raw[i]);
        if (raw[i] == '"') ++i;  // skip the second quote of a "" pair
      }
      return out;
    }
  }

  std::string_view data_;
  size_t pos_ = 0;
  size_t record_number_ = 0;
  bool unterminated_ = false;
  std::deque<std::string> scratch_;  // deque: element addresses stay valid as it grows
};

}  // namespace city311
