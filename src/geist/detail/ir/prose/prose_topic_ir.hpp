// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "geist/detail/container/control_ir.hpp"
#include "geist/detail/lowering/document_ir.hpp"
#include "geist/detail/ir/figure_block_ir.hpp"
#include "geist/detail/ir/fixed_table_block_ir.hpp"
#include "geist/detail/layout/font_span_ir.hpp"
#include "geist/detail/layout/layout_ir.hpp"
#include "geist/detail/layout/ownership_ir.hpp"
#include "geist/detail/container/provenance_ir.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace geist::detail {

struct DecodedLogicalRecordSource;
struct BookTopicCatalogIR;

// Whole-topic typed model for ordinary prose topics of the flattened
// fixed-row BookManager dialect (see doc/boo-spec/markup.adoc, "Flattened fixed
// prose"): a heading, optional `SR<id>` anchors, and a body that is a
// sequence of spans in source order: prose spans (display lines that lower
// to paragraphs and simple lists, with inline emphasis from CFONT spans,
// inline cross-references from CSELECT spans and suppressed `SI` index
// terms) interleaved with table spans (one admitted `SRTBL ... SRETBL`
// envelope each, modelled by the fixed-table block) and figure spans (one
// admitted picture region each, modelled by the figure block), and an
// optional trailing CMENU.  Every source token of every record receives
// exactly one disposition below; a token inside a table/figure region is
// claimed by exactly that span.  Any token that cannot be placed, and any
// table envelope or figure region the block extractors decline, rejects
// the whole topic: there are no partially typed topics.
enum class ProseTokenRoleIR {
  unassigned,
  envelope,        // topic metadata control opcode/operand tokens
  control,         // body control opcode/operand tokens (CFONT, CSELECT, SR..)
  padding,         // structural padding runs inside control envelopes
  title,           // ST title words
  spacing,         // bare spacing-prefix token (paragraph/attach control)
  fill,            // end-of-display-line fill run
  origin,          // display-line origin (indent) run
  marker,          // one-byte physical row marker slot, not visible
  bullet,          // list-item glyph
  gap,             // literal in-line space run
  text,            // visible prose cell(s)
  index_keyword,   // the `SI` word
  index_term,      // hidden subject-index term words
  index_structure, // hidden separators of a structured subject-index line
  menu,            // CMENU/CMITEM/CEMENU tokens (validated separately)
  ordinal,         // explicit item number of a CZ ordered-list row (`1.`)
  list_head,       // first word of a several-word CZ ordered-list head (`Step`)
  table,           // claimed by a table span (fixed-table block)
  figure,          // claimed by a figure span (figure block)
};

struct ProseTokenRefIR {
  std::uint32_t logical_record = 0;
  std::size_t token_index = 0;
};

// One inline's claim on a text token.  A token is normally claimed whole by
// exactly one inline (`character_begin == 0` and `character_end` the length of
// the token's decoded word); a token whose display columns a CFONT/CSELECT
// span splits is claimed by two or more inlines, each owning one byte range of
// the decoded word, contiguous and in order (doc/boo-spec/markup.adoc, "Spans And The
// Display Row").
struct ProseInlineClaimIR {
  std::size_t block = static_cast<std::size_t>(-1);
  std::size_t inline_index = static_cast<std::size_t>(-1);
  std::uint32_t character_begin = 0;
  std::uint32_t character_end = 0;
};

struct ProseTokenDispositionIR {
  ProseTokenRefIR token;
  ProseTokenRoleIR role = ProseTokenRoleIR::unassigned;
  // Owning block/inline for text cells; npos otherwise.  For a token split
  // between inlines these name the first claim; `claims` carries them all.
  std::size_t block = static_cast<std::size_t>(-1);
  std::size_t inline_index = static_cast<std::size_t>(-1);
  // Source order, contiguous, covering the token's decoded word exactly.
  std::vector<ProseInlineClaimIR> claims;
  // Owning span (index into ProseTopicIR::spans) for table/figure tokens;
  // npos otherwise.
  std::size_t span = static_cast<std::size_t>(-1);
};

enum class ProseInlineKindIR {
  text,
  emphasis,
  cross_reference,
  // A `PIC<n>` selector covering the `PICTURE n` placeholder columns of a
  // prose display row: the image is placed inside the sentence, `target` is
  // the resource catalog id and `text` is the placeholder the image
  // replaces, which hosted BookServer also uses as its `alt` text.
  image,
  // A display-row boundary the block keeps instead of reflowing across.
  // Emitted only by the generated title-page projection (`CZ OFF COVER` /
  // `CZ OFF TIPAGE`), whose rows hosted BookServer serves one per line
  // inside one paragraph.  It carries no text and no source slice of its
  // own: the boundary is the framing between two rows, not a token.
  line_break,
};

// One selector claim on a visible prose label. Most labels carry one target.
// Some bibliography rows carry several distinct LNK selectors over exactly
// the same cells (one target per platform edition), and footnote selectors
// may cover a proper subset of that label. The source model retains every
// claim and its own control provenance without repeating the displayed text.
struct ProseCrossReferenceTargetIR {
  CrossReferenceTargetKindIR kind = CrossReferenceTargetKindIR::anchor;
  std::string value;
  // LNK alternative tuple, verbatim except for its angle brackets. Empty for
  // an ordinary in-book selector.
  std::vector<std::string> alternatives;
  // Selector operand and, for LNK, alternative-token provenance.
  DocumentSourceSliceIR source;
};

struct ProseInlineIR {
  ProseInlineKindIR kind = ProseInlineKindIR::text;
  std::string text;
  FontStyleIR style = FontStyleIR::unknown;
  std::string target;
  // Cross references only.  An internal `CSELECT <anchor>` is an anchor in
  // the same book; a `CSELECT ... LNK` selector addresses another book or an
  // external URL (see doc/boo-spec/markup.adoc, "LNK selector alternatives").
  CrossReferenceTargetKindIR target_kind = CrossReferenceTargetKindIR::anchor;
  // Every selector claim covering this one visible label run, in source
  // order.  Most labels carry one target.  Some bibliography rows carry
  // several distinct LNK selectors over exactly the same cells (one target
  // per platform edition), and footnote selectors may cover a proper subset
  // of that label.  The source model retains all claims without repeating
  // the displayed text; `target`/`target_kind` above mirror the first entry
  // for compatibility with consumers that have not learned alternatives.
  std::vector<ProseCrossReferenceTargetIR> targets;
  // Contiguous source token ranges, in source order.
  std::vector<DocumentSourceSliceIR> slices;
  // The revision mark the display rows of this run carry in their margin
  // (`DisplayLineIR::margin_mark`), 0 for an unrevised run.  A run never
  // straddles rows with different marks.
  char32_t revision_mark = 0;
  // Images only: the book's own description of the picture (a BUILD 1.3
  // `csartdesc <n>` .. `ceartdesc` envelope), which hosted BookServer serves
  // as the image's alternative text.  Empty when the book gave none.
  std::string description;
};

// The `CZ` dialect (doc/boo-spec/markup.adoc, "CZ layout directives") adds the
// explicit block kinds below; the flattened dialect only produces paragraphs
// and list items.
enum class ProseBlockKindIR {
  paragraph,
  thematic_break,   // a source-native row made wholly of U+2500 rule cells
  list_item,
  definition_entry,  // `CZ FLOW DT`: term inlines, then definition inlines
  heading,           // `CZ FLOW H2`..`H5` with visible text
  note,              // `CZ FLOW NT` / `NOTE`: label inlines, then content
  footnote,          // `CZ FLOW FN` between `SRFTN<id>` and `SREFTN`
  preformatted,      // `CZ OFF XMP` .. `CZ OFF EXMP`: verbatim display rows
};

struct ProseBlockIR {
  ProseBlockKindIR kind = ProseBlockKindIR::paragraph;
  // Consecutive list items (or definition entries) sharing a list ordinal
  // form one list.
  std::size_t list_ordinal = 0;
  std::size_t origin = 0;
  // List items of an ordered list (`CZ FLOW OL`); `ordinal` is the
  // explicit source number text (`1.`) when the row carries one.
  bool ordered = false;
  std::string ordinal;
  // Heading level (2..6) of a heading block.
  std::size_t heading_level = 0;
  // Footnote anchor id of a footnote block.
  std::string anchor_id;
  // The first `term_inline_count` inlines form the term (definition entry)
  // or the label (note, or an ordered list item whose head keeps the words
  // after its blanked first word, `Step 1.` -> `1.`); the remaining inlines
  // are the body.
  std::size_t term_inline_count = 0;
  // Blocks retain one global source-order index so token-ledger claims,
  // anchors and admitted spans never need a second coordinate system.  A
  // compound definition/list-item body links those global blocks into a
  // tree: `parent_block` names its owner and `body_blocks` names the owner's
  // direct children in source order.  Both sides are recorded so verification
  // can reject orphaned, duplicated or reordered ownership.
  std::size_t parent_block = static_cast<std::size_t>(-1);
  std::vector<std::size_t> body_blocks;
  // Preformatted blocks: the display rows verbatim, at the display columns
  // they occupy -- the region's own left margin is kept, as hosted
  // BookServer keeps it inside `<pre>` -- with blank rows kept; `inlines`
  // then holds one text inline per non-blank row for provenance.
  std::vector<std::string> preformatted_lines;
  // Machine-readable name of the verbatim region kind when the block is
  // preformatted for a reason other than a source `cz OFF XMP`/`SCREEN`
  // declaration: a drawn box region sets `prose-drawn-box-verbatim`.  Both
  // render the same way -- character art the compiler rasterized at build
  // time, reproduced line for line as hosted BookServer serves it inside
  // `<pre>` -- so this names the region for consumers and provenance and no
  // longer degrades the topic's render severity.
  std::string verbatim_kind;
  // Preformatted blocks: row -> index into `inlines`, or `npos` for a blank
  // row, which is a display-line break owning no token.  Parallel to
  // `preformatted_lines`.
  std::vector<std::size_t> preformatted_line_inlines;
  // Issue #81.  Set only when the block is emitted verbatim because its
  // structure could not be proven, never when verbatim is what the source
  // states: a `cz OFF XMP` example and a drawn box are preformatted *by
  // right* and stay clean.  A non-empty code makes the lowered node
  // `DocumentFidelityIR::degraded`, which is what moves the topic to
  // `typed-degraded` and puts a marker on the fence in the rendered file.
  std::string degradation_code;
  std::string degradation_detail;
  std::vector<ProseInlineIR> inlines;
  std::vector<DocumentSourceSliceIR> slices;
  // Native styled examples keep exact display rows and the ordinary inline
  // ledger. Exclusive inline ends partition `inlines` one row at a time;
  // empty rows may repeat an end. Other preformatted projections leave this
  // empty and retain their existing verbatim representation.
  std::vector<std::size_t> preformatted_line_inline_ends;
  // Exact native row extents, including line-length and padding tokens.
  // Parallel to styled rows, including rows containing only whitespace.
  std::vector<DocumentSourceSliceIR> preformatted_line_sources;
};

struct ProseAnchorIR {
  std::string id;
  DocumentSourceSliceIR source;
  // The anchor precedes blocks[position] (== blocks.size() at the end).
  std::size_t position = 0;
  // Set when the anchor opens a row inside blocks[position], a drawn box's
  // preformatted block, rather than preceding the block: the index of that
  // row among the block's preformatted lines.
  std::size_t row = static_cast<std::size_t>(-1);
  // Placed after the trailing menu rather than before it.
  bool after_menu = false;
};

struct ProseIndexTermIR {
  std::string term;
  // A structured `SI` display line: the hidden term carries decoder
  // placeholder separators around index formatting fields
  // (`SI ??3HI1?0?Physical Planning Guide`, QSYSINFO 2.1.1 record 72).  The
  // whole display line is hidden, so the fields stay opaque; `term` is the
  // line's visible words in source order.
  bool structured = false;
  std::vector<DocumentSourceSliceIR> slices;
};

enum class ProseSpanKindIR {
  table,
  figure,
  // A second `ST` line in the body: the topic is headed again (see
  // ProseRepeatedTitleIR).  It owns no token; its words carry the title role.
  title,
};

// A further `ST` line inside the topic body.  The reader heads the topic once
// per `ST` line, every time at the topic's own level and under its own
// number: SC31-8212-00 2.3.3 (DT 19950906051034) is served as `<H2> 2.3.3
// </H2>` and later `<H2> 2.3.3   Purpose</H2>`.  `title` is the line's words.
struct ProseRepeatedTitleIR {
  std::string title;
  DocumentSourceSliceIR source;
};

// A non-prose span of the body.  `index` addresses ProseTopicIR::tables or
// ProseTopicIR::figures; the span precedes blocks[position] (==
// blocks.size() at the end) and, among the anchors placed at that position,
// follows the first `anchors_before` of them in source order.
// One display row a picture-less `SRFIG` frame draws around the table span
// it encloses: its top rule and rails before the `SRTBL` line, its rails and
// bottom rule after `SRETBL` (ITPPIBOK 4.3.5.4 `SRFIGSCHED` around
// `SRTBLTBLUNIQ34`).  `text` is the row exactly as the table's own verbatim
// rows spell theirs (trailing blanks trimmed); a blank display line between
// two drawn rows is an empty row.  `source` covers the row's tokens, which
// the ledger gives to the table span.
struct ProseFrameRowIR {
  std::string text;
  DocumentSourceSliceIR source;
};

struct ProseSpanIR {
  ProseSpanKindIR kind = ProseSpanKindIR::table;
  std::size_t index = 0;
  std::size_t position = 0;
  std::size_t anchors_before = 0;
  // A table span only: the rows of the frame drawn around it, before and
  // after the table's own rows.  The lowering prints them with the table's
  // rows as one verbatim region, which is how hosted BookServer serves it.
  std::vector<ProseFrameRowIR> frame_before;
  std::vector<ProseFrameRowIR> frame_after;
};

// A CSELECT inside a table span: `<column> <length> <target>` over the
// display columns of one physical row (origin cell == column 0), with the
// tokens of its display payload.  A table cell line lowers to a cross
// reference when every one of its source cells lies in the payload and in
// the column range (SC31-711 4.0 `"LNM OS/2 Agent Application Traps" in`,
// hosted `<a href="4.1?...#HDRLMATRP">`); a partially covered line stays
// text.
struct ProseTableLinkIR {
  std::size_t span = 0;
  std::size_t column = 0;
  std::size_t length = 0;
  // Source identity and kind. An in-book `CSELECT <anchor>` is an anchor; a
  // `LNK` selector retains alternative 6 here plus the complete tuple below.
  // Resolution is consumer policy -- GG24-395 3.3.6 `TBLUNIQ12` cell
  // `IBM AIX Version 3.2 ...` was served by hosted BookServer as a link to a
  // different book, but a single-book renderer cannot invent that URL.
  std::string target;
  CrossReferenceTargetKindIR target_kind = CrossReferenceTargetKindIR::anchor;
  std::vector<std::string> target_alternatives;
  // A `PIC<n>` selector: `target` is the resource catalog id and the cell
  // line it covers is an image, not a link.  Hosted BookServer serves the
  // cell as `<a href="picture-16?mode=zoom"><img ... alt="PICTURE 16"></a>`
  // (GX27-3999-00 3.2 `NOSENV2`, DT 19950730184057), replacing exactly the
  // `PICTURE 16` placeholder words the compiler wrote into the cell.
  bool picture = false;
  // A picture the resource catalog holds no object for: hosted serves its
  // stand-in image in the cell (GX27-3990-01 C.0 `PARTS`, DT
  // 19951020145045, `<img src="/bookmgr/construc.gif" alt="PICTURE 24">`;
  // `FigureBlockIR::missing_resource`).
  bool missing_resource = false;
  std::uint32_t logical_record = 0;
  std::vector<std::size_t> payload_tokens;  // ascending
  // The tokens of the one display row the selector addresses: the first
  // payload line that draws anything, or for a selector stacked directly
  // above another one, that selector's row (ascending; empty when the row
  // opens the next record, see below).
  std::vector<std::size_t> row_tokens;
  // A selector that is the last control of its record addresses the display
  // row below it even when that row opens the next record: the leading text
  // segment of that record, which no control of its own opens, continues
  // the selector's payload.  S85G-8681-00 FRONT_1 record 19 ends with
  // `cselect 13 41 HDRFUNC7`, record 20 opens with its row, and hosted (DT
  // 19950803164615) links it.  Zero and empty when there is none.
  std::uint32_t continuation_record = 0;
  std::vector<std::size_t> continuation_tokens;  // ascending
  DocumentSourceSliceIR source;
};

struct ProseMenuItemIR {
  std::string target;
  std::string label;
  DocumentSourceSliceIR source;
};

struct ProseTopicIR {
  std::size_t record_count = 0;
  std::size_t token_count = 0;
  // The descriptions BUILD 1.3 artwork envelopes standing outside a figure
  // region give (`csartdesc <n>` .. `ceartdesc`), by the lower-cased
  // resource id of the picture each describes.  The picture is an inline
  // image of the prose (which carries its description itself) or a picture
  // region the figure family admitted on its own (a `cz OFF ARTALT` region
  // holding just the selector), whose image block the lowering describes.
  std::map<std::string, std::string> picture_descriptions;
  std::string heading_level;
  // The raw lower-cased CHDLEVEL operand this level was proven from: `h1`..
  // `h6`, or one of the front-matter forms (`cover`, `toc`, `preface`, ...)
  // the reader serves as a level-1 heading.  Empty when the topic carries no
  // CHDLEVEL, which the reader also serves at level 1.
  std::string heading_form;
  std::string title;
  DocumentSourceSliceIR title_source;
  // The topic stores no `ST` line at all.  The reader emits a heading only
  // for an `ST` line, so such a topic is served with no heading: EDCUSER
  // 8.4.2.1 record 1156 runs `CSOURCEFN EDCULOCL` straight into the row
  // `   LC_CTYPE`, and hosted BookServer (DT 19900523000000) serves the body
  // alone.  `title` is then empty and `title_source` unset.
  bool untitled = false;
  std::vector<ProseAnchorIR> anchors;
  std::vector<ProseBlockIR> blocks;
  std::vector<ProseIndexTermIR> index_terms;
  std::vector<ProseMenuItemIR> menu_items;
  // Block spans in source order, and the typed blocks they address.  The
  // block sets carry the extractors' decline lists so the block verifiers
  // can re-check them; an admitted topic has no declines other than figure
  // regions that lie inside an admitted table.
  std::vector<ProseSpanIR> spans;
  // Addressed by the `title` spans.
  std::vector<ProseRepeatedTitleIR> repeated_titles;
  std::vector<ProseTableLinkIR> table_links;
  FixedTableBlocksIR tables;
  FigureBlocksIR figures;
  std::vector<ProseTokenDispositionIR> ledger;
};

// `title` is the canonical TOC title the ST payload must agree with.  The
// book topic catalog is optional; without it any trailing menu rejects.
// `resource_ids` are the book's resource catalog ids (lower-cased) so a
// figure's `PIC<n>` selector can be proven to address a stored picture;
// without them every book-resource figure region declines and the topic
// fails closed.
std::optional<ProseTopicIR> extract_prose_topic_ir(
    const std::vector<DecodedLogicalRecordSource>& records,
    const LayoutIR& layout, const VerifiedOwnershipIR& ownership,
    const std::string& title, const BookTopicCatalogIR* book_topic_catalog,
    std::string* error = nullptr,
    const std::set<std::string>* resource_ids = nullptr);
// Checks `topic` against its source: ledger coverage and dispositions, span
// ownership, the table and figure blocks, and the inline claims.  The full
// form then extracts the topic again and requires the same IR, which proves
// that a topic built or edited elsewhere is the canonical one.
bool verify_prose_topic_ir(
    const std::vector<DecodedLogicalRecordSource>& records,
    const LayoutIR& layout, const VerifiedOwnershipIR& ownership,
    const std::string& title, const BookTopicCatalogIR* book_topic_catalog,
    const ProseTopicIR& topic, std::string* error = nullptr,
    const std::set<std::string>* resource_ids = nullptr);
// The same checks without the second extraction, for a caller that holds
// the result of `extract_prose_topic_ir` on these very arguments: there the
// comparison could only repeat the extraction, at the cost of doing all of
// it twice.
bool verify_extracted_prose_topic_ir(
    const std::vector<DecodedLogicalRecordSource>& records,
    const LayoutIR& layout, const VerifiedOwnershipIR& ownership,
    const ProseTopicIR& topic, std::string* error = nullptr,
    const std::set<std::string>* resource_ids = nullptr);
std::string format_prose_topic_ir(const ProseTopicIR& topic);
const char* prose_token_role_name(ProseTokenRoleIR role);
const char* prose_block_kind_name(ProseBlockKindIR kind);

} // namespace geist::detail
