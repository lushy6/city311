// search311: BM25 search over NYC 311 service requests.
//
//   search311 query [--k N] [--query "text" ...] file.csv ...   (queries also read from stdin)
//   search311 eval  --queries eval/queries.tsv [--k N] [--repeat R] [--threads T] file.csv ...
//
// Each request becomes one document whose text is: agency, complaint type, descriptor, location
// type, street name and borough. Free-text resolution notes are deliberately not indexed (they are
// ~98% boilerplate: 555 distinct values in 336k rows).
#include <algorithm>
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
using city311::Hit;
using city311::Scoring;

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
  std::vector<std::string> tokens;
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
      tokens.clear();
      for (size_t c : {c_agency, c_complaint, c_desc, c_loc, c_street, c_borough}) city311::tokenize(f[c], tokens);
      corpus.index.add_document(tokens);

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

// ---- eval command ----------------------------------------------------------------------------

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

// Relevance grade = number of the query's facets the document satisfies.
int grade(const Corpus& c, const DocMeta& m, const EvalQuery& q) {
  int g = 0;
  if (!q.complaint.empty() && upper(c.complaint.name(m.complaint)).find(q.complaint) != std::string::npos) ++g;
  if (!q.street.empty() && upper(c.street.name(m.street)).find(q.street) != std::string::npos) ++g;
  if (!q.borough.empty() && upper(c.borough.name(m.borough)) == q.borough) ++g;
  return g;
}

double dcg(const std::vector<int>& grades) {
  double s = 0;
  for (size_t i = 0; i < grades.size(); ++i) s += grades[i] / std::log2(static_cast<double>(i) + 2.0);
  return s;
}

struct Quality {
  double ndcg = 0, precision = 0;
  size_t queries = 0;
};

Quality evaluate(const Corpus& c, const std::vector<EvalQuery>& queries, size_t k, Scoring scoring, bool verbose = false) {
  Quality total;
  for (const EvalQuery& q : queries) {
    // Ideal ranking: the k best grades over the whole corpus.
    std::vector<int> all(c.docs.size());
    for (size_t d = 0; d < c.docs.size(); ++d) all[d] = grade(c, c.docs[d], q);
    std::vector<int> ideal(all);
    const size_t take = std::min(k, ideal.size());
    std::partial_sort(ideal.begin(), ideal.begin() + static_cast<std::ptrdiff_t>(take), ideal.end(), std::greater<>());
    ideal.resize(take);
    if (dcg(ideal) == 0.0) continue;  // no document satisfies any facet: query is not scoreable

    const std::vector<Hit> hits = c.index.search(q.text, k, scoring);
    std::vector<int> got;
    size_t fully = 0;
    for (const Hit& h : hits) {
      got.push_back(all[h.doc]);
      if (all[h.doc] == q.facets()) ++fully;
    }
    total.ndcg += dcg(got) / dcg(ideal);
    total.precision += static_cast<double>(fully) / static_cast<double>(k);
    ++total.queries;
    if (verbose) {
      const size_t perfect = static_cast<size_t>(std::count(all.begin(), all.end(), q.facets()));
      std::cerr << std::fixed << std::setprecision(3) << "  ndcg " << dcg(got) / dcg(ideal) << "  fully " << fully << "/"
                << k << "  (corpus has " << perfect << " fully-matching docs)  " << q.text << "\n";
    }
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

Latency measure(const Corpus& c, const std::vector<EvalQuery>& queries, size_t k, size_t repeat, unsigned threads) {
  std::vector<std::vector<double>> per_thread(threads);
  const auto start = Clock::now();
  std::vector<std::thread> pool;
  for (unsigned t = 0; t < threads; ++t) {
    pool.emplace_back([&, t] {
      for (size_t r = 0; r < repeat; ++r) {
        for (const EvalQuery& q : queries) {
          const auto t0 = Clock::now();
          const auto hits = c.index.search(q.text, k);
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

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "usage: search311 query|eval [options] file.csv ...\n";
    return EXIT_FAILURE;
  }
  const std::string command = argv[1];
  std::vector<std::string> files, texts;
  std::string queries_path;
  size_t k = 10, repeat = 20;
  unsigned threads = 1;
  bool verbose = false;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--k" && i + 1 < argc) k = std::strtoull(argv[++i], nullptr, 10);
    else if (a == "--query" && i + 1 < argc) texts.push_back(argv[++i]);
    else if (a == "--queries" && i + 1 < argc) queries_path = argv[++i];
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
    const Corpus corpus = build_corpus(files);
    const double build_s = seconds_since(t_build);
    std::cerr << "indexed " << corpus.index.doc_count() << " documents, " << corpus.index.term_count() << " terms, "
              << corpus.index.posting_count() << " postings in " << build_s << " s (peak memory " << peak_memory_mib()
              << " MiB)\n";

    if (command == "query") {
      if (texts.empty()) {
        std::string line;
        while (std::getline(std::cin, line)) texts.push_back(line);
      }
      for (const std::string& text : texts) {
        std::cout << "> " << text << "\n";
        print_hits(corpus, corpus.index.search(text, k));
      }
    } else if (command == "eval") {
      if (queries_path.empty()) throw std::runtime_error("eval needs --queries file");
      const std::vector<EvalQuery> queries = load_queries(queries_path);
      const Quality bm25 = evaluate(corpus, queries, k, Scoring::Bm25, verbose);
      const Quality tf = evaluate(corpus, queries, k, Scoring::TermFrequency);
      std::cout << std::fixed << std::setprecision(4);
      std::cout << "queries scored: " << bm25.queries << " of " << queries.size() << "\n";
      std::cout << "scoring        nDCG@" << k << "   fully-relevant precision@" << k << "\n";
      std::cout << "BM25           " << bm25.ndcg << "    " << bm25.precision << "\n";
      std::cout << "term-freq      " << tf.ndcg << "    " << tf.precision << "\n";
      const Latency lat = measure(corpus, queries, k, repeat, threads);
      std::cout << std::setprecision(3) << "latency (" << threads << " thread" << (threads == 1 ? "" : "s")
                << "): p50 " << lat.p50_ms << " ms, p95 " << lat.p95_ms << " ms, p99 " << lat.p99_ms << " ms, "
                << std::setprecision(0) << lat.qps << " queries/s\n";
    } else {
      throw std::runtime_error("unknown command: " + command);
    }
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
