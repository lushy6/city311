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
//
// Two ways to compute the same top k:
//   search_exhaustive : term at a time, scores every posting of every query term.
//   search_block_max_wand : document at a time with block-max WAND (Ding & Suel, SIGIR 2011). Postings are
//     grouped in blocks of kBlock; each block stores its last doc id and an upper bound on any score in it.
//     Documents whose summed bounds cannot beat the current k-th score are skipped without being scored.
// Both add each document's per-term float scores in sorted term order with the same per-posting function,
// so their scores are bit-identical and their top k (ties by lower doc id) is identical, not approximately
// equal. search() uses block-max WAND once prepare_pruning() has built the bounds for that scorer.
// Bit-identity needs ISO floating point (no -ffast-math, /fp:fast or FMA contraction of the score sums).
// Searches are const and may run concurrently; add_document, set_bm25f and prepare_pruning must not.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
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
  static constexpr size_t kBlock = 64;  // postings per block-max block

  // Documents must be added with consecutive ids starting at 0 (doc id == insertion order).
  void add_document(const FieldTokens& fields) {
    const uint32_t doc = static_cast<uint32_t>(doc_length_.size());
    prepared_ = {false, false};  // statistics change, so every bound is stale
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

  // Weights > 0, 0 <= b <= 1 and k1 > 0 make every posting's score finite and strictly positive, which both
  // search paths rely on: b > 1 can make a length norm zero or negative, and a zero weight scores a posting
  // exactly 0, which the exhaustive path's "accumulator is 0 = not seen yet" test would count twice.
  void set_bm25f(const Bm25fParams& params) {
    if (!(params.k1 > 0.0)) throw std::invalid_argument("BM25F k1 must be > 0");
    for (size_t f = 0; f < kFields; ++f) {
      if (!(params.weight[f] > 0.0)) throw std::invalid_argument("BM25F field weights must be > 0");
      if (!(params.b[f] >= 0.0 && params.b[f] <= 1.0)) throw std::invalid_argument("BM25F b must be in [0, 1]");
    }
    params_ = params;
    prepared_[1] = false;  // BM25F bounds depend on the parameters; plain BM25 bounds do not
  }

  // Builds per-block score bounds for BM25 and BM25F so search() can use block-max WAND. Call after the
  // last add_document and after set_bm25f; until then (and for the term-frequency baseline) search() is
  // exhaustive. One pass over the postings per scorer.
  void prepare_pruning() {
    const size_t terms = postings_.size();
    block_last_.assign(terms, {});
    for (size_t t = 0; t < terms; ++t) {
      const std::vector<Posting>& list = postings_[t];
      for (size_t i = 0; i < list.size(); i += kBlock) block_last_[t].push_back(list[std::min(list.size(), i + kBlock) - 1].doc);
    }
    for (const Scoring scoring : {Scoring::Bm25, Scoring::Bm25F}) {
      const size_t m = mode(scoring);
      const Stats st = stats();
      block_max_[m].assign(terms, {});
      term_max_[m].assign(terms, 0.0f);
      for (size_t t = 0; t < terms; ++t) {
        const std::vector<Posting>& list = postings_[t];
        const double idf = idf_of(list.size(), st);
        for (size_t i = 0; i < list.size(); i += kBlock) {
          float hi = 0.0f;
          for (size_t j = i; j < std::min(list.size(), i + kBlock); ++j) hi = std::max(hi, static_cast<float>(posting_score(list[j], idf, scoring, st)));
          hi = std::nextafter(hi, std::numeric_limits<float>::infinity());  // never below the float score it bounds
#ifdef CITY311_BROKEN_BLOCK_BOUND
          hi *= 0.97f;  // deliberate bug for the must-fail test: bounds 3% too low
#endif
          block_max_[m][t].push_back(hi);
          term_max_[m][t] = std::max(term_max_[m][t], hi);
        }
      }
      prepared_[m] = true;
    }
  }
  [[nodiscard]] bool pruning_ready(Scoring scoring) const { return scoring != Scoring::TermFrequency && prepared_[mode(scoring)]; }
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
    return pruning_ready(scoring) ? search_block_max_wand(query, k, scoring) : search_exhaustive(query, k, scoring);
  }

  [[nodiscard]] std::vector<Hit> search_exhaustive(std::string_view query, size_t k, Scoring scoring = Scoring::Bm25) const {
    const std::vector<uint32_t> terms = query_terms(query);
    thread_local std::vector<float> acc;
    thread_local std::vector<uint32_t> touched;
    if (acc.size() < doc_length_.size()) acc.assign(doc_length_.size(), 0.0f);
    touched.clear();

    const Stats st = stats();
    for (const uint32_t id : terms) {
      const std::vector<Posting>& list = postings_[id];
      const double idf = idf_of(list.size(), st);
      for (const Posting& p : list) {
        if (acc[p.doc] == 0.0f) touched.push_back(p.doc);  // exact: every posting scores > 0 (see set_bm25f)
        acc[p.doc] += static_cast<float>(posting_score(p, idf, scoring, st));
      }
    }

    std::vector<Hit> hits;
    hits.reserve(touched.size());
    for (uint32_t d : touched) {
      hits.push_back({d, acc[d]});
      acc[d] = 0.0f;  // reset only what this query touched
    }
    const size_t take = std::min(k, hits.size());
    std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(take), hits.end(), better);
    hits.resize(take);
    return hits;
  }

  // Exact top k by block-max WAND; requires prepare_pruning() for this scorer (BM25 or BM25F).
  [[nodiscard]] std::vector<Hit> search_block_max_wand(std::string_view query, size_t k, Scoring scoring) const {
    if (!pruning_ready(scoring)) return search_exhaustive(query, k, scoring);
    k = std::min(k, doc_length_.size());  // a huge k must not size the heap
    const std::vector<uint32_t> terms = query_terms(query);
    const size_t m = mode(scoring);
    const Stats st = stats();

    std::vector<Cursor> cursors;  // in sorted term order: the order a document's term scores are added
    cursors.reserve(terms.size());
    for (const uint32_t id : terms) {
      cursors.push_back({&postings_[id], &block_last_[id], &block_max_[m][id], idf_of(postings_[id].size(), st), term_max_[m][id]});
    }
    // Float sums of float terms can round above the double sum of their bounds by about one ulp per term.
    const double slack = 1.0 + 1e-6 * static_cast<double>(terms.size() + 1);

    std::vector<Hit> heap;  // the k best so far; front() is the worst of them
    heap.reserve(k + 1);
    const auto worse = [](const Hit& a, const Hit& b) { return better(a, b); };  // max-heap on "worse" = min-heap on rank
    std::vector<Cursor*> order;
    for (Cursor& c : cursors) order.push_back(&c);

    while (k > 0) {
      std::sort(order.begin(), order.end(), [](const Cursor* a, const Cursor* b) { return a->doc() < b->doc(); });
      const bool full = heap.size() == k;
      const double theta = full ? static_cast<double>(heap.front().score) : 0.0;
      // A document can only enter the top k if its score is strictly above theta: documents arrive in
      // increasing id order, so an equal score loses the tie to every document already held.
      const auto can_beat = [&](double bound) { return !full || bound * slack > theta; };

      // Pivot: the first position where the summed whole-list bounds could beat theta.
      size_t p = order.size();
      double bound = 0.0;
      for (size_t i = 0; i < order.size() && order[i]->doc() != kEnd; ++i) {
        bound += order[i]->term_max;
        if (can_beat(bound)) {
          p = i;
          break;
        }
      }
      if (p == order.size()) break;  // nothing left can enter the top k
      const uint32_t pivot = order[p]->doc();
      while (p + 1 < order.size() && order[p + 1]->doc() == pivot) ++p;

      // Tighter check with the bounds of the blocks that would hold the pivot.
      double block_bound = 0.0;
      for (size_t i = 0; i <= p; ++i) block_bound += order[i]->block_max_at(pivot);

      if (can_beat(block_bound)) {
        if (order[0]->doc() == pivot) {
          float score = 0.0f;
          for (Cursor& c : cursors) {
            if (c.doc() == pivot) score += static_cast<float>(posting_score(c.posting(), c.idf, scoring, st));
          }
          const Hit h{pivot, score};
          if (!full) {
            heap.push_back(h);
            std::push_heap(heap.begin(), heap.end(), worse);
          } else if (better(h, heap.front())) {
            std::pop_heap(heap.begin(), heap.end(), worse);
            heap.back() = h;
            std::push_heap(heap.begin(), heap.end(), worse);
          }
          for (size_t i = 0; i <= p; ++i) order[i]->advance_to(pivot + 1);
        } else {
          // Lists before the pivot cannot reach theta on their own for any document below the pivot.
          for (size_t i = 0; i < p; ++i) order[i]->advance_to(pivot);
        }
      } else {
        // No document in [pivot, next) can beat theta: in the lists up to p it lies in the blocks just
        // bounded, and every later list starts at or after `next`.
        uint32_t next = p + 1 < order.size() ? order[p + 1]->doc() : kEnd;
        for (size_t i = 0; i <= p; ++i) next = std::min(next, order[i]->block_end_after(pivot));
        for (size_t i = 0; i <= p; ++i) order[i]->advance_to(next);
      }
    }

    std::sort(heap.begin(), heap.end(), better);
    return heap;
  }

 private:
  struct Posting {
    uint32_t doc;
    std::array<uint8_t, kFields> tf;  // term frequency in each field
  };

  static constexpr uint32_t kEnd = std::numeric_limits<uint32_t>::max();

  static bool better(const Hit& a, const Hit& b) { return a.score != b.score ? a.score > b.score : a.doc < b.doc; }
  static size_t mode(Scoring scoring) { return scoring == Scoring::Bm25F ? 1 : 0; }

  struct Stats {
    double n_docs, avgdl;
    std::array<double, kFields> avg_field;
  };

  [[nodiscard]] Stats stats() const {
    Stats st{static_cast<double>(doc_length_.size()), average_length(), {}};
    for (size_t f = 0; f < kFields; ++f) {
      const double avg = doc_length_.empty() ? 0.0 : static_cast<double>(field_total_[f]) / st.n_docs;
      st.avg_field[f] = avg > 0.0 ? avg : 1.0;  // an empty field is never length-normalised against 0
    }
    return st;
  }

  static double idf_of(size_t df, const Stats& st) {
    const double n_t = static_cast<double>(df);
    return std::log(1.0 + (st.n_docs - n_t + 0.5) / (n_t + 0.5));
  }

  // One posting's contribution to its document's score. Both search paths call exactly this.
  [[nodiscard]] double posting_score(const Posting& p, double idf, Scoring scoring, const Stats& st) const {
    if (scoring == Scoring::Bm25F) {
      const auto& len = field_length_[p.doc];
      double tf_prime = 0.0;
      for (size_t f = 0; f < kFields; ++f) {
        if (p.tf[f] == 0) continue;
        const double norm = 1.0 - params_.b[f] + params_.b[f] * static_cast<double>(len[f]) / st.avg_field[f];
        tf_prime += params_.weight[f] * static_cast<double>(p.tf[f]) / norm;
      }
      return idf * tf_prime / (params_.k1 + tf_prime);
    }
    double tf = 0.0;
    for (size_t f = 0; f < kFields; ++f) tf += p.tf[f];
    if (scoring == Scoring::Bm25) {
      const double dl = static_cast<double>(doc_length_[p.doc]);
      const double norm = kK1 * (1.0 - kB + kB * dl / st.avgdl);
      return idf * tf * (kK1 + 1.0) / (tf + norm);
    }
    return tf;
  }

  // Distinct known query terms, sorted by text (the order scores are summed in).
  [[nodiscard]] std::vector<uint32_t> query_terms(std::string_view query) const {
    std::vector<std::string> words;
    tokenize(query, words);
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end()), words.end());
    std::vector<uint32_t> ids;
    for (const std::string& w : words) {
      const auto it = dictionary_.find(w);
      if (it != dictionary_.end()) ids.push_back(it->second);
    }
    return ids;
  }

  // A position in one term's posting list, with that list's block bounds.
  struct Cursor {
    const std::vector<Posting>* list;
    const std::vector<uint32_t>* last;  // last doc id of each block
    const std::vector<float>* max;      // score bound of each block
    double idf;
    float term_max;
    size_t pos = 0;
    size_t shallow = 0;  // block used by the last block_max_at; only moves forward

    [[nodiscard]] uint32_t doc() const { return pos < list->size() ? (*list)[pos].doc : kEnd; }
    [[nodiscard]] const Posting& posting() const { return (*list)[pos]; }

    // First block at or after the current one whose last doc is >= d (blocks.size() if none).
    size_t block_for(uint32_t d) {
      size_t b = std::max(shallow, pos / kBlock);
      while (b < last->size() && (*last)[b] < d) ++b;
      shallow = b;
      return b;
    }
    // Bound on this list's score for any document in [d, end of the block holding d].
    double block_max_at(uint32_t d) {
      const size_t b = block_for(d);
      return b < max->size() ? static_cast<double>((*max)[b]) : 0.0;
    }
    // First doc id after the block holding d; kEnd if the list has nothing at or after d.
    uint32_t block_end_after(uint32_t d) {
      const size_t b = block_for(d);
      return b < last->size() ? (*last)[b] + 1 : kEnd;
    }
    void advance_to(uint32_t target) {
      if (doc() >= target) return;
      size_t b = pos / kBlock;
      while (b < last->size() && (*last)[b] < target) ++b;
      if (b == last->size()) {
        pos = list->size();
        return;
      }
      const auto first = list->begin() + static_cast<std::ptrdiff_t>(std::max(pos, b * kBlock));
      const auto stop = list->begin() + static_cast<std::ptrdiff_t>(std::min(list->size(), (b + 1) * kBlock));
      pos = static_cast<size_t>(std::lower_bound(first, stop, target, [](const Posting& q, uint32_t t) { return q.doc < t; }) - list->begin());
    }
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
  // Block-max WAND bounds, indexed [mode][term] (mode 0 = BM25, 1 = BM25F); see prepare_pruning().
  std::vector<std::vector<uint32_t>> block_last_;
  std::array<std::vector<std::vector<float>>, 2> block_max_;
  std::array<std::vector<float>, 2> term_max_;
  std::array<bool, 2> prepared_{false, false};
};

}  // namespace city311
