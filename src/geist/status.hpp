// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "geist/export.hpp"

namespace geist {

// How far a consumer can trust a book as a whole.
//
// `good`: the container is complete as far as libgeist can tell.
// `degraded`: the book opens and its text reads, but the file lacks parts a
// complete book carries; `status_reason()` says which.
// `bad`: the file cannot be read as a book. An opened `BooDocument` is never
// `bad` -- opening throws instead -- so this is the value a consumer reports
// for a file whose open failed.
enum class BookStatus {
  good,
  degraded,
  bad,
};

// "good", "degraded" or "bad".
GEIST_API const char* to_string(BookStatus status) noexcept;

} // namespace geist
