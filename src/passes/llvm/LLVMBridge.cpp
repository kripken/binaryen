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
#include "passes/llvm/LLVMState.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

namespace wasm::LLVMBridge {

bool optimizeFunction(Module* module,
                      Function* func,
                      const PassOptions& options,
                      InferredAnnotations* outAnnotations) {
  llvm::LLVMContext ctx;
  llvm::Module llvmMod("byn_llvm", ctx);
  LLVMState state(module, func, options, ctx, llvmMod);

  if (!lowerBinaryenToLLVM(state)) {
    return false;
  }
  if (!optimizeLLVMFunction(state, outAnnotations)) {
    return false;
  }
  return liftLLVMToBinaryen(state);
}

} // namespace wasm::LLVMBridge
