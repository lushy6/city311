// In-memory inverted index with BM25 and field-aware BM25F ranking.
//
//   term dictionary : term -> term id
//   postings        : per term id, (doc, term frequency in each of 4 fields) sorted by doc id
//   field lengths   : token count per document per field, for length normalisation
//
// A document is split into kFields fields (for 311: complaint type, detail, place, area). The index
// stores each term's frequency per field, so three scorers share one structure:
//
// BM25 (whole document as one bag of words, Lucene-style idf which is never negative):
//   idf(t)  = ln(1 + (N - n_t + 0.5) / (n_t + 0.5))
//   score   = sum over distinct query terms of  idf * tf * (k1 + 1) / (tf + k1 * (1 - b + b * dl / avgdl))
//   with k1 = 1.2, b = 0.75.
//
// BM25F (Robertson et al.): combine the fields BEFORE saturation, each with its own weight w_f and
// its own length normalisation b_f:
//   tf'     = sum over fields of  w_f * tf_f / (1 - b_f + b_f * len_f / avglen_f)
//   score   = sum over distinct query terms of  idf * tf' / (k1 + tf')
//
// A raw term-frequency scorer is kept as an evaluation baseline.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "city311/analysis.hpp"  // StringMap, slot
#include "city311/tokenizer.hpp"

namespace city311 {

constexpr size_t kFields = 4;
using FieldTokens = std::array<std::vector<std::string>, kFields>;

struct Hit {
  uint32_t doc;
  float score;
};

enum class Scoring { Bm25, TermFrequency, Bm25F };

struct Bm25fParams {
  double k1 = 1.2;
  std::array<double, kFields> weight{1.0, 1.0, 1.0, 1.0};
  std::array<double, kFields> b{0.75, 0.75, 0.75, 0.75};
};

class InvertedIndex {
 public:
  static constexpr double kK1 = 1.2;
  static constexpr double kB = 0.75;

  // Documents must be added with consecutive ids starting at 0 (doc id == insertion order).
  void add_document(const FieldTokens& fields) {
    const uint32_t doc = static_cast<uint32_t>(doc_length_.size());
    std::array<uint16_t, kFields> lengths{};
    uint64_t doc_tokens = 0;
    scratch_.clear();
    for (size_t f = 0; f < kFields; ++f) {
      lengths[f] = static_cast<uint16_t>(std::min<size_t>(fields[f].size(), 65535));  // a field has far fewer tokens
      doc_tokens += fields[f].size();
      field_total_[f] += fields[f].size();
      for (const std::string& t : fields[f]) scratch_.emplace_back(term_id(t), static_cast<uint8_t>(f));
    }
    field_length_.push_back(lengths);
    doc_length_.push_back(static_cast<uint32_t>(doc_tokens));

    std::sort(scratch_.begin(), scratch_.end());
    for (size_t i = 0; i < scratch_.size();) {
      Posting p{doc, {0, 0, 0, 0}};
      const uint32_t id = scratch_[i].first;
      for (; i < scratch_.size() && scratch_[i].first == id; ++i) {
        uint8_t& tf = p.tf[scratch_[i].second];
        if (tf < 255) ++tf;  // a term repeated >255 times in one field is saturated
      }
      postings_[id].push_back(p);
    }
  }

  // Convenience for a single bag of words: everything goes into field 0.
  void add_document(const std::vector<std::string>& tokens) {
    FieldTokens fields;
    fields[0] = tokens;
    add_document(fields);
  }

  void set_bm25f(const Bm25fParams& params) { params_ = params; }
  [[nodiscard]] const Bm25fParams& bm25f() const { return params_; }

  [[nodiscard]] size_t doc_count() const { return doc_length_.size(); }
  [[nodiscard]] size_t term_count() const { return postings_.size(); }
  [[nodiscard]] size_t posting_count() const {
    size_t n = 0;
    for (const auto& p : postings_) n += p.size();
    return n;
  }
  [[nodiscard]] double average_length() const {
    uint64_t total = 0;
    for (uint64_t t : field_total_) total += t;
    return doc_length_.empty() ? 0.0 : static_cast<double>(total) / static_cast<double>(doc_length_.size());
  }
  // Number of documents containing `term` (already lower-cased/tokenised), 0 if unknown.
  [[nodiscard]] size_t document_frequency(std::string_view term) const {
    const auto it = dictionary_.find(term);
    return it == dictionary_.end() ? 0 : postings_[it->second].size();
  }

  // Top-k documents for `query`, best first; ties broken by lower doc id so results are stable.
  [[nodiscard]] std::vector<Hit> search(std::string_view query, size_t k, Scoring scoring = Scoring::Bm25) const {
    std::vector<std::string> terms;
    tokenize(query, terms);
    std::sort(terms.begin(), terms.end());
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());

    thread_local std::vector<float> acc;
    thread_local std::vector<uint32_t> touched;
    if (acc.size() < doc_length_.size()) acc.assign(doc_length_.size(), 0.0f);
    touched.clear();

    const double n_docs = static_cast<double>(doc_length_.size());
    const double avgdl = average_length();
    std::array<double, kFields> avg_field{};
    for (size_t f = 0; f < kFields; ++f) {
      const double avg = doc_length_.empty() ? 0.0 : static_cast<double>(field_total_[f]) / n_docs;
      avg_field[f] = avg > 0.0 ? avg : 1.0;  // an empty field is never length-normalised against 0
    }

    for (const std::string& term : terms) {
      const auto it = dictionary_.find(term);
      if (it == dictionary_.end()) continue;
      const std::vector<Posting>& list = postings_[it->second];
      const double n_t = static_cast<double>(list.size());
      const double idf = std::log(1.0 + (n_docs - n_t + 0.5) / (n_t + 0.5));
      for (const Posting& p : list) {
        double s;
        if (scoring == Scoring::Bm25F) {
          const auto& len = field_length_[p.doc];
          double tf_prime = 0.0;
          for (size_t f = 0; f < kFields; ++f) {
            if (p.tf[f] == 0) continue;
            const double norm = 1.0 - params_.b[f] + params_.b[f] * static_cast<double>(len[f]) / avg_field[f];
            tf_prime += params_.weight[f] * static_cast<double>(p.tf[f]) / norm;
          }
          s = idf * tf_prime / (params_.k1 + tf_prime);
        } else {
          double tf = 0.0;
          for (size_t f = 0; f < kFields; ++f) tf += p.tf[f];
          if (scoring == Scoring::Bm25) {
            const double dl = static_cast<double>(doc_length_[p.doc]);
            const double norm = kK1 * (1.0 - kB + kB * dl / avgdl);
            s = idf * tf * (kK1 + 1.0) / (tf + norm);
          } else {
            s = tf;
          }
        }
        if (acc[p.doc] == 0.0f) touched.push_back(p.doc);
        acc[p.doc] += static_cast<float>(s);
      }
    }

    std::vector<Hit> hits;
    hits.reserve(touched.size());
    for (uint32_t d : touched) {
      hits.push_back({d, acc[d]});
      acc[d] = 0.0f;  // reset only what this query touched
    }
    const auto better = [](const Hit& a, const Hit& b) {
      return a.score != b.score ? a.score > b.score : a.doc < b.doc;
    };
    const size_t take = std::min(k, hits.size());
    std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(take), hits.end(), better);
    hits.resize(take);
    return hits;
  }

 private:
  struct Posting {
    uint32_t doc;
    std::array<uint8_t, kFields> tf;  // term frequency in each field
  };

  uint32_t term_id(const std::string& t) {
    const auto it = dictionary_.find(t);
    if (it != dictionary_.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(postings_.size());
    dictionary_.emplace(t, id);
    postings_.emplace_back();
    return id;
  }

  StringMap<uint32_t> dictionary_;
  std::vector<std::vector<Posting>> postings_;
  std::vector<std::array<uint16_t, kFields>> field_length_;  // per-field token counts (BM25F)
  std::vector<uint32_t> doc_length_;                          // total token count (BM25): 4 bytes per doc keeps the hot loop cache-friendly
  std::array<uint64_t, kFields> field_total_{};
  Bm25fParams params_;
  std::vector<std::pair<uint32_t, uint8_t>> scratch_;
};

}  // namespace city311
