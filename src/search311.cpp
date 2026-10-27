// search311: BM25 / BM25F search over NYC 311 service requests.
//
//   search311 query [--k N] [--bm25f SPEC] [--scoring bm25|bm25f] [--query "text" ...] file.csv ...
//   search311 eval  --queries q.tsv [--k N] [--repeat R] [--threads T] [--bm25f SPEC] [--per-query] file.csv ...
//   search311 tune  --queries q.tsv [--k N] file.csv ...      (grid search of BM25F parameters)
//
// Each request becomes one document with four fields:
//   0 type    complaint type
//   1 detail  descriptor, location type
//   2 place   street name
//   3 area    borough, agency
// Free-text resolution notes are deliberately not indexed (~98% boilerplate: 555 distinct values in 336k rows).
//
// SPEC is "w0,w1,w2,w3,b0,b1,b2,b3[,k1]": field weights, then per-field length-normalisation strengths.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX  // windows.h otherwise defines min/max macros that break std::min/std::max
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

#include "city311/csv.hpp"
#include "city311/inverted_index.hpp"
#include "city311/mapped_file.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using city311::Bm25fParams;
using city311::Hit;
using city311::Scoring;

// BM25F parameters chosen by `search311 tune` on the training queries (eval/queries.tsv, full-year corpus):
// no length normalisation for the short, structured type and place fields (b = 0), and the free-form detail
// field weighted half. Five configurations tied for best (nDCG@10 0.9903); this is the simplest of them.
// Re-run the tuner and update these if the fields or the data change.
Bm25fParams default_params() {
  Bm25fParams p;
  p.weight = {1.0, 0.5, 1.0, 1.0};
  p.b = {0.0, 0.75, 0.0, 0.75};
  return p;
}

double seconds_since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

double peak_memory_mib() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS pmc;
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) return static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
  return 0.0;
#else
  struct rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  return static_cast<double>(ru.ru_maxrss) / 1024.0;  // KiB on Linux
#endif
}

// Maps repeated strings to small integers so per-document metadata stays compact.
class Interner {
 public:
  uint32_t intern(std::string_view s) {
    const auto it = ids_.find(s);
    if (it != ids_.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(names_.size());
    names_.emplace_back(s);
    ids_.emplace(std::string(s), id);
    return id;
  }
  [[nodiscard]] const std::string& name(uint32_t id) const { return names_[id]; }
  [[nodiscard]] size_t size() const { return names_.size(); }

 private:
  city311::StringMap<uint32_t> ids_;
  std::vector<std::string> names_;
};

struct DocMeta {
  uint64_t unique_key = 0;
  char date[10] = {};  // YYYY-MM-DD
  uint32_t complaint = 0, descriptor = 0, street = 0, borough = 0;
};

struct Corpus {
  city311::InvertedIndex index;
  std::vector<DocMeta> docs;
  Interner complaint, descriptor, street, borough;
};

std::string upper(std::string s) {
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

Corpus build_corpus(const std::vector<std::string>& files) {
  Corpus corpus;
  city311::FieldTokens fields;
  for (const std::string& path : files) {
    const city311::MappedFile file(path);
    city311::CsvReader reader(file.view());
    std::vector<std::string_view> f;
    if (!reader.next(f)) continue;
    auto col = [&](std::string_view name) {
      for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] == name) return i;
      }
      throw std::runtime_error("missing column: " + std::string(name));
    };
    const size_t c_key = col("unique_key"), c_created = col("created_date"), c_agency = col("agency"),
                 c_complaint = col("complaint_type"), c_desc = col("descriptor"), c_loc = col("location_type"),
                 c_street = col("street_name"), c_borough = col("borough");
    const size_t width = f.size();
    while (reader.next(f)) {
      if (reader.unterminated() || f.size() != width) continue;
      for (auto& tokens : fields) tokens.clear();
      city311::tokenize(f[c_complaint], fields[0]);
      city311::tokenize(f[c_desc], fields[1]);
      city311::tokenize(f[c_loc], fields[1]);
      city311::tokenize(f[c_street], fields[2]);
      city311::tokenize(f[c_borough], fields[3]);
      city311::tokenize(f[c_agency], fields[3]);
      corpus.index.add_document(fields);

      DocMeta m;
      m.unique_key = std::strtoull(std::string(f[c_key]).c_str(), nullptr, 10);
      for (size_t i = 0; i < 10 && i < f[c_created].size(); ++i) m.date[i] = f[c_created][i];
      m.complaint = corpus.complaint.intern(f[c_complaint]);
      m.descriptor = corpus.descriptor.intern(f[c_desc]);
      m.street = corpus.street.intern(f[c_street]);
      m.borough = corpus.borough.intern(f[c_borough]);
      corpus.docs.push_back(m);
    }
  }
  return corpus;
}

// ---- query command ---------------------------------------------------------------------------

void print_hits(const Corpus& c, const std::vector<Hit>& hits) {
  for (const Hit& h : hits) {
    const DocMeta& m = c.docs[h.doc];
    std::cout << std::fixed << std::setprecision(3) << std::setw(7) << h.score << "  " << m.unique_key << "  "
              << std::string(m.date, 10) << "  " << c.borough.name(m.borough) << " | " << c.complaint.name(m.complaint)
              << " | " << c.descriptor.name(m.descriptor) << " | " << c.street.name(m.street) << "\n";
  }
}

// ---- evaluation --------------------------------------------------------------------------------

struct EvalQuery {
  std::string text, complaint, street, borough;  // facets; empty = not required
  int facets() const { return (complaint.empty() ? 0 : 1) + (street.empty() ? 0 : 1) + (borough.empty() ? 0 : 1); }
};

std::vector<EvalQuery> load_queries(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  std::vector<EvalQuery> out;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::vector<std::string> cols;
    std::stringstream ss(line);
    std::string cell;
    while (std::getline(ss, cell, '\t')) cols.push_back(cell);
    // getline drops a trailing empty field ("a<TAB>b<TAB>c<TAB>" yields 3 cells), so pad to 4.
    if (cols.empty() || cols.size() > 4) throw std::runtime_error("bad query line (need up to 4 tab-separated columns): " + line);
    cols.resize(4);
    out.push_back({cols[0], upper(cols[1]), upper(cols[2]), upper(cols[3])});
  }
  return out;
}

double dcg(const std::vector<int>& grades) {
  double s = 0;
  for (size_t i = 0; i < grades.size(); ++i) s += grades[i] / std::log2(static_cast<double>(i) + 2.0);
  return s;
}

// Relevance judgments for one query over the whole corpus, computed once and reused for every scorer
// and every tuning candidate. grade = number of the query's facets a document satisfies.
struct Judged {
  const EvalQuery* query = nullptr;
  std::vector<int8_t> grade;  // per document
  double ideal_dcg = 0;
  size_t perfect = 0;         // documents satisfying every facet
  bool scoreable = false;     // false when no document satisfies any facet
};

std::vector<Judged> judge(const Corpus& c, const std::vector<EvalQuery>& queries, size_t k) {
  std::vector<Judged> out;
  for (const EvalQuery& q : queries) {
    Judged j;
    j.query = &q;
    // Facet matches are decided once per distinct name, not once per document.
    std::vector<uint8_t> cm(c.complaint.size()), sm(c.street.size()), bm(c.borough.size());
    for (size_t i = 0; i < cm.size(); ++i) cm[i] = !q.complaint.empty() && upper(c.complaint.name(static_cast<uint32_t>(i))).find(q.complaint) != std::string::npos;
    for (size_t i = 0; i < sm.size(); ++i) sm[i] = !q.street.empty() && upper(c.street.name(static_cast<uint32_t>(i))).find(q.street) != std::string::npos;
    for (size_t i = 0; i < bm.size(); ++i) bm[i] = !q.borough.empty() && upper(c.borough.name(static_cast<uint32_t>(i))) == q.borough;

    j.grade.resize(c.docs.size());
    std::array<size_t, 4> histogram{};
    for (size_t d = 0; d < c.docs.size(); ++d) {
      const DocMeta& m = c.docs[d];
      const int g = cm[m.complaint] + sm[m.street] + bm[m.borough];
      j.grade[d] = static_cast<int8_t>(g);
      ++histogram[static_cast<size_t>(g)];
    }
    std::vector<int> ideal;  // the k best possible grades, best first
    for (int g = 3; g >= 0 && ideal.size() < k; --g) {
      for (size_t n = 0; n < histogram[static_cast<size_t>(g)] && ideal.size() < k; ++n) ideal.push_back(g);
    }
    j.ideal_dcg = dcg(ideal);
    j.perfect = histogram[static_cast<size_t>(q.facets())];
    j.scoreable = j.ideal_dcg > 0.0;
    out.push_back(std::move(j));
  }
  return out;
}

struct QueryScore {
  double ndcg = 0, precision = 0;
};

QueryScore score_query(const Corpus& c, const Judged& j, size_t k, Scoring scoring) {
  const std::vector<Hit> hits = c.index.search(j.query->text, k, scoring);
  std::vector<int> got;
  size_t fully = 0;
  for (const Hit& h : hits) {
    got.push_back(j.grade[h.doc]);
    if (j.grade[h.doc] == j.query->facets()) ++fully;
  }
  return {dcg(got) / j.ideal_dcg, static_cast<double>(fully) / static_cast<double>(k)};
}

struct Quality {
  double ndcg = 0, precision = 0;
  size_t queries = 0;
};

Quality evaluate(const Corpus& c, const std::vector<Judged>& judged, size_t k, Scoring scoring) {
  Quality total;
  for (const Judged& j : judged) {
    if (!j.scoreable) continue;
    const QueryScore s = score_query(c, j, k, scoring);
    total.ndcg += s.ndcg;
    total.precision += s.precision;
    ++total.queries;
  }
  if (total.queries > 0) {
    total.ndcg /= static_cast<double>(total.queries);
    total.precision /= static_cast<double>(total.queries);
  }
  return total;
}

struct Latency {
  double p50_ms, p95_ms, p99_ms, qps;
};

Latency measure(const Corpus& c, const std::vector<EvalQuery>& queries, size_t k, size_t repeat, unsigned threads, Scoring scoring,
                bool exhaustive) {
  std::vector<std::vector<double>> per_thread(threads);
  const auto start = Clock::now();
  std::vector<std::thread> pool;
  for (unsigned t = 0; t < threads; ++t) {
    pool.emplace_back([&, t] {
      for (size_t r = 0; r < repeat; ++r) {
        for (const EvalQuery& q : queries) {
          const auto t0 = Clock::now();
          const auto hits = exhaustive ? c.index.search_exhaustive(q.text, k, scoring) : c.index.search(q.text, k, scoring);
          per_thread[t].push_back(seconds_since(t0) * 1000.0);
          if (hits.size() > k) std::abort();  // keeps the call from being optimised away
        }
      }
    });
  }
  for (auto& th : pool) th.join();
  const double wall = seconds_since(start);
  std::vector<double> all;
  for (auto& v : per_thread) all.insert(all.end(), v.begin(), v.end());
  std::sort(all.begin(), all.end());
  auto pct = [&](double p) { return all[std::min(all.size() - 1, static_cast<size_t>(p * static_cast<double>(all.size())))]; };
  return {pct(0.50), pct(0.95), pct(0.99), static_cast<double>(all.size()) / wall};
}

// ---- BM25F parameter spec and tuning ---------------------------------------------------------------

std::string format_params(const Bm25fParams& p) {
  std::ostringstream s;
  s << std::setprecision(4);
  for (size_t f = 0; f < city311::kFields; ++f) s << p.weight[f] << ",";
  for (size_t f = 0; f < city311::kFields; ++f) s << p.b[f] << (f + 1 < city311::kFields ? "," : "");
  s << "," << p.k1;
  return s.str();
}

Bm25fParams parse_params(const std::string& spec) {
  std::vector<double> v;
  std::stringstream ss(spec);
  std::string cell;
  while (std::getline(ss, cell, ',')) v.push_back(std::strtod(cell.c_str(), nullptr));
  if (v.size() != 8 && v.size() != 9) throw std::runtime_error("--bm25f needs w0,w1,w2,w3,b0,b1,b2,b3[,k1]");
  Bm25fParams p;
  for (size_t f = 0; f < city311::kFields; ++f) {
    p.weight[f] = v[f];
    p.b[f] = v[4 + f];
  }
  if (v.size() == 9) p.k1 = v[8];
  return p;
}

struct Candidate {
  Bm25fParams params;
  Quality quality;
};

// Exhaustive grid over field weights and the length normalisation of the two fields where it matters most.
// Ranking is by mean nDCG@k, then precision@k, then fewer departures from the defaults (stable order).
std::vector<Candidate> tune(Corpus& c, const std::vector<Judged>& judged, size_t k) {
  std::vector<Candidate> all;
  for (double w0 : {1.0, 2.0, 4.0})
    for (double w1 : {0.5, 1.0})
      for (double w2 : {1.0, 2.0, 4.0})
        for (double w3 : {0.5, 1.0, 2.0})
          for (double b0 : {0.0, 0.5, 0.75})
            for (double b2 : {0.0, 0.5, 0.75}) {
              Bm25fParams p;
              p.weight = {w0, w1, w2, w3};
              p.b = {b0, 0.75, b2, 0.75};
              c.index.set_bm25f(p);
              all.push_back({p, evaluate(c, judged, k, Scoring::Bm25F)});
            }
  std::stable_sort(all.begin(), all.end(), [](const Candidate& a, const Candidate& b) {
    if (a.quality.ndcg != b.quality.ndcg) return a.quality.ndcg > b.quality.ndcg;
    return a.quality.precision > b.quality.precision;
  });
  return all;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "usage: search311 query|eval|tune [options] file.csv ...\n";
    return EXIT_FAILURE;
  }
  const std::string command = argv[1];
  std::vector<std::string> files, texts;
  std::string queries_path, spec, scoring_name = "bm25f";
  size_t k = 10, repeat = 20;
  unsigned threads = 1;
  bool verbose = false;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--k" && i + 1 < argc) k = std::strtoull(argv[++i], nullptr, 10);
    else if (a == "--query" && i + 1 < argc) texts.push_back(argv[++i]);
    else if (a == "--queries" && i + 1 < argc) queries_path = argv[++i];
    else if (a == "--bm25f" && i + 1 < argc) spec = argv[++i];
    else if (a == "--scoring" && i + 1 < argc) scoring_name = argv[++i];
    else if (a == "--per-query") verbose = true;
    else if (a == "--repeat" && i + 1 < argc) repeat = std::strtoull(argv[++i], nullptr, 10);
    else if (a == "--threads" && i + 1 < argc) threads = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
    else files.push_back(a);
  }
  if (files.empty() || k == 0 || threads == 0) {
    std::cerr << "error: need at least one CSV file, --k >= 1 and --threads >= 1\n";
    return EXIT_FAILURE;
  }

  try {
    const auto t_build = Clock::now();
    Corpus corpus = build_corpus(files);
    const double build_s = seconds_since(t_build);
    corpus.index.set_bm25f(spec.empty() ? default_params() : parse_params(spec));
    const auto t_prune = Clock::now();
    corpus.index.prepare_pruning();
    std::cerr << "indexed " << corpus.index.doc_count() << " documents, " << corpus.index.term_count() << " terms, "
              << corpus.index.posting_count() << " postings in " << build_s << " s, block bounds in " << seconds_since(t_prune)
              << " s (peak memory " << peak_memory_mib() << " MiB)\n";

    if (command == "query") {
      const Scoring scoring = scoring_name == "bm25" ? Scoring::Bm25 : Scoring::Bm25F;
      if (texts.empty()) {
        std::string line;
        while (std::getline(std::cin, line)) texts.push_back(line);
      }
      for (const std::string& text : texts) {
        std::cout << "> " << text << "\n";
        print_hits(corpus, corpus.index.search(text, k, scoring));
      }
    } else if (command == "eval" || command == "tune") {
      if (queries_path.empty()) throw std::runtime_error(command + " needs --queries file");
      const std::vector<EvalQuery> queries = load_queries(queries_path);
      const auto t_judge = Clock::now();
      const std::vector<Judged> judged = judge(corpus, queries, k);
      std::cerr << "judged " << judged.size() << " queries in " << seconds_since(t_judge) << " s\n";

      if (command == "tune") {
        const auto candidates = tune(corpus, judged, k);
        std::cout << std::fixed << std::setprecision(4);
        const Quality base = [&] {
          corpus.index.set_bm25f(default_params());
          return evaluate(corpus, judged, k, Scoring::Bm25F);
        }();
        std::cout << "default BM25F   nDCG@" << k << " " << base.ndcg << "  precision@" << k << " " << base.precision << "\n";
        std::cout << "grid of " << candidates.size() << " configurations; best five on these queries:\n";
        for (size_t i = 0; i < std::min<size_t>(5, candidates.size()); ++i) {
          std::cout << "  nDCG " << candidates[i].quality.ndcg << "  precision " << candidates[i].quality.precision
                    << "  --bm25f " << format_params(candidates[i].params) << "\n";
        }
        return EXIT_SUCCESS;
      }

      const Quality bm25 = evaluate(corpus, judged, k, Scoring::Bm25);
      const Quality tf = evaluate(corpus, judged, k, Scoring::TermFrequency);
      const Quality bm25f = evaluate(corpus, judged, k, Scoring::Bm25F);
      if (verbose) {
        for (const Judged& j : judged) {
          if (!j.scoreable) continue;
          const QueryScore a = score_query(corpus, j, k, Scoring::Bm25), b = score_query(corpus, j, k, Scoring::Bm25F);
          std::cerr << std::fixed << std::setprecision(3) << "  bm25 " << a.ndcg << " (" << a.precision * static_cast<double>(k) << "/" << k
                    << ")  bm25f " << b.ndcg << " (" << b.precision * static_cast<double>(k) << "/" << k << ")  [" << j.perfect
                    << " perfect docs]  " << j.query->text << "\n";
        }
      }
      std::cout << std::fixed << std::setprecision(4);
      std::cout << "queries scored: " << bm25.queries << " of " << queries.size() << "\n";
      std::cout << "scoring        nDCG@" << k << "   fully-relevant precision@" << k << "\n";
      std::cout << "term-freq      " << tf.ndcg << "    " << tf.precision << "\n";
      std::cout << "BM25           " << bm25.ndcg << "    " << bm25.precision << "\n";
      std::cout << "BM25F          " << bm25f.ndcg << "    " << bm25f.precision << "   (--bm25f " << format_params(corpus.index.bm25f()) << ")\n";
      // Block-max WAND must return exactly what exhaustive scoring returns: same documents, same order,
      // bit-identical scores. Any difference is a bug, so it fails the run instead of being reported.
      size_t compared = 0;
      for (const Scoring scoring : {Scoring::Bm25, Scoring::Bm25F}) {
        for (const EvalQuery& q : queries) {
          const auto a = corpus.index.search_exhaustive(q.text, k, scoring);
          const auto b = corpus.index.search_block_max_wand(q.text, k, scoring);
          bool same = a.size() == b.size();
          for (size_t i = 0; same && i < a.size(); ++i) same = a[i].doc == b[i].doc && a[i].score == b[i].score;
          if (!same) throw std::runtime_error("block-max WAND differs from exhaustive on: " + q.text);
          ++compared;
        }
      }
      std::cout << "block-max WAND top " << k << " identical to exhaustive on " << compared << " query/scorer pairs\n";
      for (const auto& [name, scoring] : {std::pair<const char*, Scoring>{"BM25", Scoring::Bm25}, {"BM25F", Scoring::Bm25F}}) {
        for (const bool exhaustive : {true, false}) {
          const Latency lat = measure(corpus, queries, k, repeat, threads, scoring, exhaustive);
          std::cout << std::setprecision(3) << name << (exhaustive ? " exhaustive" : " block-max WAND") << " latency (" << threads
                    << " thread" << (threads == 1 ? "" : "s") << "): p50 " << lat.p50_ms << " ms, p95 " << lat.p95_ms << " ms, p99 "
                    << lat.p99_ms << " ms, " << std::setprecision(0) << lat.qps << " queries/s\n";
        }
      }
    } else {
      throw std::runtime_error("unknown command: " + command);
    }
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
