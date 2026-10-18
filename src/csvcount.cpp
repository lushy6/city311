// csvcount: count records and column-count mismatches in a CSV file.
// Used to cross-check the reader against Python's csv module on real 311 files.
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "city311/csv.hpp"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: csvcount <file.csv>\n";
    return EXIT_FAILURE;
  }
  std::ifstream in(argv[1], std::ios::binary);
  if (!in) {
    std::cerr << "cannot open " << argv[1] << "\n";
    return EXIT_FAILURE;
  }
  const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

  city311::CsvReader reader(data);
  std::vector<std::string_view> fields;
  std::map<size_t, size_t> width_histogram;
  size_t records = 0, unterminated = 0;
  while (reader.next(fields)) {
    ++records;
    ++width_histogram[fields.size()];
    if (reader.unterminated()) ++unterminated;
  }
  std::cout << "records(including header): " << records << "\n";
  std::cout << "unterminated: " << unterminated << "\n";
  for (const auto& [width, count] : width_histogram) {
    std::cout << "width " << width << ": " << count << "\n";
  }
  return EXIT_SUCCESS;
}
