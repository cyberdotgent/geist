// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

#include "geist/detail/lowering/topic_document_lowering.hpp"

#include "geist/detail/container/topic_catalogue_framing.hpp"
#include "geist/detail/ir/book_topic_catalog_ir.hpp"
#include "geist/detail/lowering/comment_delivery_document_lowering.hpp"
#include "geist/detail/ir/comment_delivery_ir.hpp"
#include "geist/detail/lowering/fixed_prose_document_lowering.hpp"
#include "geist/detail/ir/fixed_prose_topic_ir.hpp"
#include "geist/detail/lowering/generated_list_document_lowering.hpp"
#include "geist/detail/ir/generated_list_topic_ir.hpp"
#include "geist/detail/lowering/generated_toc_index_document_lowering.hpp"
#include "geist/detail/ir/generated_toc_index_ir.hpp"
#include "geist/detail/ir/glossary_catalog_ir.hpp"
#include "geist/detail/lowering/glossary_document_lowering.hpp"
#include "geist/detail/core/internal.hpp"
#include "geist/detail/layout/display_lines.hpp"
#include "geist/detail/layout/layout_ir.hpp"
#include "geist/detail/lowering/menu_document_lowering.hpp"
#include "geist/detail/ir/menu_ir.hpp"
#include "geist/detail/ir/menu_topic_ir.hpp"
#include "geist/detail/lowering/message_document_lowering.hpp"
#include "geist/detail/ir/message_topic_ir.hpp"
#include "geist/detail/layout/ownership_ir.hpp"
#include "geist/detail/lowering/prose_topic_document_lowering.hpp"
#include "geist/detail/lowering/revision_mark_lowering.hpp"
#include "geist/detail/ir/prose/prose_topic_ir.hpp"
#include "geist/detail/lowering/publication_document_lowering.hpp"
#include "geist/detail/ir/publication_ir.hpp"
#include "geist/detail/ir/selector_ir.hpp"
#include "geist/detail/lowering/trap_catalog_document_lowering.hpp"
#include "geist/detail/ir/trap_catalog_ir.hpp"

#include <algorithm>
#include <utility>

namespace geist::detail {
namespace {

void reject(std::string *error, std::string message) {
  if (error != nullptr)
    *error = std::move(message);
}

void prepend_topic_id_to_heading(
    DocumentIR &document,
    const std::vector<DecodedLogicalRecordSource> &sources) {
  if (document.blocks.empty())
    return;
  const auto heading_block = std::find_if(
      document.blocks.begin(), document.blocks.end(), [](auto &block) {
        return std::holds_alternative<HeadingBlockIR>(block.node);
      });
  if (heading_block == document.blocks.end())
    return;
  auto &heading = std::get<HeadingBlockIR>(heading_block->node);
  // The `ST` revision column heads the topic with its mark, number or not
  // (logical-controls.adoc, the title line).
  heading.revision_mark = topic_title_revision_mark(sources);
  if (document.topic.id.empty())
    return;

  // A family that carries no title of its own already put the identity in
  // the heading (an `ST` control with an empty payload: hosted BookServer
  // serves `<H3> 8.1.1.1 </H3>`), so the prefix is not repeated and no
  // trailing separator is written.
  if (!heading.content.empty() &&
      heading.content.front().origin.detail == "public topic identity prefix")
    return;

  // A title that spells the topic id, ignoring case, is served without the
  // id: hosted BookServer heads `NOTICES` topics titled `Notices` as
  // `<h1>    Notices</h1>` in every one of 18 sampled books (GC23-0469-02 DT
  // 19930208105051, SG24-4424-01, SC41-8106-02, ...), and `FIGURES`/`TABLES`
  // the same way (ESE4MSTR, SC31-7563-02).  Only a heading made of plain text
  // is compared; one with any styled or linked run keeps its number.
  {
    std::string title;
    bool plain = true;
    for (const auto &item : heading.content) {
      const auto *text = std::get_if<TextInlineIR>(&item.node);
      if (text == nullptr) {
        plain = false;
        break;
      }
      title += text->text;
    }
    if (plain &&
        ascii_equals_case_insensitive(trim_ascii(title), document.topic.id))
      return;
  }

  InlineIR identity;
  identity.node = TextInlineIR{document.topic.id + " "};
  identity.origin.derivation = DocumentDerivationIR::synthesized;
  identity.origin.detail = "public topic identity prefix";
  heading.content.insert(heading.content.begin(), std::move(identity));
}

bool generated_list_source_candidate(
    const std::vector<DecodedLogicalRecordSource> &sources) {
  bool heading = false;
  bool title = false;
  for (const auto &record : sources) {
    const auto text = token_words_to_ascii(record.assembled.words);
    for (const auto &segment : record.control_segments) {
      if (segment.kind == BookControlKind::heading_level) {
        const auto operand = ascii_lower(trim_ascii(text.substr(
            segment.operand_range.begin,
            segment.operand_range.end - segment.operand_range.begin)));
        heading = heading || operand == ":figlist" || operand == ":tlist";
      } else if (segment.kind == BookControlKind::title) {
        title = true;
      }
    }
  }
  // No selector is required: a list with no entries has none, only its
  // `cz OFF FIGLIST` directive pair, and the family itself decides whether
  // that envelope is complete.
  return heading && title;
}

// True when the token's decoded word run, ignoring a spacing-control prefix
// word and ASCII case, spells `expected`.
bool token_spells(const LogicalTokenIR &token, const char *expected) {
  auto word = static_cast<std::size_t>(token.has_spacing_control);
  for (const char *at = expected; *at != '\0'; ++at, ++word) {
    if (word >= token.decoded_words.size())
      return false;
    const auto value = token.decoded_words[word];
    if (value > 0x7F ||
        std::tolower(static_cast<unsigned char>(value)) !=
            static_cast<unsigned char>(*at))
      return false;
  }
  return word == token.decoded_words.size();
}

// A generated navigation topic states its kind in its own `CHDLEVEL`.  The
// candidate test reads that pair of tokens and nothing else, so no other
// topic pays for the family.
bool generated_navigation_source_candidate(
    const std::vector<DecodedLogicalRecordSource> &sources) {
  for (const auto &record : sources) {
    const auto &tokens = record.ir.tokens;
    for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
      if (!token_spells(tokens[index], "chdlevel"))
        continue;
      return token_spells(tokens[index + 1], ":toc") ||
             token_spells(tokens[index + 1], ":index");
    }
  }
  return false;
}

std::size_t message_start_count(
    const std::vector<DecodedLogicalRecordSource> &sources) {
  auto message_starts = std::size_t{};
  for (const auto &record : sources)
    message_starts += static_cast<std::size_t>(
        std::count_if(record.control_segments.begin(),
                      record.control_segments.end(), [](const auto &segment) {
                        return segment.kind == BookControlKind::message_start;
                      }));
  return message_starts;
}

bool message_source_candidate(
    const std::vector<DecodedLogicalRecordSource> &sources) {
  return message_start_count(sources) > 1;
}

// A single SRMSG can still be a one-entry section-label catalogue: SC34-425
// 2.4.29 holds the one return code `64` of its translator (record 1633 lines
// 47-48, `SRMSG 64` and `cfont 8 2 2`), with the same labels as its
// siblings, and hosted DT 19921112160049 serves it as they are served. Only the trap
// family is offered such a topic; the Meaning/Action catalogue keeps its
// two-SRMSG guard.
bool single_message_source_candidate(
    const std::vector<DecodedLogicalRecordSource> &sources) {
  return message_start_count(sources) == 1;
}

// A contents label is presentation evidence, not the topic's ST heading.
// Select header corroboration only for the exact source range and identity
// represented by this catalogue entry. Otherwise retain the caller's title
// and the ordinary fail-closed source comparison.
const std::string &prose_header_title(
    const TopicIdentityIR &topic,
    const std::vector<DecodedLogicalRecordSource> &sources,
    const BookTopicCatalogIR *catalog) {
  if (catalog == nullptr || sources.empty()) return topic.title;
  const auto *entry = find_book_topic_catalog_entry(*catalog, topic.id);
  if (entry == nullptr || !entry->topic_header) return topic.title;
  const auto &header = *entry->topic_header;
  if (header.start_logical_record != topic.start_logical_record ||
      header.end_logical_record != topic.end_logical_record ||
      header.topic_number != topic.topic_number ||
      header.heading_level != topic.heading_level ||
      sources.front().logical_record != header.start_logical_record ||
      sources.back().logical_record + 1 != header.end_logical_record)
    return topic.title;
  for (std::size_t index = 1; index < sources.size(); ++index)
    if (sources[index].logical_record != sources[index - 1].logical_record + 1)
      return topic.title;
  if (!is_topic_header_record(sources.front()) ||
      !ascii_equals_case_insensitive(
          extract_topic_header_id(
              token_words_to_ascii(sources.front().assembled.words)),
          topic.id))
    return topic.title;
  // Do not let an unrelated caller-supplied title be laundered through a
  // valid header. The public identity must be one of this topic's retained
  // projections; the header and TOC strings themselves need not be equal.
  if (topic.title != header.title &&
      std::none_of(entry->toc_entries.begin(), entry->toc_entries.end(),
                   [&](const auto &toc) { return toc.title == topic.title; }))
    return topic.title;
  return header.title;
}

} // namespace

std::optional<DocumentIR> try_lower_topic_to_document_ir(
    TopicIdentityIR topic,
    const std::vector<DecodedLogicalRecordSource> &sources,
    const BookTopicCatalogIR *book_topic_catalog,
    std::string *typed_rejection, TypedLoweringTraceIR *trace,
    const std::set<std::string> *resource_ids,
    const GeneratedContentsGrammarIR *contents_grammar) {
  if (typed_rejection != nullptr)
    typed_rejection->clear();
  if (trace != nullptr)
    *trace = TypedLoweringTraceIR{};
  if (sources.empty())
    return std::nullopt;
  // Recognizer diagnostics are collected only when a trace is requested; the
  // production route passes no error sinks, exactly as before.
  std::string declined;
  std::string *const declined_sink = trace != nullptr ? &declined : nullptr;
  const auto note_declined = [&](const char *family, bool matched) {
    if (trace == nullptr || matched) {
      declined.clear();
      return;
    }
    trace->declined.push_back(std::string(family) + ": " +
                              (declined.empty() ? "declined" : declined));
    declined.clear();
  };

  const auto layout = extract_layout_ir(sources);
  std::string error;
  if (!verify_layout_ir(sources, layout, &error)) {
    reject(typed_rejection, "topic layout rejected: " + error);
    return std::nullopt;
  }
  // Built and verified exactly once for the topic. Every family below is
  // offered the verified handle, so none of them can be handed an unverified
  // ledger and none of them re-derives one.
  const auto verified = build_verified_ownership_ir(sources, layout, &error);
  if (!verified) {
    reject(typed_rejection, "topic ownership rejected: " + error);
    return std::nullopt;
  }
  const auto& ownership = *verified;

  const auto delivery =
      extract_comment_delivery_ir(sources, layout, ownership, declined_sink);
  note_declined("comment delivery", delivery.has_value());
  const auto publications =
      extract_publication_catalog_ir(sources, layout, ownership);
  note_declined("publication catalog", publications.has_value());
  const auto fixed_prose =
      extract_fixed_prose_topic_ir(sources, layout, ownership, declined_sink);
  note_declined("fixed prose", fixed_prose.has_value());
  const auto glossary =
      extract_glossary_catalog_ir(sources, layout, ownership, declined_sink);
  note_declined("glossary", glossary.has_value());
  std::optional<MessageTopicIR> message;
  std::optional<TrapCatalogIR> trap_catalog;
  if (message_source_candidate(sources)) {
    message =
        extract_message_topic_ir(sources, layout, ownership, declined_sink);
    note_declined("message catalog", message.has_value());
    // Both SRMSG families share the source envelope; the Meaning/Action
    // catalog is the more specific recognizer, so the section-label catalog
    // is offered only where it declines.
    if (!message) {
      trap_catalog = extract_trap_catalog_ir(sources, layout, ownership,
                                             topic.title, declined_sink);
      note_declined("trap catalog", trap_catalog.has_value());
    }
  } else if (single_message_source_candidate(sources)) {
    trap_catalog = extract_trap_catalog_ir(sources, layout, ownership,
                                           topic.title, declined_sink);
    note_declined("trap catalog", trap_catalog.has_value());
  }
  std::optional<GeneratedListTopicIR> generated_list;
  std::optional<SelectorCatalogIR> generated_selectors;
  if (generated_list_source_candidate(sources)) {
    // A list with no entries has no selector at all; the family receives an
    // empty catalog and decides from the envelope alone.
    const auto has_selector = std::any_of(
        sources.begin(), sources.end(), [](const auto &record) {
          return std::any_of(record.control_segments.begin(),
                             record.control_segments.end(),
                             [](const auto &segment) {
                               return segment.kind == BookControlKind::select;
                             });
        });
    if (has_selector) {
      generated_selectors = extract_selector_catalog_ir(sources, declined_sink);
      note_declined("generated list selectors", generated_selectors.has_value());
    } else {
      generated_selectors.emplace();
    }
    if (generated_selectors) {
      generated_list = extract_generated_list_topic_ir(
          sources, *generated_selectors, layout, ownership, declined_sink);
      note_declined("generated list", generated_list.has_value());
    }
  }
  std::optional<GeneratedTocIndexTopicIR> navigation;
  if (generated_navigation_source_candidate(sources)) {
    navigation = extract_generated_toc_index_topic_ir(
        sources, book_topic_catalog, declined_sink, contents_grammar);
    note_declined("generated navigation", navigation.has_value());
  }
  std::optional<MenuTopicIR> menu;
  std::optional<MenuTargetValidationIR> menu_validation;
  if (book_topic_catalog != nullptr) {
    const auto raw_menu = extract_source_menu_ir(sources, declined_sink);
    note_declined("menu source", raw_menu.has_value());
    if (raw_menu) {
      menu_validation = validate_source_menu_targets(
          *raw_menu, *book_topic_catalog, declined_sink);
      note_declined("menu targets", menu_validation.has_value());
      if (menu_validation) {
        menu = extract_menu_topic_ir(sources, *menu_validation, layout,
                                     ownership, declined_sink);
        note_declined("menu", menu.has_value());
      }
    }
  }
  const auto family_count = static_cast<unsigned>(delivery.has_value()) +
                            static_cast<unsigned>(publications.has_value()) +
                            static_cast<unsigned>(fixed_prose.has_value()) +
                            static_cast<unsigned>(glossary.has_value()) +
                            static_cast<unsigned>(message.has_value()) +
                            static_cast<unsigned>(trap_catalog.has_value()) +
                            static_cast<unsigned>(generated_list.has_value()) +
                            static_cast<unsigned>(navigation.has_value()) +
                            static_cast<unsigned>(menu.has_value());
  if (family_count == 0) {
    // Ordinary prose is offered last: only a topic every specific family
    // declined can be admitted here, so the family count stays at one.
    const auto &header_title =
        prose_header_title(topic, sources, book_topic_catalog);
    auto prose = extract_prose_topic_ir(sources, layout, ownership, header_title,
                                        book_topic_catalog, &error,
                                        resource_ids);
    if (!prose) {
      if (trace != nullptr)
        trace->declined.push_back("prose: " + error);
      reject(typed_rejection, "prose topic rejected: " + error);
      return std::nullopt;
    }
    if (trace != nullptr)
      trace->family = "prose";
    // `prose` was extracted from these same arguments just above, so the
    // canonical re-extraction would only repeat that work; the structural
    // checks against the source still run.
    if (!verify_extracted_prose_topic_ir(sources, layout, ownership, *prose,
                                         &error, resource_ids)) {
      reject(typed_rejection, "prose semantics rejected: " + error);
      return std::nullopt;
    }
    auto document = lower_prose_topic_to_document_ir(topic, *prose, &error);
    if (!document ||
        !verify_prose_topic_document_ir(*prose, *document, &error)) {
      reject(typed_rejection, "prose document rejected: " + error);
      return std::nullopt;
    }
    // Prose carries its body rows' marks itself; its figure and table
    // captions are lowered by the shared figure/table lowering, which does
    // not.
    carry_caption_revision_marks(*document, sources);
    prepend_topic_id_to_heading(*document, sources);
    if (!verify_document_ir(*document, &error)) {
      reject(typed_rejection, "prose identity policy rejected: " + error);
      return std::nullopt;
    }
    return document;
  }
  if (family_count != 1) {
    reject(typed_rejection,
           "topic source ambiguously matches multiple typed families");
    return std::nullopt;
  }

  std::optional<DocumentIR> document;
  std::string family;
  // `family` is assigned once below; publish it to the trace on every exit so
  // a verification rejection still names the family that claimed the topic.
  struct FamilyPublisher {
    const std::string &family;
    TypedLoweringTraceIR *trace;
    ~FamilyPublisher() {
      if (trace != nullptr)
        trace->family = family;
    }
  } family_publisher{family, trace};
  if (delivery) {
    family = "comment delivery";
    if (!verify_comment_delivery_ir(sources, layout, ownership, *delivery,
                                    &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    document = lower_comment_delivery_to_document_ir(topic, *delivery, &error);
    if (!document ||
        !verify_comment_delivery_document_ir(*delivery, *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else if (publications) {
    family = "publication catalog";
    if (!verify_publication_catalog_ir(sources, layout, ownership,
                                       *publications, &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    // The verified source model is authoritative. TopicData's compatibility
    // metadata field may include packed controls after CHDLEVEL when the
    // source uses spaced separators.
    topic.heading_level = publications->heading_level;
    document =
        lower_publication_catalog_to_document_ir(topic, *publications, &error);
    if (!document || !verify_publication_catalog_document_ir(
                         *publications, *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else if (fixed_prose) {
    family = "fixed prose";
    if (!verify_fixed_prose_topic_ir(sources, layout, ownership, *fixed_prose,
                                     &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    document =
        lower_fixed_prose_topic_to_document_ir(topic, *fixed_prose, &error);
    if (!document || !verify_fixed_prose_topic_document_ir(*fixed_prose,
                                                           *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else if (glossary) {
    family = "glossary";
    if (!verify_glossary_catalog_ir(sources, layout, ownership, *glossary,
                                    &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    topic.heading_level = glossary->heading_level;
    document = lower_glossary_catalog_to_document_ir(topic, *glossary, &error);
    if (!document ||
        !verify_glossary_catalog_document_ir(*glossary, *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else if (message) {
    family = "message catalog";
    if (!verify_message_topic_ir(sources, layout, ownership, *message,
                                 &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    topic.heading_level = message->metadata.heading_level;
    const auto blocks = extract_message_section_blocks_ir(layout, ownership,
                                                          message->catalog);
    if (!verify_message_section_blocks_ir(layout, ownership, message->catalog,
                                          blocks, &error)) {
      reject(typed_rejection, family + " structured blocks rejected: " + error);
      return std::nullopt;
    }
    document =
        lower_message_topic_to_document_ir(topic, *message, blocks, &error);
    if (!document || !verify_message_topic_document_ir(*message, blocks,
                                                       *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else if (trap_catalog) {
    family = "trap catalog";
    if (!verify_trap_catalog_ir(sources, layout, ownership, *trap_catalog,
                                &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    topic.heading_level = trap_catalog->heading_level;
    document =
        lower_trap_catalog_to_document_ir(topic, *trap_catalog, &error);
    if (!document ||
        !verify_trap_catalog_document_ir(*trap_catalog, *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else if (generated_list) {
    family = "generated list";
    if (!generated_selectors ||
        !verify_generated_list_topic_ir(sources, *generated_selectors, layout,
                                        ownership, *generated_list, &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    document = lower_generated_list_topic_to_document_ir(topic, *generated_list,
                                                         &error);
    if (!document || !verify_generated_list_topic_document_ir(
                         *generated_list, *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else if (navigation) {
    family = "generated navigation";
    if (!verify_generated_toc_index_topic_ir(sources, book_topic_catalog,
                                             *navigation, &error,
                                             contents_grammar)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    topic.heading_level = navigation->heading_level;
    document = lower_generated_toc_index_topic_to_document_ir(
        topic, *navigation, &error);
    if (!document || !verify_generated_toc_index_topic_document_ir(
                         *navigation, *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  } else {
    family = "menu";
    if (!verify_menu_topic_ir(sources, *menu_validation, layout, ownership,
                              *menu, &error)) {
      reject(typed_rejection, family + " semantics rejected: " + error);
      return std::nullopt;
    }
    document = lower_menu_topic_to_document_ir(topic, *menu, &error);
    if (!document || !verify_menu_topic_document_ir(*menu, *document, &error)) {
      reject(typed_rejection, family + " document rejected: " + error);
      return std::nullopt;
    }
  }

  // Revised body rows print their mark in the margin whatever the family
  // (markup.adoc, "Revision marks as stored").  The generated list carries
  // its own; the generated table of contents and index draw no body rows.
  if (!generated_list && !navigation)
    carry_row_revision_marks(*document, sources);
  prepend_topic_id_to_heading(*document, sources);
  if (!verify_document_ir(*document, &error)) {
    reject(typed_rejection, family + " identity policy rejected: " + error);
    return std::nullopt;
  }
  return document;
}

} // namespace geist::detail
