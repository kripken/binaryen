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

struct FuncOptState {
  LLVMBridge::InferredAnnotations ann;
  bool modified = false;
  Expression* savedBody = nullptr;
  std::vector<Type> savedVars;
  std::unordered_map<Index, Name> savedLocalNames;
  std::unordered_map<Name, Index> savedLocalIndices;
  Index savedCost = 0;
};

using FuncOptStateMap = std::unordered_map<Function*, FuncOptState>;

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
    bool mayReturnCall = false;
    bool mayAccessSharedArray = false;
    bool mayPause = false;
    bool hasCallRef = false;
    std::vector<Name> callees;
  };

  struct Scanner
    : public PostWalker<Scanner, UnifiedExpressionVisitor<Scanner>> {
    FuncScanInfo& info;
    explicit Scanner(FuncScanInfo& info) : info(info) {}

    void visitExpression(Expression* curr) {
      if (auto* call = curr->dynCast<Call>()) {
        if (call->isReturn) {
          info.mayReturnCall = true;
        }
        info.callees.push_back(call->target);
        return;
      }
      if (auto* ci = curr->dynCast<CallIndirect>()) {
        if (ci->isReturn) {
          info.mayReturnCall = true;
        }
        info.mayCallIndirect = true;
        info.mayAllocate = true;
        return;
      }
      if (auto* cr = curr->dynCast<CallRef>()) {
        if (cr->isReturn) {
          info.mayReturnCall = true;
        }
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
      if (auto* as = curr->dynCast<ArrayStore>()) {
        if (as->ref->type.isRef() && !as->ref->type.isBottomRef() &&
            as->ref->type.getHeapType().isShared()) {
          info.mayAccessSharedArray = true;
        }
        return;
      }
      if (auto* sn = curr->dynCast<StringNew>()) {
        if ((sn->op == StringNewLossyUTF8Array ||
             sn->op == StringNewWTF16Array) &&
            sn->ref->type.isRef() && !sn->ref->type.isBottomRef() &&
            sn->ref->type.getHeapType().isShared()) {
          info.mayAccessSharedArray = true;
        }
        info.mayAllocate = true;
        return;
      }
      if (auto* se = curr->dynCast<StringEncode>()) {
        if (se->array->type.isRef() && !se->array->type.isBottomRef() &&
            se->array->type.getHeapType().isShared()) {
          info.mayAccessSharedArray = true;
        }
        return;
      }
      if (curr->is<Pause>()) {
        info.mayPause = true;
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
    if (info.mayReturnCall) {
      result.anyReturnCall = true;
    }
    if (info.mayAccessSharedArray) {
      result.anyAccessSharedArray = true;
    }
    if (info.mayPause) {
      result.anyPause = true;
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
    if (func->imported() || !func->body || info.mayReturnCall ||
        ((info.mayCallIndirect || info.hasCallRef) && result.anyReturnCall)) {
      result.mayReturnCall.insert(func->name);
    }
    if (func->imported() || !func->body || info.mayAccessSharedArray ||
        ((info.mayCallIndirect || info.hasCallRef) &&
         result.anyAccessSharedArray)) {
      result.mayAccessSharedArray.insert(func->name);
    }
    if (func->imported() || !func->body || info.mayPause ||
        ((info.mayCallIndirect || info.hasCallRef) && result.anyPause)) {
      result.mayPause.insert(func->name);
    }
  }
  propagate(result.mayAllocate);
  propagate(result.mayCallIndirect);
  propagate(result.mayReadPassiveSegment);
  propagate(result.mayReturnCall);
  propagate(result.mayAccessSharedArray);
  propagate(result.mayPause);
  return result;
}

struct LLVMOptFunc : public Pass {
  FuncOptStateMap* states;
  const LLVMBridge::ModuleCallInfo* callInfo;

  LLVMOptFunc(FuncOptStateMap* states,
              const LLVMBridge::ModuleCallInfo* callInfo)
    : states(states), callInfo(callInfo) {}

  bool isFunctionParallel() override { return true; }

  bool invalidatesDWARF() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<LLVMOptFunc>(states, callInfo);
  }

  void runOnFunction(Module* module, Function* func) override {
#ifdef BUILD_LLVM_OPT
    if (func->imported()) {
      return;
    }

    const auto& options = getPassOptions();
    bool sizeGuard = options.arguments.contains("llvm-size-guard");
    auto& st = states->at(func);

    if (sizeGuard) {
      st.savedBody = ExpressionManipulator::copy(func->body, *module);
      st.savedVars = func->vars;
      st.savedLocalNames = func->localNames;
      st.savedLocalIndices = func->localIndices;
      st.savedCost = CostAnalyzer(func->body).cost;
    }

    st.modified =
      LLVMBridge::optimizeFunction(module, func, options, &st.ann, callInfo);
#endif
  }
};

struct LLVMOptCleanup : public Pass {
  FuncOptStateMap* states;

  explicit LLVMOptCleanup(FuncOptStateMap* states) : states(states) {}

  bool isFunctionParallel() override { return true; }

  bool invalidatesDWARF() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<LLVMOptCleanup>(states);
  }

  void runOnFunction(Module* module, Function* func) override {
#ifdef BUILD_LLVM_OPT
    if (func->imported()) {
      return;
    }

    auto& st = states->at(func);
    if (!st.modified) {
      return;
    }

    const auto& options = getPassOptions();
    bool sizeGuard = options.arguments.contains("llvm-size-guard");
    bool noCleanup = options.arguments.contains("llvm-no-cleanup");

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
      if (newCost > st.savedCost) {
        func->body = st.savedBody;
        func->vars = std::move(st.savedVars);
        func->localNames = std::move(st.savedLocalNames);
        func->localIndices = std::move(st.savedLocalIndices);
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
    // Track whether global effects were already populated so we restore them
    // afterward only if the caller had them enabled.
    bool hadGlobalEffects = !module->indirectCallEffects.empty();
    if (!hadGlobalEffects) {
      for (auto& func : module->functions) {
        if (func->effects) {
          hadGlobalEffects = true;
          break;
        }
      }
    }

    // Pre-populate per-function slots so parallel workers can record state and
    // inferred annotations without racing on map structure or funcAnnotations.
    FuncOptStateMap states;
    for (auto& func : module->functions) {
      if (!func->imported()) {
        states.emplace(func.get(), FuncOptState{});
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
    runner.add(std::make_unique<LLVMOptFunc>(&states, &callInfo));
    // Discard global effects before local Binaryen cleanup passes so cleanup
    // (vacuum/simplify-locals) does not rely on GlobalEffects approximations
    // (such as modeling tail-call cycles as traps rather than mayNotReturn).
    runner.add("discard-global-effects");
    runner.add(std::make_unique<LLVMOptCleanup>(&states));
    if (hadGlobalEffects) {
      runner.add("generate-global-effects");
    }
    runner.run();

    for (auto& func : module->functions) {
      if (auto it = states.find(func.get()); it != states.end()) {
        if (it->second.ann.removableIfUnused) {
          func->funcAnnotations.removableIfUnused = true;
        }
        if (it->second.ann.idempotent) {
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
