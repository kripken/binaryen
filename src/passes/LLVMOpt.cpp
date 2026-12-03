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
// Optimize functions by lowering Binaryen IR to LLVM 22 IR, running LLVM's
// middle-end optimization pipeline, and lifting back to Binaryen IR.
//

#include "ir/cost.h"
#include "ir/manipulation.h"
#include "pass.h"
#include "passes/llvm/LLVMBridge.h"
#include "wasm.h"

namespace wasm {

namespace {

struct LLVMOpt : public Pass {
  bool isFunctionParallel() override { return true; }

  bool invalidatesDWARF() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<LLVMOpt>();
  }

  void runOnFunction(Module* module, Function* func) override {
#ifndef BUILD_LLVM_OPT
    Fatal() << "--llvm pass requires building Binaryen with "
               "-DBUILD_LLVM_OPT=ON";
#else
    if (func->imported()) {
      return;
    }

    const auto& options = getPassOptions();
    bool sizeGuard = options.arguments.contains("llvm-size-guard");
    bool noCleanup = options.arguments.contains("llvm-no-cleanup");

    Expression* savedBody = nullptr;
    std::vector<Type> savedVars;
    Index savedCost = 0;
    if (sizeGuard) {
      savedBody = ExpressionManipulator::copy(func->body, *module);
      savedVars = func->vars;
      savedCost = CostAnalyzer(func->body).cost;
    }

    if (!LLVMBridge::optimizeFunction(module, func, options)) {
      return;
    }

    if (!noCleanup) {
      PassRunner cleanupRunner(module, options);
      cleanupRunner.setIsNested(true);
      cleanupRunner.add("remove-unused-brs");
      cleanupRunner.add("merge-blocks");
      if (module->features.hasGC()) {
        // Restore non-nullable local types once Relooper's extra blocks are
        // merged, before optimize-instructions/simplify-locals so redundant
        // ref.as_non_null wrappers inserted by handleNonDefaultableLocals are
        // stripped cleanly.
        cleanupRunner.add("local-subtyping");
        cleanupRunner.add("optimize-casts");
      }
      cleanupRunner.add("optimize-instructions");
      cleanupRunner.add("simplify-locals");
      cleanupRunner.add("coalesce-locals");
      cleanupRunner.add("reorder-locals");
      cleanupRunner.add("vacuum");
      cleanupRunner.add("optimize-instructions");
      cleanupRunner.add("remove-unused-names");
      cleanupRunner.add("dce");
      if (module->features.hasGC()) {
        cleanupRunner.add("local-subtyping");
        cleanupRunner.add("optimize-casts");
        cleanupRunner.add("optimize-instructions");
      }
      cleanupRunner.runOnFunction(func);
    }

    if (sizeGuard) {
      Index newCost = CostAnalyzer(func->body).cost;
      if (newCost > savedCost) {
        func->body = savedBody;
        func->vars = std::move(savedVars);
      }
    }
#endif
  }
};

} // namespace

Pass* createLLVMOptPass() { return new LLVMOpt(); }

} // namespace wasm
