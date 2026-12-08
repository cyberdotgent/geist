// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

// A tentative prose claim is undone through a ledger checkpoint, which
// journals only the entries it hands out. It replaced a copy of the whole
// ledger per attempt, which made a topic of thousands of message blocks
// quadratic: SA22-7807-08's "Shell and Utilities Messages" took 37 s.

#include "geist/detail/core/internal.hpp"
#include "geist/detail/ir/prose/prose_topic_internal.hpp"
#include "test_failures.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace {
using namespace geist::detail;
using namespace geist::detail::prose_internal;

void check(bool ok, const std::string &message) {
  if (!ok) {
    std::cerr << "prose_ledger_checkpoint_synthetic: " << message << '\n';
    geist_test::record_failure();
  }
}

std::vector<DecodedLogicalRecordSource> records() {
  std::vector<DecodedLogicalRecordSource> result(2);
  result[0].logical_record = 10;
  result[0].ir.tokens.resize(3);
  result[1].logical_record = 11;
  result[1].ir.tokens.resize(2);
  return result;
}

bool unassigned(const Ledger &ledger, std::size_t entry) {
  return ledger.entries[entry].role == ProseTokenRoleIR::unassigned;
}
} // namespace

int main() {
  const auto sources = records();
  {
    // A rolled-back attempt leaves every entry as it was, including a token
    // it touched twice and one in another record.
    Ledger ledger(sources);
    LedgerCheckpoint checkpoint(ledger);
    ledger.at(0, 1).role = ProseTokenRoleIR::text;
    ledger.at(0, 1).claims.push_back({1, 2, 0, 3});
    ledger.at(0, 1).block = 1;
    ledger.at(1, 0).span = 4;
    checkpoint.rollback();
    check(ledger.journal != nullptr, "rollback closed the checkpoint");
    check(unassigned(ledger, 1) && ledger.entries[1].claims.empty() &&
              ledger.entries[1].block == static_cast<std::size_t>(-1),
          "a rolled-back token kept its claim");
    check(ledger.entries[3].span == static_cast<std::size_t>(-1),
          "a rolled-back token in another record kept its span");
  }
  {
    // A kept attempt stands once its checkpoint closes.
    Ledger ledger(sources);
    {
      LedgerCheckpoint checkpoint(ledger);
      ledger.at(1, 1).role = ProseTokenRoleIR::text;
    }
    check(ledger.journal == nullptr, "a closed checkpoint left a journal");
    check(ledger.entries[4].role == ProseTokenRoleIR::text,
          "a kept claim was undone");
  }
  {
    // An enclosing attempt can still undo what an inner one kept.
    Ledger ledger(sources);
    LedgerCheckpoint outer(ledger);
    ledger.at(0, 0).role = ProseTokenRoleIR::text;
    {
      LedgerCheckpoint inner(ledger);
      ledger.at(0, 2).role = ProseTokenRoleIR::text;
    }
    check(ledger.journal != nullptr,
          "an inner checkpoint did not restore the outer journal");
    outer.rollback();
    check(ledger.entries[0].role == ProseTokenRoleIR::unassigned &&
              ledger.entries[2].role == ProseTokenRoleIR::unassigned,
          "an enclosing rollback missed a claim an inner attempt kept");
  }
  return 0;
}
