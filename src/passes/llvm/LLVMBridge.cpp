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

#include "passes/llvm/LLVMBridge.h"

#include <iostream>
#include <mutex>

#include "llvm/Config/llvm-config.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"

#include "pass.h"
#include "wasm.h"

namespace wasm::LLVMBridge {

namespace {

void ensureWebAssemblyTargetInitialized() {
  static std::once_flag flag;
  std::call_once(flag, []() {
    LLVMInitializeWebAssemblyTargetInfo();
    LLVMInitializeWebAssemblyTarget();
    LLVMInitializeWebAssemblyTargetMC();
  });
}

} // namespace

bool optimizeFunction(Module* module,
                      Function* func,
                      const PassOptions& options) {
  ensureWebAssemblyTargetInitialized();

  llvm::LLVMContext ctx;
  llvm::Module llvmMod("byn_llvm", ctx);

  if (options.arguments.contains("llvm-dump-ir")) {
    llvm::errs() << "; [llvm-opt] LLVM " << LLVM_VERSION_STRING
                 << " initialized for function " << func->name.toString()
                 << "\n";
  }

  // Phase 0 skeleton: actual lowering/optimization/lifting arrives in Phase 1.
  (void)module;
  (void)llvmMod;
  return false;
}

} // namespace wasm::LLVMBridge
