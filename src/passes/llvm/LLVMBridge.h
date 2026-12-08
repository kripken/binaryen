/*
 * Copyright 2026 WebAssembly Community Group participants
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

//
// LLVM-header-free bridge between Binaryen's --llvm pass and the isolated
// binaryen_llvm library (built against LLVM 22).
//

#ifndef wasm_passes_llvm_bridge_h
#define wasm_passes_llvm_bridge_h

#include <unordered_set>

#include "support/name.h"

namespace wasm {

class Module;
class Function;
struct PassOptions;

namespace LLVMBridge {

// Function-level annotations inferred from LLVM IR analysis.
struct InferredAnnotations {
  bool removableIfUnused = false;
  bool idempotent = false;
};

// Module-wide transitive call properties computed once before parallel
// function optimization to supplement Binaryen's EffectAnalyzer.
struct ModuleCallInfo {
  // Functions that may directly or transitively allocate fresh GC/host/
  // continuation objects or perform indirect/imported calls.
  std::unordered_set<Name> mayAllocate;
  // Functions that may directly or transitively execute call_indirect
  // (reading mutable table state not tracked by EffectAnalyzer).
  std::unordered_set<Name> mayCallIndirect;
  // True if any defined function in the module contains a call_indirect.
  bool anyCallIndirect = false;
  // Functions that may directly or transitively read passive data/elem
  // segments (e.g. array.new_data/array.new_elem, which observe data.drop /
  // elem.drop).
  std::unordered_set<Name> mayReadPassiveSegment;
  // True if any defined function in the module reads a passive segment.
  bool anyReadPassiveSegment = false;
  // Functions that may directly or transitively execute a tail call
  // (return_call / return_call_indirect / return_call_ref). With tail calls,
  // recursive cycles can diverge without stack-overflow trapping.
  std::unordered_set<Name> mayReturnCall;
  // True if any defined function in the module executes a tail call.
  bool anyReturnCall = false;
  // Functions that may directly or transitively access a shared GC array via
  // opcodes whose sharedness EffectAnalyzer does not track (array.store,
  // string.new_*_array, string.encode_*).
  std::unordered_set<Name> mayAccessSharedArray;
  // True if any defined function in the module performs such a shared array
  // access.
  bool anyAccessSharedArray = false;
  // Functions that may directly or transitively execute `pause` (which
  // EffectAnalyzer models via branchesOut rather than synchronization/writes).
  std::unordered_set<Name> mayPause;
  // True if any defined function in the module executes `pause`.
  bool anyPause = false;
};

// Attempts to optimize |func| in |module| using LLVM 22.
// Returns true if |func| was modified, or false if the function was skipped,
// unchanged by LLVM, or bailed out safely.
// If |outAnnotations| is non-null, populates any function annotations inferred
// from the lowered/optimized LLVM IR (even if the function body was unchanged).
// If |callInfo| is non-null, provides precomputed module-wide call properties;
// when null, callers are treated conservatively.
bool optimizeFunction(Module* module,
                      Function* func,
                      const PassOptions& options,
                      InferredAnnotations* outAnnotations = nullptr,
                      const ModuleCallInfo* callInfo = nullptr);

} // namespace LLVMBridge

} // namespace wasm

#endif // wasm_passes_llvm_bridge_h
