// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "geist/detail/layout/display_lines.hpp"

#include "geist/detail/layout/display_lines.hpp"
#include "geist/detail/layout/font_span_ir.hpp"
#include "geist/detail/core/internal.hpp"
#include "geist/detail/ir/prose/prose_topic_ir.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Internal working types of the prose topic family, shared by its
// extraction units: prose_topic_spans.cpp (table/figure span plan),
// prose_topic_stream.cpp (envelope and body token stream),
// prose_topic_lines.cpp (display rows), prose_topic_blocks.cpp (blocks,
// inlines, trailing menu) and prose_topic_ir.cpp (extraction entry point,
// verification, formatting).
namespace geist::detail::prose_internal {

constexpr auto npos = static_cast<std::size_t>(-1);
constexpr std::uint16_t unmapped_word = 0xFFFF;
constexpr std::uint16_t bullet_glyph_word = 0x2666;

bool fail(std::string* error, std::string message);

struct TokenView {
  std::size_t record = 0;  // index into records
  std::size_t token = 0;
  std::uint16_t prefix = 3;  // spacing prefix, 3 == default
  bool has_prefix = false;
  std::vector<std::uint16_t> body;  // words after the prefix
  std::uint8_t width = 0;
  std::uint16_t value = 0;  // encoded one-byte value when width == 1
};

// Row-control bytes observed in one-byte marker slots across the corpus:
// the sentinel/box runs 4..6, glyph slots 15..27, and the word-shaped slots
// 28..43 (SC31-711 `a`/`action`/`any`/`application`/`access`, ACPZMST1 `a`
// 42, N2AH1MST `access` 0x1c).  Hosted pages never display those words.  A
// one-byte word above this range before a lone origin run is a genuine word
// of an exactly full row or of an aligned column (QSYSNEWG FRONT_1 `400`
// 214, SC31-711 1.2 `C` 139); such a topic fails closed.
constexpr std::uint16_t row_control_byte_limit = 48;

TokenView view_token(const std::vector<DecodedLogicalRecordSource>& records,
                     std::size_t record, std::size_t token);
bool is_bare(const TokenView& view);
bool is_space_run(const TokenView& view);
bool box_word(std::uint16_t word);
bool is_placeholder_run(const TokenView& view);
bool is_glyph(const TokenView& view);
bool is_bullet_glyph(const TokenView& view);
bool is_visible(const TokenView& view);
bool is_padding(const TokenView& view);
// True when the token the view names is a display line's length byte, as
// decided once by the record decoder and carried on the token
// (`TokenFramingRole::line_length`).  It is the row-control slot: structure,
// never displayed text and never a control's payload, whatever word the
// dictionary happens to spell for the byte.  The spelling is an ordinary
// word often enough (`additional`, `access`, `csourcefn`, `.`) that nothing
// local can tell the two apart, which is why this reads the carried framing
// and never re-derives it.  False on an unframed record, where there is no
// decided framing to appeal to.
bool is_row_control_slot(const std::vector<DecodedLogicalRecordSource>& records,
                         const TokenView& view);
bool punctuation_glyph_token(const TokenView& view);
bool is_separator(const TokenView& view);
std::string word_text(std::uint16_t word);
std::string body_text(const TokenView& view);
std::string display_body_text(const TokenView& view);

std::size_t segment_of(const DecodedLogicalRecordSource& record,
                       std::size_t token);
// Tokens whose decoded output intersects the opcode/operand ranges of a
// segment (sorted ascending); the remaining segment tokens are its payload.
std::vector<std::size_t> operand_tokens(
    const DecodedLogicalRecordSource& record, const ControlSegmentIR& segment);
DocumentSourceSliceIR token_slice(const DecodedLogicalRecordSource& record,
                                  std::size_t begin, std::size_t end);
std::vector<DocumentSourceSliceIR> slices_for(
    const std::vector<DecodedLogicalRecordSource>& records,
    const std::vector<std::pair<std::size_t, std::size_t>>& refs);
bool valid_anchor_id(const std::string& value);
// `<column> <length> <target>` selector operands.
bool parse_selector_operand(const std::string& text, std::size_t& column,
                            std::size_t& length, std::string& target);
std::string operand_text(const DecodedLogicalRecordSource& record,
                         const OutputRangeIR& range);
std::string normalize_title(std::string value);

enum class ItemKind {
  token,
  font,
  select,
  anchor,
  span,  // a table/figure span; every token of its region is already owned
  segment_end,
  layout,  // a `CZ` layout directive (prose_topic_cz.cpp)
};

// One `CZ <mode> <tag> [<left> <indent>]` directive of the CZ dialect
// (doc/boo-spec/markup.adoc, "CZ layout directives").  `mode` and `tag` are lower
// case; `anchor_id` carries the `SRFTN<id>` of a footnote (`flow fn`) and
// `SREFTN` arrives as `off fn`.
struct LayoutDirective {
  std::string mode;  // flow, off, break
  std::string tag;   // p, pc, ul, li, dl, dt, nt, fn, h2, eul, xmp, ...
  std::size_t left = 0;
  std::size_t indent = 0;
  std::string anchor_id;
  DocumentSourceSliceIR source;
  // The directive's line stands between the rows of a closed box the line
  // build draws as stored (prose_topic_lines.cpp, `cz_pre_zone_box`).
  bool inside_box = false;
};

struct Item {
  ItemKind kind = ItemKind::token;
  TokenView token;
  // An inter-segment token claimed by no control segment.
  bool separator = false;
  // An unclaimed width-2 `,` or `?` that ends its native display line in
  // front of the next control: display text only where a CFONT span of its
  // own row covers its cell exactly, otherwise padding.
  bool styled_terminal = false;
  // An arrow word claimed by no control segment.  It is a drawn cell of its
  // display row, and only a planned drawing region proves where that row
  // goes; outside one the line builder declines.
  bool drawn_arrow = false;
  bool title_start = false;
  // The `ST` control carried no payload token at all, so the topic's title is
  // empty and this segment end completes it.
  bool empty_title = false;
  // The flattened dialect's footnote end marker `SREFTN`: the reader prints
  // `</h5></a>` on its line, so the footnote's paragraph ends here whatever
  // row follows (ICHA6MST 5.0, hosted DT 19910801172557).
  bool footnote_end = false;
  // A bare `SRGLS`: the reader looks ahead for a glossary letter box and,
  // when the next drawn rows are one, prints a letter divider instead.
  bool glossary_letter = false;
  // The anchor of an `SRFIG<id>` that opens no figure
  // (`SpanPlan::anchor_figure_openers`).
  bool figure_anchor = false;
  bool index_start = false;
  bool continuation_start = false;
  std::vector<FontSpanIR> spans;
  std::size_t column = 0;
  std::size_t length = 0;
  std::string target;
  CrossReferenceTargetKindIR target_kind = CrossReferenceTargetKindIR::anchor;
  std::vector<std::string> target_alternatives;
  DocumentSourceSliceIR target_source;
  // A `PIC<n>` selector standing in prose: `target` is the resource catalog
  // id and the columns it covers spell the `PICTURE n` placeholder the
  // compiler wrote there, which the image replaces.
  bool picture = false;
  std::string anchor_id;
  std::size_t span_index = 0;
  DocumentSourceSliceIR source;
  LayoutDirective directive;
};

// The roles whose tokens the rendered document prints characters for.  A
// structural role (marker, origin, fill, spacing, padding), a control role
// (envelope, control, menu) and a span claim (table, figure) all name tokens
// the reader does not print as their own words, and a control's operand run
// legitimately crosses a display-line boundary, so those may fall on a
// length byte.
inline bool displayed_role(ProseTokenRoleIR role) {
  switch (role) {
  case ProseTokenRoleIR::title:
  case ProseTokenRoleIR::bullet:
  case ProseTokenRoleIR::ordinal:
  case ProseTokenRoleIR::gap:
  case ProseTokenRoleIR::text:
  case ProseTokenRoleIR::index_keyword:
  case ProseTokenRoleIR::index_term:
  case ProseTokenRoleIR::index_structure:
    return true;
  default:
    return false;
  }
}

struct Ledger {
  const std::vector<DecodedLogicalRecordSource>* records = nullptr;
  std::vector<ProseTokenDispositionIR> entries;
  std::map<std::pair<std::uint32_t, std::size_t>, std::size_t> index;
  // While a Checkpoint is open, the prior value of every entry `at()` hands
  // out, so a tentative claim can be undone without copying the whole topic.
  std::vector<std::pair<std::size_t, ProseTokenDispositionIR>>* journal =
      nullptr;

  explicit Ledger(const std::vector<DecodedLogicalRecordSource>& sources)
      : records(&sources) {
    for (const auto& record : sources)
      for (std::size_t token = 0; token < record.ir.tokens.size(); ++token) {
        index.emplace(std::make_pair(record.logical_record, token),
                      entries.size());
        ProseTokenDispositionIR entry;
        entry.token = {record.logical_record, token};
        entries.push_back(std::move(entry));
      }
  }
  ProseTokenDispositionIR& at(std::size_t record, std::size_t token) {
    const auto found = index.at({(*records)[record].logical_record, token});
    if (journal != nullptr)
      journal->emplace_back(found, entries[found]);
    return entries[found];
  }
  bool assign(std::size_t record, std::size_t token, ProseTokenRoleIR role,
              std::string* error, std::size_t span = npos) {
    auto& entry = at(record, token);
    if (entry.role != ProseTokenRoleIR::unassigned) {
      return fail(error, "token " + std::to_string(token) + " of record " +
                             std::to_string(entry.token.logical_record) +
                             " received two dispositions");
    }
    // A display line's length byte is structure, never a word.  Whatever
    // the dictionary spells for that byte -- `cparent`, `cfont`, `SRCFILE`,
    // `.`, `are`, `access` -- the reader never displays it, so no lowering
    // may claim it as something the document prints.  The framing that
    // decides this is the decoder's, stamped on the token at decode time
    // (book_ir.hpp, `TokenFramingRole`); nothing local can tell the two
    // roles apart, which is exactly why every consumer that re-derived the
    // walk eventually got it wrong.
    if (displayed_role(role) &&
        is_display_line_length_token((*records)[record], token)) {
      return fail(error, "token " + std::to_string(token) + " of record " +
                             std::to_string(entry.token.logical_record) +
                             " is a display-line length byte and cannot be "
                             "claimed as displayed text");
    }
    entry.role = role;
    entry.span = span;
    return true;
  }
};

// Undo scope over a Ledger. Every entry handed out while it is open is
// journalled; `rollback()` restores them, newest first. Without a rollback
// the claims stand, and an enclosing checkpoint inherits the journal so it
// can still undo them.
class LedgerCheckpoint {
public:
  explicit LedgerCheckpoint(Ledger& ledger)
      : ledger_(ledger), outer_(ledger.journal) {
    ledger_.journal = &journal_;
  }
  LedgerCheckpoint(const LedgerCheckpoint&) = delete;
  LedgerCheckpoint& operator=(const LedgerCheckpoint&) = delete;
  ~LedgerCheckpoint() {
    ledger_.journal = outer_;
    if (outer_ != nullptr)
      for (auto& item : journal_)
        outer_->push_back(std::move(item));
  }
  void rollback() {
    for (auto item = journal_.rbegin(); item != journal_.rend(); ++item)
      ledger_.entries[item->first] = std::move(item->second);
    journal_.clear();
  }

private:
  Ledger& ledger_;
  std::vector<std::pair<std::size_t, ProseTokenDispositionIR>>* outer_;
  std::vector<std::pair<std::size_t, ProseTokenDispositionIR>> journal_;
};

// Gives one text token whole to `block`/`inline_index` in the ledger.
bool claim_token_whole(const std::vector<DecodedLogicalRecordSource>& records,
                       Ledger& ledger, std::size_t record, std::size_t token,
                       std::size_t block, std::size_t inline_index,
                       std::string* error);

// Source extent of one table/figure span: the segments of records
// [begin_record, end_record] from the region's first token to its last
// owned token.  A segment inside a region is skipped by the stream pass;
// tokens of the closing segment that the region does not own (the prose
// glued after `SRETBL`/`SREFIG`) enter the stream as body text.
struct SpanRegion {
  std::size_t span = 0;
  std::size_t begin_record = 0;
  std::size_t begin_segment = 0;
  std::size_t begin_token = 0;
  std::size_t end_record = 0;
  std::size_t end_segment = 0;
  std::size_t end_token = 0;  // inclusive
};

// A picture-less `SRFIG<id> ... SREFIG` frame around one or more table
// spans (SC31-711 4.0 `SRFIGTBLUNIQ6` around `SRTBLTBLUNIQ6`; hosted
// BookServer serves `<a name="FIGTBLUNIQ6">` before the table anchor).  The
// frame contributes its anchor; display rows the frame draws itself around
// the table (ITPPIBOK 4.3.5.4) belong to the enclosed table span
// (`ProseSpanIR::frame_before`/`frame_after`), any other spacing inside it
// is padding, and every other visible token belongs to a table span or to a
// prose line the stream lowers.
// A closed box of a frame's prose: its top rule's length byte and its
// bottom rule's last token, as (record index, token) pairs.
using FrameProseBox = std::pair<std::pair<std::size_t, std::size_t>,
                                std::pair<std::size_t, std::size_t>>;

struct FrameRegion {
  std::size_t begin_record = 0;
  std::size_t begin_segment = 0;
  std::size_t end_record = 0;
  std::size_t end_segment = 0;
  std::string anchor_id;
  DocumentSourceSliceIR source;
  // Closed boxes inside the frame that hold no table row: the stream draws
  // them as in prose (SC24-5527-02 COMMENTS `Note` box).
  std::vector<FrameProseBox> prose_boxes;
  bool in_prose_box(std::size_t record, std::size_t token) const {
    const std::pair<std::size_t, std::size_t> at{record, token};
    for (const auto& box : prose_boxes)
      if (box.first <= at && at <= box.second) return true;
    return false;
  }
};

struct SpanPlan {
  std::vector<SpanRegion> regions;  // source order
  std::vector<FrameRegion> frames;
  // `SI` subject-index entries a table envelope carries; hidden, like the
  // ones the display-line pass finds in prose.
  std::vector<ProseIndexTermIR> index_terms;
  // `SRFIG<id>` openers that open no figure -- no picture selector, no
  // `SREFIG` -- (record index, first token): each is a bare anchor.
  std::set<std::pair<std::size_t, std::size_t>> anchor_figure_openers;
  template <typename Region>
  static const Region* find_segment(const std::vector<Region>& list,
                                    std::size_t record, std::size_t segment) {
    for (const auto& region : list) {
      if (record < region.begin_record || record > region.end_record) continue;
      if (record == region.begin_record && segment < region.begin_segment)
        continue;
      if (record == region.end_record && segment > region.end_segment)
        continue;
      return &region;
    }
    return nullptr;
  }
  const SpanRegion* region_of_segment(std::size_t record,
                                      std::size_t segment) const {
    return find_segment(regions, record, segment);
  }
  const FrameRegion* frame_of_segment(std::size_t record,
                                      std::size_t segment) const {
    return find_segment(frames, record, segment);
  }
};

// Extracts every table envelope and figure region of the topic, fails
// closed on any decline, claims every token of every region in the ledger
// (block cells with the span's role, blank/placeholder tokens as region
// structure, anything visible rejects) and records the spans on `topic`
// without positions.
bool plan_spans(const std::vector<DecodedLogicalRecordSource>& records,
                const LayoutIR& layout, const OwnershipIR& ownership,
                const std::set<std::string>* resource_ids, Ledger& ledger,
                ProseTopicIR& topic, SpanPlan& plan, std::string* error);

struct Envelope {
  std::string heading_level;
  // The raw lower-cased CHDLEVEL operand: `h1`..`h6`, or a front-matter form
  // such as `cover`/`toc`/`preface` that the reader serves as `h1`; empty
  // when the envelope carries no CHDLEVEL.
  std::string heading_form;
  // First body segment.  The metadata run may span logical records, so the
  // body starts at (body_record, body_segment_begin).
  std::size_t body_record = 0;
  std::size_t body_segment_begin = 0;
  std::vector<ProseAnchorIR> leading_anchors;
  bool glued_title = false;
  std::size_t glued_title_record = 0;
  // The `ST` opcode token of a glued title, which opens the title's display
  // line; `npos` when unknown.
  std::size_t glued_title_opcode = static_cast<std::size_t>(-1);
  std::vector<std::size_t> glued_title_tokens;
  // The topic has no `ST` line at all: the display line after `CSOURCEFN`
  // is already a body row, and the flattened splitter glued it into the
  // `CSOURCEFN` segment.  These are that segment's tokens from the row's
  // length byte on; they open the body.
  bool untitled = false;
  std::size_t untitled_record = 0;
  std::vector<std::size_t> untitled_tokens;
};

struct StreamBuild {
  const SpanPlan* plan = nullptr;  // input: table/figure regions to skip
  // Input: the book's lower-cased resource catalog ids.  A `PIC<n>`
  // selector standing in prose is admitted only when the picture it names
  // is in the catalog; a null set admits none.
  const std::set<std::string>* resource_ids = nullptr;
  std::vector<Item> items;
  std::vector<ProseAnchorIR> leading_anchors;
  std::vector<ProseAnchorIR> trailing_anchors;
  std::vector<ProseIndexTermIR> trailing_index_terms;
  std::size_t menu_record = npos;  // first record holding menu controls
  std::size_t menu_segment = npos;
  // Source slice of an `ST` control with no payload: an empty title still
  // needs provenance, and the control's own tokens are it.
  std::optional<DocumentSourceSliceIR> empty_title_source;
  // The topic has no `ST` line, so it has no title and no heading
  // (`Envelope::untitled`).
  bool untitled = false;
  // Input: the number of table/figure spans the plan admitted.  A second
  // `ST` line becomes span `span_base + n` for the n-th entry of
  // `repeated_titles`.
  std::size_t span_base = 0;
  std::vector<ProseRepeatedTitleIR> repeated_titles;
  // Output: the description of each picture a BUILD 1.3 artwork envelope
  // standing in prose describes (`csartdesc <n>` .. `ceartdesc`), by the
  // picture's lower-cased resource id.
  std::map<std::string, std::string> picture_descriptions;
};

bool parse_envelope(const std::vector<DecodedLogicalRecordSource>& records,
                    Ledger& ledger, Envelope& envelope, std::string* error);
bool collect_stream(const std::vector<DecodedLogicalRecordSource>& records,
                    const Envelope& envelope, Ledger& ledger,
                    StreamBuild& build, std::string* error);

struct Cell {
  std::size_t record = npos;  // npos == synthetic inter-token space
  std::size_t token = 0;
  std::string text;
  bool space = false;
};

struct Span {
  std::size_t begin = 0;
  std::size_t end = 0;
  FontStyleIR style = FontStyleIR::unknown;
  std::string target;  // non-empty == cross-reference span
  CrossReferenceTargetKindIR target_kind = CrossReferenceTargetKindIR::anchor;
  std::vector<std::string> target_alternatives;
  DocumentSourceSliceIR target_source;
  // A picture selector: the covered columns are an image, not a link.
  bool picture = false;
};

struct Line {
  std::size_t origin = 0;
  std::size_t breaks_before = 0;
  bool anchor_before = false;
  std::size_t anchor_index = npos;
  bool bullet = false;
  // A revision mark in the row margin opened the row (the reader's
  // three-column margin; the mark draws in it).
  bool margin_marked = false;
  // First text cell: the cells before it are the origin run, a bullet glyph
  // or slot, a change bar, and (CZ ordered items) the ordinal label.
  std::size_t text_begin = 0;
  // Governing CZ directive (index into LineBuild::directives), npos in the
  // flattened dialect.
  std::size_t directive = npos;
  // A row of a drawn box region: `cells` are the hosted display columns of
  // the source display line, verbatim, and the row joins the preformatted
  // block of its region instead of reflowing.
  bool box = false;
  // The row is the first row of its region.  A region's first row with an
  // empty display line or a table/figure span in front of it starts a new
  // preformatted block (prose_topic_blocks.cpp, `build_blocks`).
  bool box_first = false;
  // The row belongs to a glossary letter box after a bare `SRGLS`: the box
  // prints as its letter, a level-2 heading (see `build_box_block`).
  bool letter_box = false;
  // The row belongs to an implicit CFONT grid region rather than a drawn
  // box; it is printed the same way (see `implicit_grid_region`).
  bool grid = false;
  // A native display row whose only visible cells are U+2500. It is a
  // semantic separator, not a text row; the exact framing below supplies
  // the source provenance of the eventual thematic-break block.
  bool thematic_break = false;
  std::size_t thematic_record = npos;
  std::size_t thematic_token_begin = 0;
  std::size_t thematic_token_end = 0;
  // Exact native framing of a drawn-box row.  Empty rows own no display
  // cells, so their source extent cannot be reconstructed from `cells`.
  std::size_t box_record = npos;
  std::size_t box_token_begin = 0;
  std::size_t box_token_end = 0;
  std::vector<Cell> cells;
  std::vector<Span> fonts;
  std::vector<Span> links;
};

// A table/figure span between two display lines: the span precedes
// lines[line] (== lines.size() at the end) and follows the first
// `anchors_seen` body anchors.
struct SpanMark {
  std::size_t span = 0;
  std::size_t line = 0;
  std::size_t anchors_seen = 0;
};

struct LineBuild {
  std::vector<Line> lines;
  std::vector<SpanMark> span_marks;
  std::vector<ProseAnchorIR> body_anchors;
  // Per body anchor: the later anchor that arrived before any row opened
  // after it, so both precede the same row (npos: none).  Only the later one
  // marks the row (`Line::anchor_index`).
  std::vector<std::size_t> anchor_successors;
  std::vector<ProseIndexTermIR> index_terms;
  std::string title;
  // Every visible word of the `ST` control's payload, in source order,
  // including the words after the display-row break that ends the title.
  // Both the typed title and the legacy string projection of the same
  // control are truncations of this run, so it is what corroborates them.
  std::string title_run;
  std::vector<std::pair<std::size_t, std::size_t>> title_refs;
  // CZ directives in source order; empty for the flattened dialect.
  std::vector<LayoutDirective> directives;
  // The topic names an `SRFIG<id>` that opens no figure: its `cz OFF FIG` ..
  // `cz OFF EFIG` pair delimits rows printed as stored, not a figure span.
  bool figure_anchors = false;
};

// One drawn box region embedded in prose: a `U+250C ... U+2510` top rule,
// one or more rows carrying rails at those fixed columns and a
// `U+2514 ... U+2518` bottom rule. Rows may carry annotations outside the
// rails, and genuine empty display rows remain part of the region when a
// later aligned bottom closes it. Hosted BookServer prints the complete
// native display lines verbatim inside its <pre>.
struct BoxLine {
  std::size_t record = 0;
  DisplayLineIR line;
  std::string text;                    // hosted display text
  std::vector<std::uint16_t> columns;  // one word per display column
};

struct BoxRegion {
  std::vector<BoxLine> lines;  // source order, control-only lines dropped
  // Subject-index display lines the region skipped: hosted displays no part
  // of them, but their words are the topic's index terms, so the line builder
  // lowers them instead of printing them.
  std::vector<BoxLine> index_lines;
  std::size_t begin_record = 0;
  std::size_t begin_token = 0;  // the top rule's length byte
  std::size_t end_record = 0;
  std::size_t end_token = 0;  // last token of the bottom rule, inclusive
  // True for a box whose top and bottom rules are both proven; false for an
  // open drawing.
  bool closed = false;
  // True for the rows of an implicit CFONT grid (`implicit_grid_region`).
  bool grid = false;
  // Bare `SR<id>` anchor lines between the rows of an open drawing (record
  // index, the line's length byte): each wraps the row after it.
  std::vector<std::pair<std::size_t, std::size_t>> anchor_lines;
};

// Every closed box region, every open native drawing and every inline syntax
// diagram of the topic, in source order.  An open drawing or a diagram has
// no rails to prove: its `begin_token` is its first row's length byte and
// `end_token` its last row's last token.
// Declines silently (returns no region) when a record's display lines do not
// parse.
std::vector<BoxRegion> plan_boxes(
    const std::vector<DecodedLogicalRecordSource>& records);

// The display rows of an implicit CFONT grid, as one verbatim region: every
// display line from the one after the grid's header `cfont` line (the line
// holding `header_token` of record `header_record`) to the end of the topic
// source, which the grid owns (doc/boo-spec/markup.adoc, "Implicit CFONT
// grids").  Hosted BookServer serves those rows inside its `<pre>` at their
// native columns -- key at the first header group's column, value and its
// continuation lines at the second's -- with the empty display line between
// two entries, so the region keeps them exactly as a drawn box keeps its
// rows.  Declines (no region, `error` set) when a record's display lines do
// not parse, when the header control is not alone on its line, or when a
// line of the region is a control other than `cfont`/`cselect`/`SI`, a row
// that is not wholly display text, or a cell without a proven hosted glyph.
std::optional<BoxRegion> implicit_grid_region(
    const std::vector<DecodedLogicalRecordSource>& records,
    std::size_t header_record, std::size_t header_token, std::string* error);

// Every display row drawn from box words alone, with a corner, rail or
// junction among them (a row of nothing but `U+2500` is the reader's
// horizontal rule instead).  No prose reading spells such a row, so the line
// builder must draw every one of them -- inside a planned region, or as
// drawn cells of a row -- or decline the topic; see `build_lines`.
std::vector<BoxLine> drawn_box_rows(
    const std::vector<DecodedLogicalRecordSource>& records);

// The `SRTBL<id>` / `SRETBL` controls that stand inside a closed drawn box
// as the box's own markup, and the `SRTBL<id>` / `SRFIG<id>` openers directly
// above a box whose `SRETBL` / `SREFIG` closers stand inside it, as (record
// index, first source token) pairs.  See prose_topic_boxes.cpp for the
// shapes and their evidence.
std::set<std::pair<std::size_t, std::size_t>> box_enclosed_envelopes(
    const std::vector<DecodedLogicalRecordSource>& records);

// The bare `SR<id>` anchor controls that stand alone on the display line
// directly above a closed box's top rule and whose flattened payload is
// rows of that box, as (record index, first source token) pairs.  See
// prose_topic_boxes.cpp for the shape and its evidence.
std::set<std::pair<std::size_t, std::size_t>> box_leading_anchors(
    const std::vector<DecodedLogicalRecordSource>& records);

// The subset of `box_leading_anchors` spelled `SRFIG<id>` that open no
// figure: no `SREFIG` follows them in the topic.  Such an opener is the
// box's anchor `FIG<id>` (SC09-138 3.1.9 `SRFIGFIGUNIQ30`); the figure pass
// declines it as unterminated and the span plan leaves it to the stream.
std::set<std::pair<std::size_t, std::size_t>> box_leading_figure_openers(
    const std::vector<DecodedLogicalRecordSource>& records);

bool build_lines(const std::vector<DecodedLogicalRecordSource>& records,
                 const std::vector<Item>& items, Ledger& ledger,
                 LineBuild& out, std::string* error);
std::string line_text(const Line& line);
// Builds the preformatted block of one drawn box region from its rows
// [begin, end) (`Line::box`), the rows printed verbatim.
bool build_box_block(const std::vector<DecodedLogicalRecordSource>& records,
                     const std::vector<Line>& lines, std::size_t begin,
                     std::size_t end, ProseBlockIR& block, Ledger& ledger,
                     std::size_t block_index, std::string* error);
// Builds one block's inlines from the display lines [begin, end); text cells
// before each line's `text_begin` are excluded.
bool build_block(const std::vector<DecodedLogicalRecordSource>& records,
                 const std::vector<Line>& lines, std::size_t begin,
                 std::size_t end, ProseBlockIR& block, Ledger& ledger,
                 std::size_t block_index, std::string* error,
                 bool preserve_whitespace = false);
// Native example rows keep their source spacing and styles rather than
// reflowing as prose. Admission requires complete native rows whose visible
// cells are font-covered and include an example-font span. A nonmatch is inert.
bool build_styled_example_block(
    const std::vector<DecodedLogicalRecordSource>& records,
    const std::vector<Line>& lines, std::size_t begin, std::size_t end,
    ProseBlockIR& block, Ledger& ledger, std::size_t block_index,
    bool& matched, std::string* error);
// A source-declared verbatim region whose rows keep their inline styles and
// links: every text line of [begin, end) must be one whole native display
// row, with only empty rows or rows that draw nothing between two of them.
// Blank native rows between text rows become empty rows of the block.  Sets
// `matched` and fills `block` only when every row partitions; otherwise the
// ledger is left as it was and the caller keeps its plain reading.
// `line_rows` maps each text line to its row of the block.
bool build_native_verbatim_block(
    const std::vector<DecodedLogicalRecordSource>& records,
    const std::vector<Line>& lines, std::size_t begin, std::size_t end,
    ProseBlockIR& block, Ledger& ledger, std::size_t block_index,
    bool& matched, std::vector<std::pair<std::size_t, std::size_t>>& line_rows);
std::size_t styled_example_range_end(
    const std::vector<DecodedLogicalRecordSource>& records,
    const std::vector<Line>& lines, std::size_t begin, std::size_t limit,
    Ledger& ledger);
bool build_blocks(const std::vector<DecodedLogicalRecordSource>& records,
                  const LineBuild& lines_build, Ledger& ledger,
                  ProseTopicIR& topic, std::string* error);

// The `cz OFF` tags that open a verbatim region: the rows between the tag and
// its `e`-prefixed closer are display rows served character for character,
// left margin included.  Shared by the line builder (which reads the region to
// resolve display-row framing) and the CZ block builder (which lowers it).
//
// `ADDRESS` is the BookMaster address block.  Hosted BookServer serves it
// exactly like `XMP` and `LINES`: GA19-5486-13 `EDITION` (`GA19-548`, DT
// 19951012161206) and SC21-8295-03 `EDITION`/`FRONT_1` (`SC21-829`, DT
// 19970409135933) each open `<pre width="80">` at `cz OFF ADDRESS` and print
// the address rows in it at their stored columns.
//
// `FIGVERBATIM` is no source tag.  It is the name the stream gives a
// `cz OFF FIG` that opens a verbatim figure region (`CzVerbatimRegion::
// figure`), and `EFIGVERBATIM` its `cz OFF EFIG`, so the builders read the
// region as they read the other verbatim tags.
inline bool cz_verbatim_region_tag(const std::string& tag) {
  return tag == "xmp" || tag == "screen" || tag == "lblbox" ||
         tag == "syntax" || tag == "lines" || tag == "address" ||
         tag == "figverbatim";
}
inline bool cz_verbatim_region_closer(const std::string& tag) {
  return tag.size() > 1 && tag.front() == 'e' &&
         cz_verbatim_region_tag(tag.substr(1));
}

// The `cz OFF` tags that open a *generated* title-page projection.  The book
// compiler laid the source prolog's title-block and metadata fields out as
// display rows and the reader re-flows them rather than serving the columns
// it stored (doc/boo-spec/markup.adoc, "Cover And Title Page Rendering").  Shared by
// the line builder (whose two-run margin rule the projection needs, so that a
// `CFONT` operand lands on the column the row's own cells put its first word
// in) and the CZ block builder (which lowers the region).
inline bool cz_title_page_tag(const std::string& tag) {
  return tag == "cover" || tag == "tipage";
}
inline bool cz_title_page_closer(const std::string& tag) {
  return tag.size() > 1 && tag.front() == 'e' &&
         cz_title_page_tag(tag.substr(1));
}

// `cz OFF ARTWORK`: the artwork region of the CZ dialect.  It is a display
// region like the verbatim tags above -- hosted BookServer opens a
// `<pre width="80">` at the directive and serves the rows in it character for
// character -- but it is not one of them, for two reasons the corpus proves:
// it can carry an inline picture selector whose `PICTURE <n>` placeholder
// hosted replaces with an `<img>`, and the region an `SRFIG`/`SRTBL` envelope
// may not be swallowed by (`cz_verbatim_regions`) is not this one.
//
// The closer is not spelled the same in both books that use the tag.  Over
// the four CZ-dialect books (SC09-2417-00, SC41-485, GX27-3999-00, packet)
// `cz OFF ARTWORK` occurs in exactly three topics: SC41-485 `COMMENTS` closes
// its ten regions `cz OFF EARTWORK 0 0`, while GX27-3999-00 `FRONT_1` and
// `2.4` close theirs `cz OFF EHP0 <left> <indent>` -- the compiler wrote the
// end of the highlight phrase that wraps the artwork instead of the end of
// the region.  `HP0` never opens anything anywhere in the corpus and `EHP0`
// never appears except as an artwork closer, so both spellings close a region
// and neither closes anything else.
// `ARTALT` is the same region around a BUILD 1.3 artwork envelope whose
// picture carries a description (`csart` .. `ceart`, `csartdesc <n>` ..
// `ceartdesc`), closed by `EHP0` like `ARTWORK`: SC41-5612-02 PREFACE.3
// record 35 writes `cz OFF ARTALT`, the envelope, `cz OFF EHP0 0 0`, and
// hosted (DT 19980522111551) serves the picture row in its own
// `<pre width="80">`.
inline bool cz_artwork_region_tag(const std::string& tag) {
  return tag == "artwork" || tag == "artalt";
}
inline bool cz_artwork_region_closer(const std::string& tag) {
  return tag == "eartwork" || tag == "ehp0";
}

// `cz OFF TABDATA`: a fixed-column table of data closed, like the artwork
// region, by the end of the highlight phrase that wraps it.  GA19-5486-13
// `FRONT_2` (record 33 segments 11-14) opens `cz OFF TABDATA`, stores the
// abbreviation rows `K    =  1,024 bytes` .. `dpi  =  dots per inch`, and
// closes `cz OFF EHP1 0 0`; hosted BookServer (`GA19-548`, DT
// 19951012161206) serves every row, blank separators included, in one
// `<pre width="80">`.  `EHP1` occurs nowhere else in the four supplemental
// books and `HP1` opens nothing, so the highlight end closes this region and
// nothing else; `EHP0` remains the artwork's closer only.  `ETABDATA` is the
// dialect's own closer spelling for the tag.
inline bool cz_tabdata_region_tag(const std::string& tag) {
  return tag == "tabdata";
}
inline bool cz_tabdata_region_closer(const std::string& tag) {
  return tag == "etabdata" || tag == "ehp1";
}

// One `cz OFF <verbatim>` .. `cz OFF E<verbatim>` region of a topic, as a
// closed [begin, end] range of (record index, token) positions.  Computed
// once per topic in prose_topic_spans.cpp; the span plan uses it to leave an
// `SRFIG`/`SRTBL` envelope inside such a region alone, and the stream pass
// uses it to admit that envelope's markers as the bare anchors hosted serves
// them as.
struct CzVerbatimRegion {
  std::pair<std::size_t, std::size_t> begin{};
  std::pair<std::size_t, std::size_t> end{};
  // A `cz OFF FIG` .. `cz OFF EFIG` region around a table envelope that no
  // `cz OFF TABLE` declares (`cz_verbatim_regions`).  `begin` is then the
  // `SRFIG<id>` line in front of the directive, when there is one, and
  // `opener` the directive itself.
  bool figure = false;
  std::pair<std::size_t, std::size_t> opener{};
};
std::vector<CzVerbatimRegion> cz_verbatim_regions(
    const std::vector<DecodedLogicalRecordSource>& records);
bool inside_cz_verbatim(const std::vector<CzVerbatimRegion>& regions,
                        std::size_t record, std::size_t token);
bool inside_verbatim_figure(const std::vector<CzVerbatimRegion>& regions,
                            std::size_t record, std::size_t token);

// The box-enclosed envelopes (`box_enclosed_envelopes`) the prose model
// reads as box markup: all of them when every envelope of the topic is
// verbatim or box markup, none otherwise (the table pass then owns every
// envelope, as it always has).
std::set<std::pair<std::size_t, std::size_t>> box_markup_envelopes(
    const std::vector<DecodedLogicalRecordSource>& records);

// CZ dialect (prose_topic_cz.cpp).  `collect_layout_directive` parses one
// `cz` control segment, assigns its opcode/operand tokens and pushes the
// layout item followed by the payload tokens; `build_cz_blocks` replaces the
// origin-based block grouping when the stream carried directives.
bool collect_layout_directive(
    const std::vector<DecodedLogicalRecordSource>& records,
    std::size_t record_index, const ControlSegmentIR& segment,
    std::string& pending_footnote_id, Ledger& ledger,
    std::vector<Item>& items, std::string* error);
bool build_cz_blocks(const std::vector<DecodedLogicalRecordSource>& records,
                     const LineBuild& lines_build, Ledger& ledger,
                     ProseTopicIR& topic, std::string* error);
bool build_menu(const std::vector<DecodedLogicalRecordSource>& records,
                const StreamBuild& build,
                const BookTopicCatalogIR* book_topic_catalog, Ledger& ledger,
                ProseTopicIR& topic, std::string* error);

} // namespace geist::detail::prose_internal
