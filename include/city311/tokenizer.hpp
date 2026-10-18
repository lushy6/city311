// Tokenizer for the search index: lowercase ASCII letters and digits, split on everything else,
// drop a few very common words. Non-ASCII bytes are treated as separators (311 text is almost
// entirely ASCII; accented names simply split, which is consistent between indexing and queries).
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace city311 {

inline bool is_stopword(std::string_view t) {
  static constexpr std::string_view kStop[] = {"a", "an", "and", "at", "by", "for", "in", "of", "on", "or", "the", "to"};
  for (std::string_view s : kStop) {
    if (t == s) return true;
  }
  return false;
}

// Appends the tokens of `text` to `out`.
inline void tokenize(std::string_view text, std::vector<std::string>& out) {
  std::string token;
  auto flush = [&] {
    if (!token.empty() && !is_stopword(token)) out.push_back(token);
    token.clear();
  };
  for (const char raw : text) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (c >= 'a' && c <= 'z') {
      token.push_back(static_cast<char>(c));
    } else if (c >= 'A' && c <= 'Z') {
      token.push_back(static_cast<char>(c - 'A' + 'a'));
    } else if (c >= '0' && c <= '9') {
      token.push_back(static_cast<char>(c));
    } else {
      flush();
    }
  }
  flush();
}

}  // namespace city311
