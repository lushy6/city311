// In-memory inverted index with BM25 ranking.
//
//   term dictionary : term -> term id
//   postings        : per term id, (doc, term frequency) pairs sorted by doc id
//   doc lengths     : token count per document, for BM25 length normalisation
//
// BM25 (Lucene-style idf, which is never negative):
//   idf(t)   = ln(1 + (N - n_t + 0.5) / (n_t + 0.5))
//   score    = sum over distinct query terms of  idf * tf * (k1 + 1) / (tf + k1 * (1 - b + b * dl / avgdl))
// with k1 = 1.2, b = 0.75. A raw term-frequency scorer is provided as an evaluation baseline.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "city311/analysis.hpp"  // StringMap, slot
#include "city311/tokenizer.hpp"

namespace city311 {

struct Hit {
  uint32_t doc;
  float score;
};

enum class Scoring { Bm25, TermFrequency };

class InvertedIndex {
 public:
  static constexpr double kK1 = 1.2;
  static constexpr double kB = 0.75;

  // Documents must be added with consecutive ids starting at 0 (doc id == insertion order).
  void add_document(const std::vector<std::string>& tokens) {
    const uint32_t doc = static_cast<uint32_t>(doc_length_.size());
    doc_length_.push_back(static_cast<uint32_t>(tokens.size()));
    total_tokens_ += tokens.size();

    scratch_ids_.clear();
    for (const std::string& t : tokens) scratch_ids_.push_back(term_id(t));
    std::sort(scratch_ids_.begin(), scratch_ids_.end());
    for (size_t i = 0; i < scratch_ids_.size();) {
      size_t j = i;
      while (j < scratch_ids_.size() && scratch_ids_[j] == scratch_ids_[i]) ++j;
      postings_[scratch_ids_[i]].push_back({doc, static_cast<uint32_t>(j - i)});
      i = j;
    }
  }

  [[nodiscard]] size_t doc_count() const { return doc_length_.size(); }
  [[nodiscard]] size_t term_count() const { return postings_.size(); }
  [[nodiscard]] size_t posting_count() const {
    size_t n = 0;
    for (const auto& p : postings_) n += p.size();
    return n;
  }
  [[nodiscard]] double average_length() const {
    return doc_length_.empty() ? 0.0 : static_cast<double>(total_tokens_) / static_cast<double>(doc_length_.size());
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
    for (const std::string& term : terms) {
      const auto it = dictionary_.find(term);
      if (it == dictionary_.end()) continue;
      const std::vector<Posting>& list = postings_[it->second];
      const double n_t = static_cast<double>(list.size());
      const double idf = std::log(1.0 + (n_docs - n_t + 0.5) / (n_t + 0.5));
      for (const Posting& p : list) {
        const double tf = static_cast<double>(p.tf);
        double s;
        if (scoring == Scoring::Bm25) {
          const double norm = kK1 * (1.0 - kB + kB * static_cast<double>(doc_length_[p.doc]) / avgdl);
          s = idf * tf * (kK1 + 1.0) / (tf + norm);
        } else {
          s = tf;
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
    uint32_t tf;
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
  std::vector<uint32_t> doc_length_;
  uint64_t total_tokens_ = 0;
  std::vector<uint32_t> scratch_ids_;
};

}  // namespace city311
