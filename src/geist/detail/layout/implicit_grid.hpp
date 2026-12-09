// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "geist/detail/core/internal.hpp"
#include "geist/detail/container/source_rows.hpp"

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace geist::detail {

struct ImplicitGridHeaderSpan {
  std::size_t offset = 0;
  std::size_t length = 0;
};

struct ImplicitGridRow {
  std::string key;
  std::string value;
  bool continuation = false;
};

struct ImplicitGrid {
  std::size_t key_origin = 0;
  std::size_t value_origin = 0;
  bool owns_source_tail = false;
  std::vector<ImplicitGridRow> physical_rows;
  std::vector<std::vector<std::string>> semantic_rows;
};

// Extract a source-owned two-column form that has no drawn box. Activation
// requires both a plural CFONT header geometry and repeated encoded row
// controls; visible spacing alone is deliberately insufficient.
std::optional<ImplicitGrid> extract_implicit_grid(
    const std::vector<DecodedLogicalRecordSource>& records,
    const std::vector<ImplicitGridHeaderSpan>& header_spans);

// Answers `extract_implicit_grid(records, header).has_value()` for many
// header candidates over the same records.  The row-control signature is a
// property of the records alone, so it is scanned once, and the verdict for
// each distinct key/value column pair is remembered: a topic with thousands
// of plural CFONT headings otherwise rescans every token for each of them.
// The records must outlive the scanner and stay unchanged.
class ImplicitGridScanner {
public:
  explicit ImplicitGridScanner(
      const std::vector<DecodedLogicalRecordSource>& records);
  bool matches(const std::vector<ImplicitGridHeaderSpan>& header_spans);

private:
  const std::vector<DecodedLogicalRecordSource>* records_;
  bool signature_scanned_ = false;
  int signature_ = -1;  // -1 when the topic repeats no row signature
  std::map<std::pair<std::size_t, std::size_t>, bool> verdicts_;
};

} // namespace geist::detail
