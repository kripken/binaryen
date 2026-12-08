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
#include <unordered_set>
#include <vector>

#include "ir/cost.h"
#include "ir/manipulation.h"
#include "ir/module-utils.h"
#include "pass.h"
#include "passes/llvm/LLVMBridge.h"
#include "wasm-traversal.h"
#include "wasm.h"

namespace wasm {

namespace {

using InferredAnnotationsMap =
  std::unordered_map<Function*, LLVMBridge::InferredAnnotations>;

// Computes module-wide transitive call properties once in parallel before
// function optimization:
//  - mayAllocate: may directly or transitively allocate fresh GC/host/
//    continuation/exception objects or perform indirect/imported calls (uses a
//    fail-closed whitelist of known non-allocating expressions).
//  - mayCallIndirect: may directly or transitively execute call_indirect
//    (reading mutable table state not tracked by EffectAnalyzer).
LLVMBridge::ModuleCallInfo computeModuleCallInfo(Module* module) {
  struct FuncScanInfo {
    bool mayAllocate = false;
    bool mayCallIndirect = false;
    bool mayReadPassiveSegment = false;
    bool hasCallRef = false;
    std::vector<Name> callees;
  };

  struct Scanner
    : public PostWalker<Scanner, UnifiedExpressionVisitor<Scanner>> {
    FuncScanInfo& info;
    explicit Scanner(FuncScanInfo& info) : info(info) {}

    void visitExpression(Expression* curr) {
      if (auto* call = curr->dynCast<Call>()) {
        info.callees.push_back(call->target);
        return;
      }
      if (curr->is<CallIndirect>()) {
        info.mayCallIndirect = true;
        info.mayAllocate = true;
        return;
      }
      if (curr->is<CallRef>()) {
        info.hasCallRef = true;
        info.mayAllocate = true;
        return;
      }
      if (curr->is<ArrayNewData>() || curr->is<ArrayNewElem>()) {
        info.mayReadPassiveSegment = true;
        info.mayAllocate = true;
        return;
      }
      if (curr->is<MemoryInit>() || curr->is<TableInit>() ||
          curr->is<ArrayInitData>() || curr->is<ArrayInitElem>()) {
        info.mayReadPassiveSegment = true;
        return;
      }
      if (info.mayAllocate) {
        return;
      }
      switch (curr->_id) {
        case Expression::Id::NopId:
        case Expression::Id::BlockId:
        case Expression::Id::IfId:
        case Expression::Id::LoopId:
        case Expression::Id::BreakId:
        case Expression::Id::SwitchId:
        case Expression::Id::LocalGetId:
        case Expression::Id::LocalSetId:
        case Expression::Id::GlobalGetId:
        case Expression::Id::GlobalSetId:
        case Expression::Id::LoadId:
        case Expression::Id::StoreId:
        case Expression::Id::AtomicRMWId:
        case Expression::Id::AtomicCmpxchgId:
        case Expression::Id::AtomicWaitId:
        case Expression::Id::AtomicNotifyId:
        case Expression::Id::AtomicFenceId:
        case Expression::Id::PauseId:
        case Expression::Id::SIMDExtractId:
        case Expression::Id::SIMDReplaceId:
        case Expression::Id::SIMDShuffleId:
        case Expression::Id::SIMDTernaryId:
        case Expression::Id::SIMDShiftId:
        case Expression::Id::SIMDLoadId:
        case Expression::Id::SIMDLoadStoreLaneId:
        case Expression::Id::MemoryInitId:
        case Expression::Id::DataDropId:
        case Expression::Id::MemoryCopyId:
        case Expression::Id::MemoryFillId:
        case Expression::Id::ConstId:
        case Expression::Id::UnaryId:
        case Expression::Id::BinaryId:
        case Expression::Id::SelectId:
        case Expression::Id::DropId:
        case Expression::Id::ReturnId:
        case Expression::Id::MemorySizeId:
        case Expression::Id::MemoryGrowId:
        case Expression::Id::UnreachableId:
        case Expression::Id::PopId:
        case Expression::Id::RefNullId:
        case Expression::Id::RefIsNullId:
        case Expression::Id::RefFuncId:
        case Expression::Id::RefEqId:
        case Expression::Id::TableGetId:
        case Expression::Id::TableSetId:
        case Expression::Id::TableSizeId:
        case Expression::Id::TableGrowId:
        case Expression::Id::TableFillId:
        case Expression::Id::TableCopyId:
        case Expression::Id::TableInitId:
        case Expression::Id::ElemDropId:
        case Expression::Id::TryId:
        case Expression::Id::TryTableId:
        case Expression::Id::RethrowId:
        case Expression::Id::ThrowRefId:
        case Expression::Id::TupleMakeId:
        case Expression::Id::TupleExtractId:
        case Expression::Id::RefI31Id:
        case Expression::Id::I31GetId:
        case Expression::Id::RefTestId:
        case Expression::Id::RefCastId:
        case Expression::Id::RefGetDescId:
        case Expression::Id::BrOnId:
        case Expression::Id::StructGetId:
        case Expression::Id::StructSetId:
        case Expression::Id::StructRMWId:
        case Expression::Id::StructCmpxchgId:
        case Expression::Id::StructWaitId:
        case Expression::Id::ArrayGetId:
        case Expression::Id::ArraySetId:
        case Expression::Id::ArrayLoadId:
        case Expression::Id::ArrayStoreId:
        case Expression::Id::ArrayLenId:
        case Expression::Id::ArrayCopyId:
        case Expression::Id::ArrayFillId:
        case Expression::Id::ArrayInitDataId:
        case Expression::Id::ArrayInitElemId:
        case Expression::Id::ArrayRMWId:
        case Expression::Id::ArrayCmpxchgId:
        case Expression::Id::RefAsId:
        case Expression::Id::StringConstId:
        case Expression::Id::StringMeasureId:
        case Expression::Id::StringEncodeId:
        case Expression::Id::StringEqId:
        case Expression::Id::StringTestId:
        case Expression::Id::StringWTF16GetId:
        case Expression::Id::WideIntAddSubId:
        case Expression::Id::WideIntMulId:
        case Expression::Id::WaitqueueNotifyId:
        case Expression::Id::PublishId:
          return;
        default:
          // Includes StructNew, ArrayNew*, StringNew/Concat/SliceWTF,
          // ContNew/Bind, WaitqueueNew, Throw, CallIndirect, CallRef,
          // Suspend/Resume/StackSwitch, and any future opcodes.
          info.mayAllocate = true;
          return;
      }
    }
  };

  ModuleUtils::ParallelFunctionAnalysis<FuncScanInfo> analysis(
    *module, [](Function* func, FuncScanInfo& info) {
      if (func->imported() || !func->body) {
        info.mayAllocate = true;
        return;
      }
      Scanner scanner(info);
      scanner.walk(func->body);
    });

  LLVMBridge::ModuleCallInfo result;
  std::unordered_map<Name, std::vector<Name>> callers;
  for (auto& [func, info] : analysis.map) {
    if (info.mayCallIndirect) {
      result.anyCallIndirect = true;
    }
    if (info.mayReadPassiveSegment) {
      result.anyReadPassiveSegment = true;
    }
    for (Name callee : info.callees) {
      callers[callee].push_back(func->name);
    }
  }

  auto propagate = [&](std::unordered_set<Name>& set) {
    std::vector<Name> worklist(set.begin(), set.end());
    while (!worklist.empty()) {
      Name cur = worklist.back();
      worklist.pop_back();
      auto it = callers.find(cur);
      if (it == callers.end()) {
        continue;
      }
      for (Name caller : it->second) {
        if (set.insert(caller).second) {
          worklist.push_back(caller);
        }
      }
    }
  };

  for (auto& [func, info] : analysis.map) {
    if (info.mayAllocate) {
      result.mayAllocate.insert(func->name);
    }
    if (func->imported() || !func->body || info.mayCallIndirect ||
        (info.hasCallRef && result.anyCallIndirect)) {
      result.mayCallIndirect.insert(func->name);
    }
    if (func->imported() || !func->body || info.mayReadPassiveSegment ||
        ((info.mayCallIndirect || info.hasCallRef) &&
         result.anyReadPassiveSegment)) {
      result.mayReadPassiveSegment.insert(func->name);
    }
  }
  propagate(result.mayAllocate);
  propagate(result.mayCallIndirect);
  propagate(result.mayReadPassiveSegment);
  return result;
}

struct LLVMOptFunc : public Pass {
  InferredAnnotationsMap* inferred;
  const LLVMBridge::ModuleCallInfo* callInfo;

  LLVMOptFunc(InferredAnnotationsMap* inferred,
              const LLVMBridge::ModuleCallInfo* callInfo)
    : inferred(inferred), callInfo(callInfo) {}

  bool isFunctionParallel() override { return true; }

  bool invalidatesDWARF() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<LLVMOptFunc>(inferred, callInfo);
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
    bool modified =
      LLVMBridge::optimizeFunction(module, func, options, &ann, callInfo);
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

    LLVMBridge::ModuleCallInfo callInfo = computeModuleCallInfo(module);

    PassRunner runner(module, getPassOptions());
    runner.setIsNested(true);
    if (hadGlobalEffects) {
      // Discard any pre-existing effects first so generate-global-effects
      // recomputes a clean, up-to-date call graph from scratch.
      runner.add("discard-global-effects");
    }
    runner.add("generate-global-effects");
    runner.add(std::make_unique<LLVMOptFunc>(&inferred, &callInfo));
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
