// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "geist/boo.hpp"
#include "geist/detail/core/atomic_cache.hpp"
#include "geist/detail/ir/book_ir.hpp"
#include "geist/detail/container/control_ir.hpp"
#include "geist/detail/ir/glossary_catalog_ir.hpp"
#include "geist/detail/ir/glossary_ir.hpp"
#include "geist/detail/layout/fixed_display.hpp"
#include "geist/detail/ir/fixed_prose_ir.hpp"
#include "geist/detail/layout/layout_ir.hpp"
#include "geist/detail/ir/menu_ir.hpp"
#include "geist/detail/ir/message_ir.hpp"
#include "geist/detail/layout/ownership_ir.hpp"
#include "geist/detail/ir/publication_ir.hpp"
#include "geist/detail/ir/selector_ir.hpp"
#include "img/image.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace geist::detail {

enum class LogicalWordSourceKind {
  token_word,
  inserted_space,
};

struct LogicalWordSource {
  // token_index is local to one logical record and is only suitable for
  // grouping output words by their source fragment. It is not a dictionary
  // key or a book-global token identity.
  std::size_t token_index = 0;
  std::size_t word_index = 0;
  LogicalWordSourceKind kind = LogicalWordSourceKind::token_word;
  bool has_control = false;
  // The explicit 0-3 prefix, or the default inter-token spacing mode 3 when
  // the source token has no prefix.
  std::uint16_t spacing_control = 2;
};

struct LogicalTokenSpan {
  // Record-local source-fragment index; grouping metadata only.
  std::size_t token_index = 0;
  bool has_control = false;
  std::uint16_t spacing_control = 2;
  std::size_t output_begin = 0;
  std::size_t output_end = 0;
  bool control_only = false;
};

struct AssembledLogicalRecord {
  TokenWords words;
  std::vector<LogicalWordSource> sources;
  std::vector<LogicalTokenSpan> tokens;
  // Prefix sum of `token_word_ascii_width` over `words`, with a leading 0, so
  // `word_offsets[i]` is the decoded byte offset word `i` starts at and the
  // last entry is the decoded length.  Built once when the record is
  // assembled, so mapping between byte ranges and word ranges is a lookup
  // rather than a walk that recomputes the running offset on every call.
  std::vector<std::size_t> word_offsets;
};

struct DecodedMarkupSegmentSpan {
  std::size_t output_begin = 0;
  std::size_t output_end = 0;
  std::string text;
};

bool output_spans_intersect(std::size_t left_begin, std::size_t left_end,
                            std::size_t right_begin, std::size_t right_end);
std::vector<std::size_t> source_tokens_intersecting_output(
    const AssembledLogicalRecord& assembled, std::size_t output_begin,
    std::size_t output_end);
std::vector<DecodedMarkupSegmentSpan> split_decoded_markup_segment_spans(
    const std::string& decoded_record);
std::vector<std::string> split_decoded_markup_segments(
    const std::string& decoded_record);

struct LogicalRecordPayloadRange {
  std::uint32_t begin = 0;
  std::uint32_t end = 0;
};

struct DecodedLogicalRecordSource {
  std::uint32_t logical_record = 0;
  // Authoritative lossless source representation. The parallel vectors below
  // are temporary compatibility projections for existing layout consumers.
  LogicalRecordIR ir;
  std::vector<TokenWords> tokens;
  std::vector<EncodedLogicalToken> encoded_tokens;
  AssembledLogicalRecord assembled;
  std::vector<ControlSegmentIR> control_segments;
};

std::vector<std::string> clean_source_owned_selector_display_markers(
    const std::vector<std::string>& decoded_records,
    const std::vector<DecodedLogicalRecordSource>& sources);

// The revision characters a book's header declares, one per `crevdesc`
// display line (doc/boo-spec/markup.adoc, "Revision characters declared in
// the book header"), sorted and unique.
using DeclaredRevisionCharacters = std::vector<char32_t>;

// Source-framing evidence for a lexical SH candidate, not topic metadata.
enum class TopicHeaderFraming { undecided, native_origin, non_native };

struct LogicalDecodeContext {
  std::vector<std::uint8_t> bytes;
  BooDirectory directory;
  std::vector<std::uint32_t> content_page_record_starts;
  std::vector<std::uint32_t> topic_record_starts;
  std::vector<std::string> decoded_records;
  std::vector<LogicalRecordPayloadRange> record_payload_ranges;
  // Candidate-only evidence retained from the initial token walk. Missing
  // entries in legacy contexts are proven on demand; undecided evidence keeps
  // the existing lexical compatibility rule.
  std::map<std::size_t, TopicHeaderFraming> topic_header_framing;
  // The revision characters the book header declares
  // (`read_book_header_revision_characters`), which every source decode
  // hands to the display lines' margin reading.  Filled by `open()` once the
  // first topic is known; empty for a context that knows no header.
  DeclaredRevisionCharacters declared_revision_characters;
  // Everything above is built by `BooDocument::open()` and never written
  // again, so it is safe to read from any number of threads. The cache below
  // is the only mutable state a decode context has, and it is filled once and
  // never replaced.
  //
  // Source provenance is rare and substantially heavier than the compact
  // payload index. Rebuild the dictionary only on first provenance request,
  // then retain it for candidate-local follow-up queries. It is a pure
  // function of `bytes` and `directory`, so it is filled once and published
  // atomically rather than locked; see geist/detail/atomic_cache.hpp.
  mutable CacheSlot<std::map<std::uint16_t, TokenWords>> source_dictionary;
  // The one-record provenance memo a slice walk needs is *not* here: it is a
  // replacement cache, so it cannot be published once, and it lives in the
  // caller's own `geist::TraceSourceReader` instead of being shared and
  // locked. See geist/trace.hpp.
};

struct TopicData {
  std::string id;
  std::string title;
  std::string heading_level;
  std::uint32_t topic_number = 0;
  std::uint32_t start_logical_record = 0;
  std::uint32_t end_logical_record = 0;
  // The `CPARENT` operand of the topic's header: empty for a top-level
  // topic, unset when the header's display lines did not yield it.
  std::optional<std::string> parent;
  std::vector<std::string> raw_records;
  // Positioned source decode for the selected topic, populated lazily once
  // per topic and shared by typed lowering and the verbatim best-effort
  // route.
  std::vector<DecodedLogicalRecordSource> fixed_layout_sources;
};

enum class EbcdicCodePage {
  cp037,
  cp500,
  cp351,
};

class EbcdicCodec {
public:
  explicit EbcdicCodec(EbcdicCodePage code_page) noexcept;

  static const EbcdicCodec& cp037() noexcept;
  static const EbcdicCodec& cp500() noexcept;
  static const EbcdicCodec& cp351() noexcept;

  std::uint16_t decode_word(std::uint8_t byte) const noexcept;
  char decode_ascii_byte(std::uint8_t byte,
                         char replacement = '?') const noexcept;
  std::string decode_ascii(const std::vector<std::uint8_t>& bytes,
                           std::size_t offset,
                           std::size_t count,
                           const char* range_error) const;

private:
  const std::array<std::uint16_t, 256>* table_;
};

std::vector<std::uint8_t> read_file(const std::filesystem::path& path);

// The container prologue: the size checks, the page-0 header and every field
// of the physical directory page.  `BooDocument::open` and `probe_book` both
// enter through here, so neither can drift from the other's idea of what the
// header says.  Throws when the file is not a well-formed BOO container.
struct ContainerPrologue {
  BooMetadata metadata;
  BooPage0Header file_header;
  BooDirectory directory;
  BookStatus status = BookStatus::good;
  std::string status_reason;
};
ContainerPrologue read_container_prologue(
    const std::vector<std::uint8_t>& bytes,
    const std::filesystem::path& path);
std::uint16_t read_be16(const std::vector<std::uint8_t>& bytes,
                        std::size_t offset);
std::uint32_t read_be24(const std::vector<std::uint8_t>& bytes,
                        std::size_t offset);
std::uint32_t read_be32(const std::vector<std::uint8_t>& bytes,
                        std::size_t offset);
bool byte_range_is_valid(const std::vector<std::uint8_t>& bytes,
                         std::uint64_t offset,
                         std::uint64_t size);

std::uint16_t map_token_word_to_lower_ascii(std::uint16_t word);
std::uint16_t map_token_word_to_upper_ascii(std::uint16_t word);
// The reader's case tables for dictionary words (doc/boo-spec/encoding.adoc,
// "Case Of Dictionary Words"): ASCII and the Latin-1 letters.
std::uint16_t map_token_word_to_lower(std::uint16_t word);
std::uint16_t map_token_word_to_upper(std::uint16_t word);
std::string token_words_to_ascii(const TokenWords& words);
// Byte width one token word contributes to token_words_to_ascii, without
// materialising the projection. Callers that only need offsets or widths must
// use this instead of measuring a one-word projection string.
std::size_t token_word_ascii_width(std::uint16_t word);

std::string trim_right_spaces(std::string value);
// Trims whitespace and control bytes from both ends.
std::string trim_ascii_whitespace(std::string value);
// As above, and also trims a leading or trailing `?`.  That is a guess about
// framing that leaked into the value, and it is only right where the caller
// has no token framing to read instead.
std::string trim_ascii(std::string value);
// The ASCII case fold these helpers mean. std::tolower would do the same work
// through a locale lookup on every character; the library never installs a
// locale, so in the "C" locale the two agree on every byte, including the
// bytes at 0x80 and above that both leave alone.
inline char ascii_lower_char(char ch) {
  return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

std::string ascii_lower(std::string value);
bool ascii_equals_case_insensitive(const std::string& left,
                                   const std::string& right);
// Case-insensitive comparison that folds in place instead of building a
// lower-cased copy of either side.
bool ascii_equals_case_insensitive(std::string_view left,
                                   std::string_view right);
// True when `value` contains `needle` case-insensitively, without lower-casing
// either string into a temporary.
bool ascii_contains_case_insensitive(std::string_view value,
                                     std::string_view needle);
bool ascii_starts_with_case_insensitive(const std::string& value,
                                        std::string_view prefix);
bool ascii_starts_with_case_insensitive(const std::string& value,
                                        std::size_t offset,
                                        std::string_view prefix);
void replace_all_case_insensitive(std::string& value,
                                  const std::string& needle,
                                  const std::string& replacement);
std::string capitalize_bookmanager_words(std::string value);
std::string normalize_logical_control_value(const std::string& key,
                                            std::string value);
std::string normalize_toc_title(std::string value);
std::string normalize_toc_id(std::string value);
std::string collapse_ascii_whitespace(std::string value);
std::string annotate_decoded_placeholders(const std::string& value);

std::vector<ResourceEntry> build_resources(
    const std::vector<std::uint8_t>& bytes,
    const BooDirectory& directory);
std::string strip_fixed_line_overflow_tokens(
    std::string value,
    bool allow_wide_short_boundary = false,
    bool allow_content_origin = false);
std::map<std::string, std::string> extract_font_definitions(
    const std::vector<std::string>& decoded_records);
// `sources` are the typed sources of the same records, in any order: the
// font-span trace reads its display columns off their carried display-line
// framing, because a CFONT operand is a column and the flattened decoded
// string above measures bytes (issue #82).
std::vector<BooLogicalRecordTrace> trace_decoded_records(
    const std::vector<std::string>& decoded_records,
    const std::vector<DecodedLogicalRecordSource>& sources,
    std::uint32_t first_logical_record,
    const std::map<std::string, std::string>& font_definitions);
bool looks_like_control_boundary(const std::string& decoded_record,
                                 const std::string& lower_record,
                                 std::size_t offset);
bool looks_like_gml_control_at(const std::string& value, std::size_t offset);
std::size_t skip_decoded_separators(const std::string& value);
std::string extract_topic_header_id(const std::string& decoded_record);
// A control whose value is a single word, read as that word and no more.
//
// The boundary scan below stops at an enumerated set of separator spellings,
// which works only for the separators that have been seen. Where the value
// cannot contain a space -- a heading level is `:H3`, `:TOC`, `:COVER` --
// taking the first word needs no such list and cannot run on into the rest
// of the record.
std::string extract_control_word_value(const std::string& record,
                                       const std::string& marker);
std::string extract_control_value_until_boundary(const std::string& record,
                                                 const std::string& marker);
std::uint32_t extract_uint_control_value(const std::string& record,
                                         const std::string& marker);

std::optional<std::uint16_t> read_compact_length(
    const std::vector<std::uint8_t>& bytes,
    std::size_t& offset,
    std::size_t end_offset);
std::uint32_t physical_page_for_logical(const BooDirectory& directory,
                                        std::uint32_t logical_page);
// The table that turns the dictionary's literal bytes into token words, as
// the directory version and text parameter select it. Throws for a
// combination no real book has shown.
const EbcdicCodec& dictionary_literal_codec(const BooDirectory& directory);
std::map<std::uint16_t, TokenWords> decode_experimental_dictionary(
    const std::vector<std::uint8_t>& bytes,
    const BooDirectory& directory);
TokenWords assemble_logical_record(const std::vector<TokenWords>& tokens);
AssembledLogicalRecord assemble_logical_record_with_sources(
    const std::vector<TokenWords>& tokens);
// Byte offsets into token_words_to_ascii(assembled.words) at which each source
// token's own output begins. This is where one header control can end and the
// next begin: the separator between two controls is a rendering artefact --
// a decoder placeholder, a run of spaces, or nothing at all -- but the token
// boundary underneath it is carried by the decode and is the same in every
// book.
std::vector<std::size_t> assembled_token_output_offsets(
    const AssembledLogicalRecord& assembled);
// One header record's token boundaries: where each source token begins in the
// record's ASCII projection, and the display-line role the record decoder gave
// that token. The two vectors are indexed alike and are both indexed by the
// record's source token ordinal.
struct LogicalRecordTokenBoundaries {
  std::vector<std::size_t> offsets;
  // Empty when the record's payload does not tile into whole display lines,
  // which is the only case in which a control boundary has no framing
  // evidence to read.
  std::vector<TokenFramingRole> framing;
};
// `token_offsets` are the offsets above for `decoded_record`. A control's
// value ends at the next token that itself begins a `c<name>=` key; with no
// token evidence no boundary is claimed and the value runs to the end of the
// record.
// `token_framing`, when it is as long as `token_offsets`, names each token's
// display-line role, and the separator run in front of the next key is then
// read off the framing rather than guessed from what the run renders as.
std::vector<BooLogicalControl> extract_logical_controls(
    const std::string& decoded_record,
    const std::vector<std::size_t>& token_offsets,
    const std::vector<TokenFramingRole>& token_framing = {});
// True when a `c<name>=` control key begins exactly at `offset`.
bool control_key_begins_at(const std::string& decoded_record,
                           const std::string& lower_record,
                           std::size_t offset);
// `header_token_boundaries`, when given, receives the token offsets and the
// display-line framing for the leading records that make up the book header --
// up to and including the record that carries `cdocnum=`, which is where the
// header's controls stop being read (extract_book_logical_controls).
// `stop_after_book_header` returns as soon as the book header closes, so a
// caller that only wants the book's own properties decodes the leading
// records rather than the whole stream.  It needs `header_token_boundaries`,
// which is what tracks where the header ends.
std::vector<std::string> decode_experimental_logical_records(
    const std::vector<std::uint8_t>& bytes,
    const BooDirectory& directory,
    std::vector<LogicalRecordPayloadRange>* payload_ranges = nullptr,
    std::vector<LogicalRecordTokenBoundaries>* header_token_boundaries =
        nullptr,
    bool stop_after_book_header = false,
    std::map<std::size_t, TopicHeaderFraming>* topic_header_framing = nullptr);
// Decodes one logical record's payload from the file bytes. This is the token
// decoder the whole pipeline is built on, exposed so a provenance slice can be
// proven against the file by decoding its record again.
LogicalRecordIR decode_record_payload_ir(
    const std::vector<std::uint8_t>& bytes,
    const BooDirectory& directory,
    const std::map<std::uint16_t, TokenWords>& token_strings,
    std::size_t payload_begin,
    std::size_t payload_end,
    std::uint32_t logical_record);
// Re-decodes the whole tokens stored in `[byte_begin, byte_end)` of the BOO
// file with no record or layout context, so a provenance slice can be proven
// against the file bytes it names. Empty when the window does not tile into
// whole tokens.
std::optional<std::vector<LogicalTokenIR>> decode_source_byte_range_tokens(
    const std::vector<std::uint8_t>& bytes,
    const BooDirectory& directory,
    const std::map<std::uint16_t, TokenWords>& token_strings,
    std::size_t byte_begin,
    std::size_t byte_end);
// The context's token dictionary, built on first use and thereafter
// immutable, so the returned reference is valid for the context's lifetime
// and may be read concurrently.
const std::map<std::uint16_t, TokenWords>& source_dictionary_for(
    const LogicalDecodeContext& context);
std::vector<DecodedLogicalRecordSource>
decode_logical_record_sources(const LogicalDecodeContext& context,
                              std::uint32_t first_logical_record,
                              std::uint32_t end_logical_record);
std::vector<std::uint32_t> parse_content_page_record_starts(
    const std::vector<std::uint8_t>& bytes,
    const BooDirectory& directory);
std::vector<std::uint32_t> parse_topic_record_starts(
    const std::vector<std::uint8_t>& bytes,
    const BooDirectory& directory);
std::vector<BooLogicalControl> extract_book_logical_controls(
    const std::vector<std::string>& decoded_records,
    const std::vector<LogicalRecordTokenBoundaries>& record_token_boundaries);
const TopicData* find_topic_data(const std::vector<TopicData>& topics,
                                 const std::string& topic_id);

// `display_line_starts`, when non-empty, are the flattened-string offsets at
// which the record's display lines begin (toc_entry_framing.hpp).  A `CTocE`
// title is line content and ends where the next line's length byte starts, so
// passing them stops a title from absorbing that byte's dictionary spelling.
// An empty vector means the record has no decided framing: the title then
// runs to the next entry, as it did before the framing was carried.
// How a `CTocE` line lays out its fields.  A version 1.2 book writes
// `CTocE <nesting> <style> <id> <title>`; a version 1.0 or 1.1 book writes
// `CTocE <style> <id> <title>` and stores no nesting (doc/boo-spec, toc).
enum class TocEntryGrammar {
  nesting_and_style,
  style_only,
};
TocEntryGrammar toc_entry_grammar(const BooDirectory& directory);
// The length of a topic's `CPARENT` chain: 0 for a top-level topic.  No value
// when the chain cannot be followed to the top (a parent never read, a parent
// that is not a topic of the book, or a cycle).
std::optional<std::uint32_t> parent_chain_length(
    const std::vector<TopicData>& topics, const std::string& topic_id);
std::vector<TocEntry> extract_toc_entries(
    const std::string& decoded_record,
    const std::vector<std::size_t>& display_line_starts = {},
    TocEntryGrammar grammar = TocEntryGrammar::nesting_and_style);
bool is_contents_topic_record(const std::string& decoded_record);
bool is_topic_header_record(const std::string& decoded_record);
void attach_topic_data(
    TocEntry& entry,
    const TopicData& topic,
    const std::map<std::string, std::string>* topic_titles = nullptr);
// `record_display_line_starts`, when given, is parallel to `decoded_records`
// and carries each record's display-line starts (toc_entry_framing.hpp).
// `record_sources` supplies native opcode identity for the topic stop scan;
// without decided framing the legacy lexical boundary rule is retained.
std::vector<TocEntry> build_table_of_contents(
    const std::vector<std::string>& decoded_records,
    const std::vector<TopicData>& topics,
    bool attach_records = true,
    const std::vector<std::vector<std::size_t>>* record_display_line_starts =
        nullptr,
    const std::vector<DecodedLogicalRecordSource>* record_sources = nullptr,
    TocEntryGrammar grammar = TocEntryGrammar::nesting_and_style);
// Topic identities, boundaries and header titles.  The title is read off the
// `ST` display line of the topic's own metadata record, so this needs the
// positioned decode context and not only the flattened record strings
// (topic_header_title.hpp).
std::vector<TopicData> build_topics(const LogicalDecodeContext& context,
                                    bool copy_records = true);

BooBookProperties build_book_properties(
    const std::vector<BooLogicalControl>& controls);

BooPageRole classify_run(std::uint32_t start_page,
                         std::uint16_t page_class,
                         const BooDirectory& directory);
std::vector<BooPageRun> build_page_runs(const std::vector<std::uint8_t>& bytes,
                                        const BooDirectory& directory);

} // namespace geist::detail
