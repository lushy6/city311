#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "city311/inverted_index.hpp"
#include "city311/tokenizer.hpp"

namespace {

int failures = 0;

#define CHECK(cond)                                                             \
  do {                                                                          \
    if (!(cond)) {                                                              \
      std::cerr << __FILE__ << ":" << __LINE__ << " CHECK failed: " #cond "\n"; \
      ++failures;                                                               \
    }                                                                           \
  } while (0)

bool near(double a, double b, double tol = 1e-4) { return std::fabs(a - b) <= tol; }

std::vector<std::string> tokens_of(std::string_view text) {
  std::vector<std::string> t;
  city311::tokenize(text, t);
  return t;
}

void tokenizer_rules() {
  CHECK((tokens_of("Noise - Street/Sidewalk") == std::vector<std::string>{"noise", "street", "sidewalk"}));
  CHECK((tokens_of("The Rat, and the 2nd Avenue!") == std::vector<std::string>{"rat", "2nd", "avenue"}));
  CHECK(tokens_of("").empty());
  CHECK(tokens_of("  ---  ").empty());
  CHECK((tokens_of("HEAT/HOT WATER") == std::vector<std::string>{"heat", "hot", "water"}));
}

// Corpus: d0 "rat rat sighting", d1 "rat sighting restaurant", d2 "noise party".
// Expected values were computed independently from the BM25 formula (k1=1.2, b=0.75, N=3, avgdl=8/3).
city311::InvertedIndex tiny_index() {
  city311::InvertedIndex idx;
  idx.add_document(tokens_of("rat rat sighting"));
  idx.add_document(tokens_of("rat sighting restaurant"));
  idx.add_document(tokens_of("noise party"));
  return idx;
}

void index_statistics() {
  const auto idx = tiny_index();
  CHECK(idx.doc_count() == 3);
  CHECK(idx.term_count() == 5);  // rat sighting restaurant noise party
  CHECK(idx.posting_count() == 7);
  CHECK(near(idx.average_length(), 8.0 / 3.0, 1e-9));
  CHECK(idx.document_frequency("rat") == 2);
  CHECK(idx.document_frequency("nothing") == 0);
}

void bm25_matches_hand_computation() {
  const auto idx = tiny_index();
  const auto hits = idx.search("rat", 10);
  CHECK(hits.size() == 2);
  CHECK(hits[0].doc == 0 && near(hits[0].score, 0.624307));  // tf=2 beats tf=1
  CHECK(hits[1].doc == 1 && near(hits[1].score, 0.447139));

  const auto two = idx.search("rat sighting", 10);
  CHECK(two.size() == 2);
  CHECK(two[0].doc == 0 && near(two[0].score, 1.071445));
  CHECK(two[1].doc == 1 && near(two[1].score, 0.894277));

  const auto rare = idx.search("noise", 10);
  CHECK(rare.size() == 1 && rare[0].doc == 2 && near(rare[0].score, 1.092569));
}

void ties_break_by_doc_id_and_k_limits() {
  const auto idx = tiny_index();
  // "sighting" gives docs 0 and 1 different scores only through length: they tie at 0.447139.
  const auto hits = idx.search("sighting", 10);
  CHECK(hits.size() == 2);
  CHECK(hits[0].doc == 0 && hits[1].doc == 1);
  CHECK(idx.search("sighting", 1).size() == 1);
  CHECK(idx.search("sighting", 0).empty());
}

void query_edge_cases() {
  const auto idx = tiny_index();
  CHECK(idx.search("", 5).empty());
  CHECK(idx.search("the of and", 5).empty());       // only stopwords
  CHECK(idx.search("zebra", 5).empty());            // unknown term
  CHECK(idx.search("RAT", 5).size() == 2);          // case-insensitive
  CHECK(idx.search("rat rat rat", 5)[0].score == idx.search("rat", 5)[0].score);  // repeats don't stack
  CHECK(idx.search("rat zebra", 5).size() == 2);    // unknown terms are ignored
}

void repeated_queries_are_independent() {
  // The accumulator is reused between queries; a stale score would change a later answer.
  const auto idx = tiny_index();
  const auto first = idx.search("rat sighting", 10);
  (void)idx.search("noise", 10);
  const auto again = idx.search("rat sighting", 10);
  CHECK(first.size() == again.size());
  for (size_t i = 0; i < first.size(); ++i) {
    CHECK(first[i].doc == again[i].doc && first[i].score == again[i].score);
  }
}

void term_frequency_baseline() {
  const auto idx = tiny_index();
  const auto hits = idx.search("rat", 10, city311::Scoring::TermFrequency);
  CHECK(hits.size() == 2);
  CHECK(hits[0].doc == 0 && hits[0].score == 2.0f);
  CHECK(hits[1].doc == 1 && hits[1].score == 1.0f);
}

void bm25_prefers_rarer_terms() {
  // "common" appears in every document, "rare" in one. A document with the rare term wins.
  city311::InvertedIndex idx;
  idx.add_document(tokens_of("common rare"));
  idx.add_document(tokens_of("common filler"));
  idx.add_document(tokens_of("common filler"));
  const auto hits = idx.search("common rare", 3);
  CHECK(hits.size() == 3);
  CHECK(hits[0].doc == 0);
  CHECK(hits[0].score > hits[1].score);
}

using Tokens = std::vector<std::string>;

city311::FieldTokens fields_of(Tokens type, Tokens detail, Tokens place, Tokens area) {
  return {std::move(type), std::move(detail), std::move(place), std::move(area)};
}

city311::Bm25fParams params(double w0, double b0) {
  city311::Bm25fParams p;  // k1 = 1.2
  p.weight = {w0, 1.0, 1.0, 1.0};
  p.b = {b0, 0.75, 0.75, 0.75};
  return p;
}

void bm25f_matches_hand_computation() {
  // Reference values computed independently (Python) from the BM25F formula, w = {2,1,1,1}, b0 = 0.
  city311::InvertedIndex idx;
  idx.add_document(fields_of({"noise", "street", "sidewalk"}, {}, {"west", "108", "street"}, {}));
  idx.add_document(fields_of({"noise"}, {}, {"west", "108", "street"}, {}));
  idx.add_document(fields_of({"rat"}, {}, {"broadway"}, {}));
  idx.set_bm25f(params(2.0, 0.0));

  const auto both = idx.search("noise sidewalk", 10, city311::Scoring::Bm25F);
  CHECK(both.size() == 2);
  CHECK(both[0].doc == 0 && near(both[0].score, 0.906771));
  CHECK(both[1].doc == 1 && near(both[1].score, 0.293752));

  const auto one = idx.search("noise", 10, city311::Scoring::Bm25F);
  CHECK(one.size() == 2);
  CHECK(near(one[0].score, 0.293752) && near(one[1].score, 0.293752));
  CHECK(one[0].doc == 0 && one[1].doc == 1);  // exact tie: lower doc id first
}

// The real failure mode on 311 data: a query for complaint "Noise - Street/Sidewalk" at "West 108 Street".
// Plain BM25 prefers a decoy with complaint type "Noise" (short, so length normalisation favours it) over
// the true match; BM25F, which scores the complaint-type field on its own with no length penalty, does not.
void bm25f_fixes_the_decoy_failure() {
  const Tokens long_detail = {"loud", "music", "party", "residential", "building", "entrance"};
  city311::InvertedIndex idx;
  idx.add_document(fields_of({"noise", "street", "sidewalk"}, long_detail, {"west", "108", "street"}, {"manhattan", "nypd"}));  // 0: true match
  idx.add_document(fields_of({"noise"}, {"construction"}, {"west", "108", "street"}, {"manhattan", "nypd"}));                  // 1: decoy
  for (int i = 0; i < 10; ++i) {
    idx.add_document(fields_of({"noise", "street", "sidewalk"}, long_detail, {"avenue", std::to_string(i)}, {"queens", "nypd"}));
  }
  for (int i = 0; i < 6; ++i) {
    idx.add_document(fields_of({"noise"}, {"construction"}, {"avenue", std::to_string(i)}, {"bronx", "nypd"}));
  }
  for (int i = 0; i < 6; ++i) {
    idx.add_document(fields_of({"heat", "hot", "water"}, {"entire", "building"}, {"east", std::to_string(50 + i), "street"}, {"manhattan", "hpd"}));
  }
  const std::string query = "noise street sidewalk west 108 manhattan";

  const auto plain = idx.search(query, 2, city311::Scoring::Bm25);
  CHECK(plain.size() == 2 && plain[0].doc == 1);  // the decoy wins under plain BM25 (7.2325 vs 6.2689)

  idx.set_bm25f(params(2.0, 0.0));
  const auto fielded = idx.search(query, 2, city311::Scoring::Bm25F);
  CHECK(fielded.size() == 2 && fielded[0].doc == 0);  // the true match wins under BM25F (3.2494 vs 2.6753)
}

void bm25f_is_finite_with_empty_fields_and_saturated_counts() {
  city311::InvertedIndex idx;
  idx.add_document(fields_of({"zebra"}, {}, {}, {}));                      // three empty fields everywhere else
  idx.add_document(fields_of(Tokens(300, "zebra"), {}, {}, {}));           // 300 repeats saturate the 8-bit counter
  idx.set_bm25f(params(3.0, 0.0));
  const auto hits = idx.search("zebra", 5, city311::Scoring::Bm25F);
  CHECK(hits.size() == 2);
  for (const auto& h : hits) CHECK(std::isfinite(h.score) && h.score > 0.0f);
  CHECK(hits[0].doc == 1);  // more occurrences still scores higher
}

bool same_hits(const std::vector<city311::Hit>& a, const std::vector<city311::Hit>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].doc != b[i].doc || a[i].score != b[i].score) return false;  // bit-identical, not approximately equal
  }
  return true;
}

// Block-max WAND must return exactly the exhaustive top k. Random corpora with a skewed vocabulary (long
// posting lists spanning many blocks), duplicated documents (exact score ties across blocks), queries with
// repeated and unknown words, k from 1 to more than the corpus, both scorers and several BM25F settings.
void block_max_wand_matches_exhaustive() {
  size_t compared = 0;
  for (uint32_t seed = 1; seed <= 12; ++seed) {
    std::mt19937 rng(seed);
    const size_t vocab = 20 + seed * 7;
    std::vector<std::string> words;
    for (size_t i = 0; i < vocab; ++i) words.push_back("w" + std::to_string(i));
    auto word = [&] {  // roughly Zipf: low indexes are common
      const double u = std::uniform_real_distribution<double>(0.0, 1.0)(rng);
      return words[std::min(vocab - 1, static_cast<size_t>(std::pow(u, 2.5) * static_cast<double>(vocab)))];
    };
    city311::InvertedIndex idx;
    std::vector<city311::FieldTokens> made;
    const size_t docs = 500 + seed * 250;
    for (size_t d = 0; d < docs; ++d) {
      city311::FieldTokens f;
      if (!made.empty() && rng() % 10 == 0) {
        f = made[rng() % made.size()];  // exact duplicate of an earlier document
      } else {
        for (size_t fi = 0; fi < city311::kFields; ++fi) {
          const size_t n = rng() % (fi == 1 ? 9 : 4);
          for (size_t t = 0; t < n; ++t) f[fi].push_back(word());
        }
      }
      made.push_back(f);
      idx.add_document(f);
    }
    for (int setting = 0; setting < 3; ++setting) {
      city311::Bm25fParams p;
      if (setting == 1) {
        p.weight = {1.0, 0.5, 1.0, 1.0};
        p.b = {0.0, 0.75, 0.0, 0.75};
      } else if (setting == 2) {
        p.weight = {4.0, 0.5, 2.0, 0.5};
        p.b = {0.5, 0.75, 0.0, 0.0};
        p.k1 = 2.0;
      }
      idx.set_bm25f(p);
      CHECK(!idx.pruning_ready(city311::Scoring::Bm25F));  // new parameters make old bounds stale
      idx.prepare_pruning();
      CHECK(idx.pruning_ready(city311::Scoring::Bm25) && idx.pruning_ready(city311::Scoring::Bm25F));
      CHECK(!idx.pruning_ready(city311::Scoring::TermFrequency));
      for (int qi = 0; qi < 60; ++qi) {
        std::string q;
        const size_t len = 1 + rng() % 6;
        for (size_t t = 0; t < len; ++t) q += (rng() % 12 == 0 ? std::string("unknownword") : word()) + " ";
        if (qi % 7 == 0) q += q;  // repeated words count once
        for (const size_t k : {size_t{1}, size_t{3}, size_t{10}, size_t{50}, docs + 5}) {
          for (const auto scoring : {city311::Scoring::Bm25, city311::Scoring::Bm25F}) {
            const auto a = idx.search_exhaustive(q, k, scoring);
            const auto b = idx.search_block_max_wand(q, k, scoring);
            const bool same = same_hits(a, b);
            CHECK(same);
            if (!same) std::cerr << "  seed " << seed << " setting " << setting << " k " << k << " query '" << q << "'\n";
            CHECK(same_hits(idx.search(q, k, scoring), b));  // search() uses the pruned path once prepared
            ++compared;
          }
        }
      }
    }
  }
  CHECK(compared == 12 * 3 * 60 * 5 * 2);
}

// Adding a document after prepare_pruning() makes the bounds stale; search() must fall back, not use them.
void stale_bounds_are_not_used() {
  auto idx = tiny_index();
  idx.prepare_pruning();
  CHECK(idx.pruning_ready(city311::Scoring::Bm25));
  idx.add_document(tokens_of("rat rat rat rat"));
  CHECK(!idx.pruning_ready(city311::Scoring::Bm25));
  const auto hits = idx.search("rat", 1);
  CHECK(same_hits(hits, idx.search_exhaustive("rat", 1)));
  CHECK(same_hits(idx.search_block_max_wand("rat", 2, city311::Scoring::Bm25), idx.search_exhaustive("rat", 2)));
}

// Review findings: a zero field weight scored postings exactly 0, which put a document into the exhaustive
// result twice (so zero weights are now rejected); a huge k used to throw on the pruned path.
void zero_scores_huge_k_and_invalid_params() {
  city311::InvertedIndex idx;
  idx.add_document(fields_of({"rat"}, {"mouse"}, {}, {}));
  idx.add_document(fields_of({}, {"rat", "mouse"}, {}, {}));
  idx.add_document(fields_of({}, {"rat"}, {}, {}));
  city311::Bm25fParams p;
  p.weight = {1.0, 1e-3, 1.0, 1.0};  // the smallest kind of weight still allowed: tiny but positive
  idx.set_bm25f(p);
  idx.prepare_pruning();
  const auto exh = idx.search_exhaustive("mouse rat", 20, city311::Scoring::Bm25F);
  CHECK(exh.size() == 3);  // each document once
  CHECK(same_hits(exh, idx.search_block_max_wand("mouse rat", 20, city311::Scoring::Bm25F)));
  for (const auto& h : exh) CHECK(h.score > 0.0f);

  const size_t huge = size_t{1} << 61;
  CHECK(same_hits(idx.search_block_max_wand("rat", huge, city311::Scoring::Bm25), idx.search_exhaustive("rat", huge)));

  auto rejects = [&](city311::Bm25fParams bad) {
    try {
      idx.set_bm25f(bad);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  city311::Bm25fParams bad = p;
  bad.k1 = 0.0;
  CHECK(rejects(bad));
  bad = p;
  bad.b[1] = 1.5;
  CHECK(rejects(bad));
  bad = p;
  bad.weight[2] = -1.0;
  CHECK(rejects(bad));
  bad = p;
  bad.weight[1] = 0.0;
  CHECK(rejects(bad));
  CHECK(idx.pruning_ready(city311::Scoring::Bm25F));  // a rejected setting leaves the index as it was
}

}  // namespace

int main() {
  zero_scores_huge_k_and_invalid_params();
  block_max_wand_matches_exhaustive();
  stale_bounds_are_not_used();
  bm25f_matches_hand_computation();
  bm25f_fixes_the_decoy_failure();
  bm25f_is_finite_with_empty_fields_and_saturated_counts();
  tokenizer_rules();
  index_statistics();
  bm25_matches_hand_computation();
  ties_break_by_doc_id_and_k_limits();
  query_edge_cases();
  repeated_queries_are_independent();
  term_frequency_baseline();
  bm25_prefers_rarer_terms();
  if (failures == 0) std::cout << "test_index: all checks passed\n";
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
