#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "city311/csv.hpp"

namespace {

int failures = 0;

#define CHECK(cond)                                                             \
  do {                                                                          \
    if (!(cond)) {                                                              \
      std::cerr << __FILE__ << ":" << __LINE__ << " CHECK failed: " #cond "\n"; \
      ++failures;                                                               \
    }                                                                           \
  } while (0)

using Records = std::vector<std::vector<std::string>>;

Records parse(std::string_view text) {
  city311::CsvReader reader(text);
  std::vector<std::string_view> fields;
  Records out;
  while (reader.next(fields)) out.emplace_back(fields.begin(), fields.end());
  return out;
}

void simple_rows() {
  const auto r = parse("a,b,c\n1,2,3\n");
  CHECK(r.size() == 2);
  CHECK((r[0] == std::vector<std::string>{"a", "b", "c"}));
  CHECK((r[1] == std::vector<std::string>{"1", "2", "3"}));
}

void no_trailing_newline() {
  const auto r = parse("a,b\n1,2");
  CHECK(r.size() == 2);
  CHECK((r[1] == std::vector<std::string>{"1", "2"}));
}

void crlf_line_endings() {
  const auto r = parse("a,b\r\n1,2\r\n");
  CHECK(r.size() == 2);
  CHECK((r[1] == std::vector<std::string>{"1", "2"}));
}

void empty_fields_are_kept() {
  const auto r = parse("a,,c\n,,\n");
  CHECK((r[0] == std::vector<std::string>{"a", "", "c"}));
  CHECK((r[1] == std::vector<std::string>{"", "", ""}));
}

void trailing_comma_at_eof() {
  const auto r = parse("a,b,");
  CHECK((r[0] == std::vector<std::string>{"a", "b", ""}));
}

void quoted_comma_and_newline() {
  const auto r = parse("id,text\n1,\"hello, world\"\n2,\"line one\nline two\"\n");
  CHECK(r.size() == 3);  // header + 2 records, not 4 lines
  CHECK(r[1][1] == "hello, world");
  CHECK(r[2][1] == "line one\nline two");
}

void escaped_quotes() {
  const auto r = parse("a\n\"say \"\"hi\"\" now\"\n");
  CHECK(r.size() == 2);
  CHECK(r[1][0] == "say \"hi\" now");
}

void empty_quoted_field() {
  const auto r = parse("a,b\n\"\",x\n");
  CHECK((r[1] == std::vector<std::string>{"", "x"}));
}

void unterminated_quote_is_flagged() {
  city311::CsvReader reader("a,b\n1,\"never closed\n");
  std::vector<std::string_view> fields;
  CHECK(reader.next(fields));
  CHECK(!reader.unterminated());
  CHECK(reader.next(fields));
  CHECK(reader.unterminated());
  CHECK(!reader.next(fields));
}

void empty_input() {
  CHECK(parse("").empty());
}

void views_survive_multiple_escaped_fields_in_one_record() {
  // Two fields that both need unescaping must not invalidate each other.
  city311::CsvReader reader("\"a\"\"b\",\"c\"\"d\",plain\n");
  std::vector<std::string_view> fields;
  CHECK(reader.next(fields));
  CHECK(fields.size() == 3);
  CHECK(fields[0] == "a\"b");
  CHECK(fields[1] == "c\"d");
  CHECK(fields[2] == "plain");
}

}  // namespace

int main() {
  simple_rows();
  no_trailing_newline();
  crlf_line_endings();
  empty_fields_are_kept();
  trailing_comma_at_eof();
  quoted_comma_and_newline();
  escaped_quotes();
  empty_quoted_field();
  unterminated_quote_is_flagged();
  empty_input();
  views_survive_multiple_escaped_fields_in_one_record();
  if (failures == 0) std::cout << "test_csv: all checks passed\n";
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
