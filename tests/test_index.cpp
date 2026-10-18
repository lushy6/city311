#include <cmath>
#include <cstdlib>
#include <iostream>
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

}  // namespace

int main() {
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
