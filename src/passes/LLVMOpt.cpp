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
// This also annotates functions with @binaryen.removable.if.unused and
// @binaryen.idempotent, where LLVM reasons that doing so is valid. Those
// should be cleaned up with --strip-toolchain-annotations if you do not
// want those in the final binary.
//

#include <unordered_map>

#include "ir/cost.h"
#include "ir/manipulation.h"
#include "pass.h"
#include "passes/llvm/LLVMBridge.h"
#include "wasm.h"

namespace wasm {

namespace {

using InferredAnnotationsMap =
  std::unordered_map<Function*, LLVMBridge::InferredAnnotations>;

struct LLVMOptFunc : public Pass {
  InferredAnnotationsMap* inferred;

  explicit LLVMOptFunc(InferredAnnotationsMap* inferred)
    : inferred(inferred) {}

  bool isFunctionParallel() override { return true; }

  bool invalidatesDWARF() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<LLVMOptFunc>(inferred);
  }

  void runOnFunction(Module* module, Function* func) override {
#ifdef BUILD_LLVM_OPT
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

    LLVMBridge::InferredAnnotations ann;
    bool modified = LLVMBridge::optimizeFunction(module, func, options, &ann);
    inferred->at(func) = ann;
    if (!modified) {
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

struct LLVMOpt : public Pass {
  bool invalidatesDWARF() override { return true; }

  // LLVMOptFunc already performs non-nullable local fixups in parallel.
  bool requiresNonNullableLocalFixups() override { return false; }

  void run(Module* module) override {
#ifndef BUILD_LLVM_OPT
    Fatal() << "--llvm pass requires building Binaryen with "
               "-DBUILD_LLVM_OPT=ON";
#else
    // Track whether global effects were already populated so we only discard
    // them afterward if we generated them solely for this pass.
    bool hadGlobalEffects = !module->indirectCallEffects.empty();
    if (!hadGlobalEffects) {
      for (auto& func : module->functions) {
        if (func->effects) {
          hadGlobalEffects = true;
          break;
        }
      }
    }

    // Pre-populate per-function slots so parallel LLVMOptFunc workers can record
    // inferred annotations without mutating funcAnnotations concurrently with
    // other threads' cleanup passes.
    InferredAnnotationsMap inferred;
    for (auto& func : module->functions) {
      if (!func->imported()) {
        inferred.emplace(func.get(), LLVMBridge::InferredAnnotations{});
      }
    }

    PassRunner runner(module, getPassOptions());
    runner.setIsNested(true);
    if (hadGlobalEffects) {
      // Discard any pre-existing effects first so generate-global-effects
      // recomputes a clean, up-to-date call graph from scratch.
      runner.add("discard-global-effects");
    }
    runner.add("generate-global-effects");
    runner.add(std::make_unique<LLVMOptFunc>(&inferred));
    if (!hadGlobalEffects) {
      runner.add("discard-global-effects");
    }
    runner.run();

    for (auto& func : module->functions) {
      if (auto it = inferred.find(func.get()); it != inferred.end()) {
        if (it->second.removableIfUnused) {
          func->funcAnnotations.removableIfUnused = true;
        }
        if (it->second.idempotent) {
          func->funcAnnotations.idempotent = true;
        }
      }
    }
#endif
  }
};

} // namespace

Pass* createLLVMOptPass() { return new LLVMOpt(); }

} // namespace wasm
