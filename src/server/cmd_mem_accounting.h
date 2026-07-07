// Copyright 2026, DragonflyDB authors.  All rights reserved.
// See LICENSE for licensing terms.
//

#pragma once

#include <cstddef>
#include <cstdint>

namespace dfly {

class EngineShard;

// An RAII based class to find memory changes around a transaction callback pointer, and account it
// to a command family. When an instance of this class is created, it notes the current memory usage
// on the shard as baseline. When it is destroyed, it adds the delta (current at destruction -
// baseline) to the family. The family is derived from the command of the transaction. The class
// object work in scopes. So a child scope can be present when a parent scope is active (for example
// a transaction gets suspended and another starts). When a child scope exits, its delta is used to
// adjust parent baseline for correctness. The scope model only works correctly for a stack style
// hierarchy. For non-LIFO cases such as two transactions with mixed yield, incorrect deltas would
// be produced.
class CmdMemAccountScope {
 public:
  explicit CmdMemAccountScope(size_t family);

  // For actions that change memory outside a command family, like expire/evict/defrag. It records
  // the delta without attributing it to any family, and changes the baseline of the parent scope.
  static CmdMemAccountScope Unattributed();

  CmdMemAccountScope(const CmdMemAccountScope&) = delete;
  CmdMemAccountScope& operator=(const CmdMemAccountScope&) = delete;
  ~CmdMemAccountScope();

 private:
  static constexpr size_t kUnattributedFamily = -1;

  bool IsUnattributed() const {
    return family_ == kUnattributedFamily;
  }

  size_t family_;
  int64_t baseline_;
  // For aborting. Does not use global bool etc so the abort does not have to be reset for the next
  // scope.
  uint64_t generation_;
  // Detect if an unattributed scope yielded and abort the active accounting chain.
  uint64_t unattributed_fiber_epoch_;
  CmdMemAccountScope* parent_;
};

// Aborts memory accounting for the current scope and all of its parent scopes.
void AbortCommandMemoryAccounting();

}  // namespace dfly
