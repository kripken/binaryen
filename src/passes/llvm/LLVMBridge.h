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

// Attempts to optimize |func| in |module| using LLVM 22.
// Returns true if |func| was modified, or false if the function was skipped,
// unchanged by LLVM, or bailed out safely.
// If |outAnnotations| is non-null, populates any function annotations inferred
// from the lowered/optimized LLVM IR (even if the function body was unchanged).
bool optimizeFunction(Module* module,
                      Function* func,
                      const PassOptions& options,
                      InferredAnnotations* outAnnotations = nullptr);

} // namespace LLVMBridge

} // namespace wasm

#endif // wasm_passes_llvm_bridge_h
