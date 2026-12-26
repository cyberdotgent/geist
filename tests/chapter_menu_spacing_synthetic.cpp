// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

// DFHCAP34 topic 1.0 is a :H0 chapter menu with a c.sp 1 p skip.
// Build the record synthetically; the original book is not redistributable.
#include "geist/detail/core/internal.hpp"
#include "geist/detail/layout/display_lines.hpp"
#include "geist/detail/ir/book_topic_catalog_ir.hpp"
#include "geist/detail/lowering/topic_document_lowering.hpp"
#include "geist/detail/render/document_html_renderer.hpp"
#include "test_failures.hpp"
#include <iostream>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
using namespace geist::detail;
namespace {
void require(bool condition, const std::string& message) {
  if (!condition) { std::cerr << message << '\n'; geist_test::record_failure(); }
}
TokenWords words(const std::string &text) {
  return TokenWords(text.begin(), text.end());
}

struct RecordBuilder {
  DecodedLogicalRecordSource record;
  std::uint16_t next_encoded = 0x40;

  // One display line: a length byte covering `content`, whose tokens are two
  // bytes each.  The length byte's dictionary spelling is the row sentinel.
  void line(std::vector<TokenWords> content) {
    record.encoded_tokens.push_back(
        {static_cast<std::uint16_t>(2 * content.size()), 1});
    record.tokens.push_back(TokenWords{0x25BA});
    for (auto &token : content) {
      record.encoded_tokens.push_back({next_encoded++, 2});
      record.tokens.push_back(std::move(token));
    }
  }

  DecodedLogicalRecordSource build(std::uint32_t logical_record) {
    record.logical_record = logical_record;
    record.assembled =
        geist::detail::assemble_logical_record_with_sources(record.tokens);
    record.ir.logical_record = logical_record;
    std::uint32_t byte = 1;
    for (std::size_t token = 0; token < record.tokens.size(); ++token) {
      const auto encoded = record.encoded_tokens[token];
      const auto spacing =
          !record.tokens[token].empty() && record.tokens[token].front() < 4;
      record.ir.tokens.push_back(
          {token, encoded, record.tokens[token],
           {byte, static_cast<std::uint32_t>(byte + encoded.width)}, spacing,
           spacing ? record.tokens[token].front() : std::uint16_t{3}});
      byte += encoded.width;
    }
    record.ir.payload_range = {1, byte};
    geist::detail::assign_display_line_framing(record.ir);
    record.control_segments = geist::detail::decode_control_segments(
        record.logical_record, record.assembled, record.encoded_tokens,
        record.ir.display_lines);
    geist::detail::demote_display_line_owned_controls(record);
    return std::move(record);
  }
};


BookTopicCatalogIR catalog() {
  std::vector<geist::TopicInfo> topics;
  for (const auto& item : std::vector<std::pair<std::string, std::string>>{
      {"1.1", "Preparing your application to run"},
      {"1.2", "Language considerations"}}) {
    geist::TopicInfo topic;
    topic.id = item.first; topic.title = item.second;
    topic.heading_level = ":H1";
    topics.push_back(topic);
  }
  return *build_book_topic_catalog_ir(topics, {});
}
void chapter_menu(const std::vector<std::string>& skip, bool admitted,
                  const std::string& level = ":H0",
                  bool spelled_length = false, bool trailing_text = false,
                  const std::string& item_length_spelling = "",
                  const std::vector<std::string>& trailing_index = {},
                  const std::string& menu_anchor = "") {
  RecordBuilder builder;
  builder.line({words("sh1.0")});
  builder.line({words("ctopicn"), words("22")});
  builder.line({words("cparent")});
  builder.line({words("cforwardlevel"), words("2.0")});
  builder.line({words("cbacklevel"), words("CHANGES")});
  builder.line({words("csummary"), words("1"), words("2"), words("1")});
  builder.line({words("chdlevel"), words(level)});
  builder.line({words("csourcefn"), words("DFHP3A00")});
  builder.line({words("ST"), words("Getting"), words("started")});
  std::vector<TokenWords> control{words("c.sp")};
  for (const auto& operand : skip) control.push_back(words(operand));
  builder.line(std::move(control));
  if (spelled_length) {
    builder.line({words("cz"), words("FLOW"), words("DL"), words("3"), words("3")});
    builder.line({words("cz"), words("FLOW"), words("DT"), words("3"), words("5")});
    builder.line({words("   "), words("1"), words("A note")});
  }
  builder.line({words("cmenu")});
  builder.line({words("cmitem"), words("1.1"), words("Preparing"),
                words("your"), words("application"), words("to"), words("run")});
  if (!menu_anchor.empty()) builder.line({words("SR" + menu_anchor)});
  const auto item_length = builder.record.tokens.size();
  builder.line({words("cmitem"), words("1.2"), words("Language"), words("considerations")});
  if (!item_length_spelling.empty())
    builder.record.tokens[item_length] = words(item_length_spelling);
  builder.line({words("cemenu")});
  if (!trailing_index.empty()) {
    std::vector<TokenWords> index_line{words("SI")};
    for (const auto& word : trailing_index) index_line.push_back(words(word));
    builder.line(std::move(index_line));
  }
  if (spelled_length)
    builder.line({words("cz"), words("OFF"), words("EDL"), words("0"), words("0")});
  // A length byte is framing even when its dictionary expansion also
  // contains a printable character (GA19-5486-13 record 125: 05 -> U+25BA '#').
  builder.line({words("cz"), words("BREAK"), words("3")});
  if (spelled_length)
    builder.record.tokens[builder.record.tokens.size() - 4] = {0x25BA, '#'};
  if (trailing_text) builder.line({words("Visible"), words("body")});
  const auto book = catalog();
  TopicIdentityIR identity; identity.id = "1.0"; identity.title = "Getting started";
  identity.heading_level = level;
  std::string error;
  const auto document = try_lower_topic_to_document_ir(identity, {builder.build(72)}, &book, &error);
  require(document.has_value() == admitted, "chapter menu admission mismatch: " + error);
  if (!document) return;
  geist::HtmlRenderOptions options;
  options.resolve_topic = [](const std::string& id) { return "/book/topic/" + id; };
  const auto html = render_document_html_fragment(*document, options);
  if (spelled_length) {
    require(html.find("A note") != std::string::npos,
            "note preceding the menu was lost: " + html);
    require(html.find('#') == std::string::npos,
            "dictionary spelling of a length byte leaked into HTML: " + html);
  }
  require(html.find("<h1 class=\"geist-heading\">1.0 Getting started</h1>") != std::string::npos,
          "chapter heading was not rendered as H1: " + html);
  require(html.find("href=\"/book/topic/1.1\"") != std::string::npos &&
          html.find("href=\"/book/topic/1.2\"") != std::string::npos,
          "chapter subtopic destinations were not preserved: " + html);
  require(html.find("Preparing your application to run") != std::string::npos &&
          html.find("Language considerations") != std::string::npos,
          "chapter menu labels were lost: " + html);
  require(html.find("1 p") == std::string::npos && html.find("c.sp") == std::string::npos &&
              html.find("visible") == std::string::npos,
          "spacing operands leaked into HTML: " + html);
  if (item_length_spelling.size() > 2)
    require(html.find(item_length_spelling.substr(2)) == std::string::npos,
            "a length byte's spelling leaked into HTML: " + html);
  if (!menu_anchor.empty())
    require(html.find("id=\"" + menu_anchor + "\"") != std::string::npos,
            "the anchor on its own line in the menu was lost: " + html);
}
}
int main() {
  for (const auto& skip : std::vector<std::vector<std::string>>{
      {"1", "p"}, {"1", "c"}, {"3p", "p", "c"}, {"8mm", "p", "c"}, {"1"}})
    for (const auto& level : {":H0", ":H1"})
      chapter_menu(skip, true, level);
  // BookServer skips every control line whose name starts with `C.`, so
  // any operand on the `c.sp` line draws nothing (GC41-5051-01 1.0 record
  // 4 `c.sp 1p c`, hosted DT 19980619084541).
  chapter_menu({"1", "p", "visible"}, true);
  chapter_menu({"p"}, true);
  chapter_menu({"1"}, true, ":H1", true);
  chapter_menu({"1"}, false, ":H1", true, true);
  // An item row's length byte that the dictionary spells as a metadata
  // opcode opens no control inside the menu: SC09-2540-01 2.1.7.5 record 788
  // token 267 frames `cmitem 2.1.7.5.3 ...` and spells `cbacklevel`; hosted
  // (DT 19990312111603) lists every item and nothing else.
  chapter_menu({"1"}, true, ":H1", false, false, "cbacklevel");
  chapter_menu({"1"}, true, ":H1", false, false, "CPARENT");
  // Nor does one spelled like an `SR` anchor: SA22-7821-13 PREFACE.2 record
  // 83 token 131 (encoded value 28) frames the 28-byte row `cmitem PREFACE.2.2
  // ...` and spells `srhdrp069e`.  An anchor control that opens a display line
  // of its own between two items still names its anchor.
  chapter_menu({"1"}, true, ":H1", false, false, "srhdrp069e");
  chapter_menu({"1"}, true, ":H1", false, false, "", {}, "HDRMENU");
  // A subject-index line after the menu whose term has a word spelled like
  // an `SR` anchor control: LAA5MST 1.3.9.1 record 228 line 40 `SI synonyms
  // used to sort FILELIST, SRECF`, qb3agz01 3.6.1.3 record 1441 line 28 `SI
  // SR (subroutine identifier)`.  The reader skips the whole `SI` line.
  chapter_menu({"1"}, true, ":H1", false, false, "",
               {"synonyms", "FILELIST,", "SRECF"});
  chapter_menu({"1"}, true, ":H1", false, false, "",
               {"SR", "(subroutine", "identifier)"});
}
