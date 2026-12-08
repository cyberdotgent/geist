// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

#include "geist/detail/core/internal.hpp"
#include "test_failures.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void require(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "container_prologue_synthetic: " << message << '\n';
    geist_test::record_failure();
  }
}

// A directory page as the BUILD writes it: version text at 0x10, the last
// logical page at 0x16. The rest of the page stays zero.
void write_directory(std::vector<std::uint8_t> &bytes, std::size_t page,
                     std::uint16_t last_logical_page) {
  const auto base = page * geist::boo_page_size;
  bytes[base + 0x10] = 0x40;
  bytes[base + 0x11] = 0xf1;
  bytes[base + 0x12] = 0x4b;
  bytes[base + 0x13] = 0xf2;
  bytes[base + 0x14] = 0xdc;
  bytes[base + 0x15] = 0xf0;
  bytes[base + 0x16] = static_cast<std::uint8_t>(last_logical_page >> 8);
  bytes[base + 0x17] = static_cast<std::uint8_t>(last_logical_page);
}

bool prologue_is_refused(const std::vector<std::uint8_t> &bytes) {
  try {
    (void)geist::detail::read_container_prologue(bytes, "synthetic.boo");
  } catch (const std::runtime_error &) {
    return true;
  }
  return false;
}

void headerless_books() {
  // Some books have no file-header page: the directory is page 0, and the
  // word a header would carry at 0x0000 is the directory's own zero prefix.
  {
    std::vector<std::uint8_t> bytes(3 * geist::boo_page_size);
    write_directory(bytes, 0, 3);
    bytes[0x0c] = 0x40; // A copyright field would start here; it must not
    bytes[0x0d] = 0xc3; // be decoded from the directory's own fields.
    const auto parsed =
        geist::detail::read_container_prologue(bytes, "headerless.boo");
    require(parsed.directory.page_number == 0,
            "a headerless book's directory was not taken from page 0");
    require(!parsed.file_header.present,
            "a headerless book reported a file header");
    require(parsed.file_header.copyright_text.empty(),
            "directory bytes were decoded as header copyright text");
    require(!parsed.file_header.unknown_0102.has_value(),
            "directory bytes were read as the header's 0x0102 stamp");
    require(parsed.directory.version_text == " 1.2",
            "a headerless book's directory fields were not read");
    require(parsed.directory.last_page_number == 3,
            "a headerless book's last logical page was not read");
    require(parsed.status == geist::BookStatus::degraded,
            "a headerless book was not reported as degraded");
    require(!parsed.status_reason.empty(),
            "a degraded book carries no reason");
  }
  {
    // The ordinary layout still reports its header as present.
    std::vector<std::uint8_t> bytes(3 * geist::boo_page_size);
    bytes[1] = 1;
    write_directory(bytes, 1, 2);
    const auto parsed =
        geist::detail::read_container_prologue(bytes, "header.boo");
    require(parsed.file_header.present, "a file header was not reported");
    require(parsed.status == geist::BookStatus::good &&
                parsed.status_reason.empty(),
            "a book with a file header was not reported as good");
    require(parsed.directory.page_number == 1, "directory page changed");
  }
  // An interrupted copy is still refused: page 0 is all zero, so it is
  // neither a header nor a directory.
  require(prologue_is_refused(
              std::vector<std::uint8_t>(3 * geist::boo_page_size)),
          "an all-zero page 0 was accepted");
  {
    // A page-0 directory whose last page lies past the end of the file is
    // not a directory this file can hold.
    std::vector<std::uint8_t> bytes(3 * geist::boo_page_size);
    write_directory(bytes, 0, 4);
    require(prologue_is_refused(bytes),
            "a page-0 directory reaching past the file was accepted");
  }
}
} // namespace

int main() {
  headerless_books();
  // These are directory-field tests, not examples of working older/newer
  // books. In particular, no version-1.3 dictionary is constructed here.
  for (const unsigned page : {1u, 2u}) {
    for (const std::uint8_t variant : {0xf0, 0xf1, 0xf2, 0xf3, 0xf9}) {
      for (const std::uint16_t parameter : {0u, 0x015fu, 0x01f4u, 0x1234u}) {
        std::vector<std::uint8_t> bytes((page + 1) * geist::boo_page_size);
        bytes[1] = static_cast<std::uint8_t>(page);
        const auto base = page * geist::boo_page_size;
        bytes[base + 0x10] = 0x40;
        bytes[base + 0x11] = 0xf1;
        bytes[base + 0x12] = 0x4b;
        bytes[base + 0x13] = variant;
        bytes[base + 0x14] = 0xd0;
        bytes[base + 0x15] = 0xe8; // Preserve the field, not a hard-coded F0.
        bytes[base + 0x17] = 1;    // One logical page: the directory itself.
        bytes[base + 0x4c] = static_cast<std::uint8_t>(parameter >> 8);
        bytes[base + 0x4d] = static_cast<std::uint8_t>(parameter);
        const auto parsed =
            geist::detail::read_container_prologue(bytes, "synthetic.boo");
        require(parsed.directory.version_variant == variant,
                "version variant was changed or rejected");
        require(parsed.directory.version_text ==
                    " 1." + std::to_string(variant - 0xf0),
                "version text was not preserved");
        require(parsed.directory.token_threshold == 0xd0,
                "token threshold changed");
        require(parsed.directory.extended_token_prefix == 0xe8,
                "extended-token prefix was not read at directory offset 0x15");
        require(
            parsed.directory.dictionary_text_parameter == parameter,
            "dictionary text parameter was not preserved as a big-endian word");
      }
    }
  }
}
