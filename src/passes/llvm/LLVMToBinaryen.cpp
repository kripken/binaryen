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
// Lifts optimized LLVM 22 IR back into Binaryen IR using CFG::Relooper.
//

#include "passes/llvm/LLVMState.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/GetElementPtrTypeIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Operator.h"

#include "cfg/Relooper.h"
#include "ir/branch-utils.h"
#include "ir/lubs.h"
#include "ir/type-updating.h"
#include "ir/utils.h"
#include "support/insert_ordered.h"
#include "wasm-builder.h"

namespace wasm::LLVMBridge {

namespace {

constexpr Index kNoLocal = Index(-1);

bool isSupportedScalarType(const llvm::Type* ty) {
  if (ty->isVoidTy() || ty->isFloatTy() || ty->isDoubleTy()) {
    return true;
  }
  if (auto* intTy = llvm::dyn_cast<llvm::IntegerType>(ty)) {
    return intTy->getBitWidth() >= 1 && intTy->getBitWidth() <= 64;
  }
  return false;
}

bool isSupportedMemLoadStoreType(const llvm::Type* ty) {
  if (ty->isFloatTy() || ty->isDoubleTy()) {
    return true;
  }
  if (auto* intTy = llvm::dyn_cast<llvm::IntegerType>(ty)) {
    unsigned w = intTy->getBitWidth();
    return w == 1 || w == 8 || w == 16 || w == 32 || w == 64;
  }
  return false;
}

unsigned memAccessBytes(const llvm::Type* ty) {
  if (ty->isVectorTy()) {
    return 16;
  }
  if (ty->isFloatTy()) {
    return 4;
  }
  if (ty->isDoubleTy()) {
    return 8;
  }
  unsigned w = ty->getIntegerBitWidth();
  if (w <= 8) {
    return 1;
  }
  if (w == 16) {
    return 2;
  }
  if (w == 32) {
    return 4;
  }
  assert(w == 64);
  return 8;
}

// Allow literal {iN, i1} structs produced by *.with.overflow intrinsics.
bool isSupportedOverflowStruct(const llvm::Type* ty) {
  auto* st = llvm::dyn_cast<llvm::StructType>(ty);
  if (!st || st->getNumElements() != 2) {
    return false;
  }
  auto* e0 = llvm::dyn_cast<llvm::IntegerType>(st->getElementType(0));
  auto* e1 = llvm::dyn_cast<llvm::IntegerType>(st->getElementType(1));
  return e0 && e0->getBitWidth() >= 1 && e0->getBitWidth() <= 64 && e1 &&
         e1->getBitWidth() == 1;
}

bool isOverflowIntrinsicID(llvm::Intrinsic::ID id) {
  switch (id) {
    case llvm::Intrinsic::uadd_with_overflow:
    case llvm::Intrinsic::sadd_with_overflow:
    case llvm::Intrinsic::usub_with_overflow:
    case llvm::Intrinsic::ssub_with_overflow:
    case llvm::Intrinsic::umul_with_overflow:
    case llvm::Intrinsic::smul_with_overflow:
      return true;
    default:
      return false;
  }
}

bool isOverflowIntrinsicCall(const llvm::Value* v) {
  auto* call = llvm::dyn_cast<llvm::CallInst>(v);
  if (!call) {
    return false;
  }
  auto* callee = call->getCalledFunction();
  return callee && isOverflowIntrinsicID(callee->getIntrinsicID());
}

struct Lifter {
  LLVMState& state;
  Builder builder;
  const llvm::DataLayout& dl;
  std::vector<Type> newVars;
  Index localBase;
  Index synthLabelId = 0;
  bool usedRegionExitLabel = false;

  // Reachable blocks in RPO order and their RPO indices.
  std::vector<const llvm::BasicBlock*> rpoBlocks;
  std::unordered_map<const llvm::BasicBlock*, size_t> rpoIndex;
  std::unordered_map<const llvm::BasicBlock*, CFG::Block*> cfgBlocks;

  // Mapping from LLVM single SSA value -> Wasm local index.
  std::unordered_map<const llvm::Value*, Index> valueLocals;
  // Mapping from LLVM StructType SSA value (overflow intrinsics and Wasm
  // tuples) -> scalarized element local indices (kNoLocal for poison/undef).
  std::unordered_map<const llvm::Value*, std::vector<Index>> tupleElemLocals;

  // Recovered Binaryen types for non-integral reference pointers and structs.
  std::unordered_map<const llvm::Value*, Type> recoveredTypes;
  std::unordered_map<const llvm::Value*, std::vector<Type>> recoveredStructTypes;

  // Single-use intra-block instructions that are inlined directly into their
  // sole user instead of being spilled to a local.
  std::unordered_set<const llvm::Instruction*> inlinedInsts;
  std::unordered_map<const llvm::Instruction*, Expression*> inlinedExprs;
  // @__byn.check_mem calls covered by a matching Load/Store in the same block.
  std::unordered_set<const llvm::CallInst*> elidedCheckMems;
  // Conditional branches inverted so an RPO backedge is the conditional target
  // (enabling single `br_if $loop`), plus single-use ICmps inverted in-place or
  // deferred directly into the branch condition (after hoisted backedge PHIs).
  std::unordered_set<const llvm::BranchInst*> invertedBranches;
  std::unordered_set<const llvm::ICmpInst*> invertedBranchICmps;
  std::unordered_set<const llvm::ICmpInst*> deferredBranchICmps;
  // Early in-place IV updates for single-backedge loop-header scalar PHIs:
  // maps `%step` -> `%phi`, `%phi` -> `$old` local, and per-header emission
  // order. Updating `$phi` at the top of `header` (`$old = $phi; $phi = step`)
  // eliminates the backedge copy and keeps Binaryen's SimplifyLocals from
  // sinking `i + 1` past trapping `array.get` bounds checks (which otherwise
  // breaks V8 TurboFan's loop-unrolling IV folding).
  std::unordered_set<const llvm::PHINode*> earlyIVPhis;
  std::unordered_map<const llvm::Instruction*, const llvm::PHINode*>
    earlyIVByStep;
  std::unordered_map<const llvm::BasicBlock*,
                     std::vector<const llvm::Instruction*>>
    earlyIVOrderByHeader;
  std::unordered_map<const llvm::PHINode*, Index> earlyIVPhiToOldLocal;

  Lifter(LLVMState& state)
    : state(state), builder(*state.wasmModule),
      dl(state.llvmMod.getDataLayout()),
      localBase(state.region ? state.wasmFunc->getNumLocals()
                             : state.wasmFunc->getNumParams()) {}

  Index argLocalIndex(const llvm::Argument* arg) const {
    return state.region ? state.region->argToLocal.at(arg->getArgNo())
                        : arg->getArgNo();
  }

  Type expectedResultType() const {
    if (!state.region) {
      return state.wasmFunc->getResults();
    }
    return state.region->resultType.isConcrete() ? state.region->resultType
                                                 : Type::none;
  }

  Type sanitizeLocalType(Type ty) const {
    auto feats = state.wasmModule->features;
    if (ty.isTuple()) {
      std::vector<Type> elems;
      elems.reserve(ty.size());
      for (Type e : ty) {
        elems.push_back(sanitizeLocalType(e));
      }
      return Type(elems);
    }
    if (ty.isRef()) {
      if (!feats.hasGC()) {
        return Type(ty.getHeapType().asWrittenGivenFeatures(feats), Nullable);
      }
      if (!feats.hasCustomDescriptors()) {
        return ty.with(Inexact);
      }
    }
    return ty;
  }

  Index allocLocal(Type ty) {
    ty = sanitizeLocalType(ty);
    Index idx = localBase + static_cast<Index>(newVars.size());
    newVars.push_back(ty);
    return idx;
  }

  Type getLocalType(Index idx) const {
    if (idx < localBase) {
      return state.wasmFunc->getLocalType(idx);
    }
    return newVars[idx - localBase];
  }

  bool isSupportedLinearMemPtr(const llvm::Type* ty) const {
    auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(ty);
    if (!ptrTy) {
      return false;
    }
    unsigned as = ptrTy->getAddressSpace();
    return isLinearMemAddrSpace(as) && linearMemIndex(as) < state.memories.size();
  }

  bool isSupportedRefPtr(const llvm::Type* ty) const {
    auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(ty);
    return ptrTy && isRefAddrSpace(ptrTy->getAddressSpace());
  }

  bool isSupportedVec128Type(const llvm::Type* ty) const {
    if (!state.wasmModule->features.hasSIMD()) {
      return false;
    }
    auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty);
    if (!vt) {
      return false;
    }
    unsigned n = vt->getNumElements();
    const llvm::Type* elem = vt->getElementType();
    return (n == 16 && elem->isIntegerTy(8)) ||
           (n == 8 && elem->isIntegerTy(16)) ||
           (n == 4 && (elem->isIntegerTy(32) || elem->isFloatTy())) ||
           (n == 2 && (elem->isIntegerTy(64) || elem->isDoubleTy()));
  }

  bool isSupportedLoadStoreType(const llvm::Type* ty) const {
    return isSupportedMemLoadStoreType(ty) || isSupportedVec128Type(ty);
  }

  bool isSupportedSingleValueType(const llvm::Type* ty) const {
    return !ty->isVoidTy() &&
           (isSupportedScalarType(ty) || isSupportedLinearMemPtr(ty) ||
            isSupportedRefPtr(ty) || isSupportedVec128Type(ty));
  }

  bool isSupportedTupleStruct(const llvm::Type* ty) const {
    auto* st = llvm::dyn_cast<llvm::StructType>(ty);
    if (!st || st->getNumElements() == 0) {
      return false;
    }
    for (unsigned i = 0; i < st->getNumElements(); ++i) {
      if (!isSupportedSingleValueType(st->getElementType(i))) {
        return false;
      }
    }
    return true;
  }

  bool isSupportedValueType(const llvm::Type* ty) const {
    return ty->isVoidTy() || isSupportedSingleValueType(ty) ||
           isSupportedTupleStruct(ty);
  }

  Type llvmValToWasmType(const llvm::Type* ty) const {
    if (ty->isVoidTy()) {
      return Type::none;
    }
    if (ty->isFloatTy()) {
      return Type::f32;
    }
    if (ty->isDoubleTy()) {
      return Type::f64;
    }
    if (ty->isVectorTy()) {
      return Type::v128;
    }
    if (auto* intTy = llvm::dyn_cast<llvm::IntegerType>(ty)) {
      return intTy->getBitWidth() <= 32 ? Type::i32 : Type::i64;
    }
    if (auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(ty)) {
      unsigned as = ptrTy->getAddressSpace();
      if (isLinearMemAddrSpace(as)) {
        return state.memories[linearMemIndex(as)]->is64() ? Type::i64
                                                          : Type::i32;
      }
    }
    WASM_UNREACHABLE("unsupported LLVM scalar/mem type");
  }

  Type getRecoveredType(const llvm::Value* v) const {
    auto* ty = v->getType();
    if (!isSupportedRefPtr(ty)) {
      return llvmValToWasmType(ty);
    }
    if (auto* cpn = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      return Type(bottomHeapTypeForRefAddrSpace(cpn->getType()->getAddressSpace()),
                  Nullable);
    }
    if (llvm::isa<llvm::UndefValue>(v)) {
      return Type::unreachable;
    }
    if (auto it = recoveredTypes.find(v); it != recoveredTypes.end()) {
      return it->second;
    }
    return Type::unreachable;
  }

  Type getRecoveredTupleElemType(const llvm::Value* agg, unsigned idx) const {
    auto* st = llvm::cast<llvm::StructType>(agg->getType());
    auto* elemTy = st->getElementType(idx);
    if (!isSupportedRefPtr(elemTy)) {
      return llvmValToWasmType(elemTy);
    }
    if (llvm::isa<llvm::ConstantAggregateZero>(agg)) {
      return Type(
        bottomHeapTypeForRefAddrSpace(elemTy->getPointerAddressSpace()),
        Nullable);
    }
    if (auto* cs = llvm::dyn_cast<llvm::ConstantStruct>(agg)) {
      return getRecoveredType(cs->getOperand(idx));
    }
    if (llvm::isa<llvm::UndefValue>(agg)) {
      return Type::unreachable;
    }
    if (auto it = recoveredStructTypes.find(agg);
        it != recoveredStructTypes.end() && idx < it->second.size()) {
      return it->second[idx];
    }
    return Type::unreachable;
  }

  Type getEffectiveWasmType(const llvm::Value* v) const {
    Type t = getRecoveredType(v);
    if (t == Type::unreachable && isSupportedRefPtr(v->getType())) {
      return Type(
        bottomHeapTypeForRefAddrSpace(v->getType()->getPointerAddressSpace()),
        Nullable);
    }
    return t;
  }

  unsigned llvmIntOrPtrWidth(const llvm::Type* ty) const {
    if (auto* intTy = llvm::dyn_cast<llvm::IntegerType>(ty)) {
      return intTy->getBitWidth();
    }
    if (auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(ty)) {
      unsigned as = ptrTy->getAddressSpace();
      assert(isLinearMemAddrSpace(as));
      return state.memories[linearMemIndex(as)]->is64() ? 64 : 32;
    }
    WASM_UNREACHABLE("expected int or linear mem pointer type");
  }

  bool isSupportedIntrinsic(llvm::Intrinsic::ID id,
                            const llvm::CallBase* call) const {
    const llvm::Type* ty = call->getType();
    auto isVecFP = [&](const llvm::Type* t) {
      if (!isSupportedVec128Type(t)) {
        return false;
      }
      const llvm::Type* elem = llvm::cast<llvm::FixedVectorType>(t)->getElementType();
      return elem->isFloatTy() || elem->isDoubleTy();
    };
    auto isVecInt = [&](const llvm::Type* t, bool allowI64) {
      if (!isSupportedVec128Type(t)) {
        return false;
      }
      const llvm::Type* elem = llvm::cast<llvm::FixedVectorType>(t)->getElementType();
      if (!elem->isIntegerTy()) {
        return false;
      }
      return allowI64 || elem->getIntegerBitWidth() < 64;
    };

    switch (id) {
      case llvm::Intrinsic::abs:
        return isSupportedScalarType(ty) || isVecInt(ty, /*allowI64=*/true);
      case llvm::Intrinsic::smin:
      case llvm::Intrinsic::smax:
      case llvm::Intrinsic::umin:
      case llvm::Intrinsic::umax:
        return isSupportedScalarType(ty) || isVecInt(ty, /*allowI64=*/false);
      case llvm::Intrinsic::ctpop:
        if (isSupportedScalarType(ty)) {
          return true;
        }
        return isSupportedVec128Type(ty) &&
               llvm::cast<llvm::FixedVectorType>(ty)->getElementType()->isIntegerTy(8);
      case llvm::Intrinsic::minimum:
      case llvm::Intrinsic::maximum:
      case llvm::Intrinsic::fabs:
      case llvm::Intrinsic::ceil:
      case llvm::Intrinsic::floor:
      case llvm::Intrinsic::trunc:
      case llvm::Intrinsic::roundeven:
      case llvm::Intrinsic::sqrt:
        return isSupportedScalarType(ty) || isVecFP(ty);
      case llvm::Intrinsic::fshl:
      case llvm::Intrinsic::fshr:
      case llvm::Intrinsic::ctlz:
      case llvm::Intrinsic::cttz:
      case llvm::Intrinsic::bswap:
      case llvm::Intrinsic::bitreverse:
      case llvm::Intrinsic::scmp:
      case llvm::Intrinsic::ucmp:
      case llvm::Intrinsic::uadd_sat:
      case llvm::Intrinsic::sadd_sat:
      case llvm::Intrinsic::usub_sat:
      case llvm::Intrinsic::ssub_sat:
      case llvm::Intrinsic::ushl_sat:
      case llvm::Intrinsic::sshl_sat:
      case llvm::Intrinsic::minnum:
      case llvm::Intrinsic::maxnum:
      case llvm::Intrinsic::minimumnum:
      case llvm::Intrinsic::maximumnum:
      case llvm::Intrinsic::copysign:
      case llvm::Intrinsic::fmuladd:
        return isSupportedScalarType(ty);
      case llvm::Intrinsic::fptosi_sat:
      case llvm::Intrinsic::fptoui_sat:
        return state.wasmModule->features.hasTruncSat() &&
               isSupportedScalarType(ty);
      case llvm::Intrinsic::uadd_with_overflow:
      case llvm::Intrinsic::sadd_with_overflow:
      case llvm::Intrinsic::usub_with_overflow:
      case llvm::Intrinsic::ssub_with_overflow:
      case llvm::Intrinsic::umul_with_overflow:
      case llvm::Intrinsic::smul_with_overflow:
        return isSupportedOverflowStruct(ty);
      case llvm::Intrinsic::memcpy:
      case llvm::Intrinsic::memmove: {
        if (!state.wasmModule->features.hasBulkMemory()) {
          return false;
        }
        auto* mi = llvm::cast<llvm::MemTransferInst>(call);
        if (mi->isVolatile() ||
            !isSupportedLinearMemPtr(mi->getRawDest()->getType()) ||
            !isSupportedLinearMemPtr(mi->getRawSource()->getType()) ||
            !isSupportedScalarType(mi->getLength()->getType()) ||
            !mi->getLength()->getType()->isIntegerTy()) {
          return false;
        }
        unsigned dstIdx =
          linearMemIndex(mi->getRawDest()->getType()->getPointerAddressSpace());
        unsigned srcIdx = linearMemIndex(
          mi->getRawSource()->getType()->getPointerAddressSpace());
        unsigned targetLenW =
          (state.memories[dstIdx]->is64() && state.memories[srcIdx]->is64())
            ? 64
            : 32;
        if (mi->getLength()->getType()->getIntegerBitWidth() > targetLenW) {
          auto* ci = llvm::dyn_cast<llvm::ConstantInt>(mi->getLength());
          if (!ci || ci->getValue().ugt(std::numeric_limits<uint32_t>::max())) {
            return false;
          }
        }
        return true;
      }
      case llvm::Intrinsic::memset: {
        if (!state.wasmModule->features.hasBulkMemory()) {
          return false;
        }
        auto* ms = llvm::cast<llvm::MemSetInst>(call);
        if (ms->isVolatile() ||
            !isSupportedLinearMemPtr(ms->getRawDest()->getType()) ||
            !isSupportedScalarType(ms->getLength()->getType()) ||
            !ms->getLength()->getType()->isIntegerTy()) {
          return false;
        }
        unsigned memIdx =
          linearMemIndex(ms->getRawDest()->getType()->getPointerAddressSpace());
        unsigned targetLenW = state.memories[memIdx]->is64() ? 64 : 32;
        if (ms->getLength()->getType()->getIntegerBitWidth() > targetLenW) {
          auto* ci = llvm::dyn_cast<llvm::ConstantInt>(ms->getLength());
          if (!ci || ci->getValue().ugt(std::numeric_limits<uint32_t>::max())) {
            return false;
          }
        }
        return true;
      }
      case llvm::Intrinsic::assume:
      case llvm::Intrinsic::expect:
      case llvm::Intrinsic::expect_with_probability:
      case llvm::Intrinsic::is_constant:
      case llvm::Intrinsic::lifetime_start:
      case llvm::Intrinsic::lifetime_end:
      case llvm::Intrinsic::experimental_noalias_scope_decl:
      case llvm::Intrinsic::trap:
      case llvm::Intrinsic::dbg_declare:
      case llvm::Intrinsic::dbg_value:
      case llvm::Intrinsic::dbg_label:
      case llvm::Intrinsic::dbg_assign:
        return true;
      default:
        return false;
    }
  }

  bool isValueSupported(const llvm::Value* v) const {
    if (llvm::isa<llvm::ConstantInt>(v) || llvm::isa<llvm::ConstantFP>(v) ||
        llvm::isa<llvm::UndefValue>(v) || llvm::isa<llvm::Argument>(v) ||
        llvm::isa<llvm::Instruction>(v)) {
      return isSupportedValueType(v->getType());
    }
    if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(v)) {
      return state.memGlobalToIdx.contains(gv) ||
             state.globalVarToName.contains(gv) ||
             state.regionLocalGlobals.contains(gv);
    }
    if (auto* cpn = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      return isSupportedLinearMemPtr(cpn->getType()) ||
             isSupportedRefPtr(cpn->getType());
    }
    if (auto* cdv = llvm::dyn_cast<llvm::ConstantDataVector>(v)) {
      return isSupportedVec128Type(cdv->getType());
    }
    if (auto* cv = llvm::dyn_cast<llvm::ConstantVector>(v)) {
      if (!isSupportedVec128Type(cv->getType())) {
        return false;
      }
      for (const auto& op : cv->operands()) {
        if (!llvm::isa<llvm::ConstantInt>(op.get()) &&
            !llvm::isa<llvm::ConstantFP>(op.get()) &&
            !llvm::isa<llvm::UndefValue>(op.get())) {
          return false;
        }
      }
      return true;
    }
    if (auto* caz = llvm::dyn_cast<llvm::ConstantAggregateZero>(v)) {
      return isSupportedTupleStruct(caz->getType()) ||
             isSupportedVec128Type(caz->getType());
    }
    if (auto* cs = llvm::dyn_cast<llvm::ConstantStruct>(v)) {
      if (!isSupportedTupleStruct(cs->getType())) {
        return false;
      }
      for (const auto& op : cs->operands()) {
        if (!isValueSupported(op.get())) {
          return false;
        }
      }
      return true;
    }
    if (auto* ce = llvm::dyn_cast<llvm::ConstantExpr>(v)) {
      if (ce->getOpcode() == llvm::Instruction::GetElementPtr) {
        if (!isSupportedLinearMemPtr(ce->getType())) {
          return false;
        }
        for (const auto& op : ce->operands()) {
          if (!isValueSupported(op.get())) {
            return false;
          }
        }
        return true;
      }
      if (ce->getOpcode() == llvm::Instruction::BitCast) {
        auto* srcTy = ce->getOperand(0)->getType();
        auto* dstTy = ce->getType();
        if (isSupportedRefPtr(srcTy) || isSupportedRefPtr(dstTy)) {
          return srcTy == dstTy && isValueSupported(ce->getOperand(0));
        }
        if (srcTy->isVectorTy() || dstTy->isVectorTy()) {
          return isSupportedVec128Type(srcTy) && isSupportedVec128Type(dstTy) &&
                 isValueSupported(ce->getOperand(0));
        }
        return isSupportedSingleValueType(dstTy) &&
               isValueSupported(ce->getOperand(0));
      }
      if (ce->getOpcode() == llvm::Instruction::PtrToInt) {
        return isSupportedLinearMemPtr(ce->getOperand(0)->getType()) &&
               isSupportedScalarType(ce->getType()) &&
               ce->getType()->isIntegerTy() &&
               isValueSupported(ce->getOperand(0));
      }
      if (ce->getOpcode() == llvm::Instruction::IntToPtr) {
        return isSupportedLinearMemPtr(ce->getType()) &&
               isSupportedScalarType(ce->getOperand(0)->getType()) &&
               ce->getOperand(0)->getType()->isIntegerTy() &&
               isValueSupported(ce->getOperand(0));
      }
    }
    return false;
  }

  // Step 1: Verify every reachable instruction & value is supported.
  bool checkFeasible() {
    auto* F = state.llvmFunc;
    if (F->empty()) {
      return false;
    }

    llvm::ReversePostOrderTraversal<const llvm::Function*> rpot(F);
    for (const auto* bb : rpot) {
      rpoIndex[bb] = rpoBlocks.size();
      rpoBlocks.push_back(bb);
    }

    for (const auto* bb : rpoBlocks) {
      for (const auto& inst : *bb) {
        if (!isSupportedValueType(inst.getType())) {
          return false;
        }

        switch (inst.getOpcode()) {
          case llvm::Instruction::Ret:
          case llvm::Instruction::Br:
          case llvm::Instruction::Switch:
          case llvm::Instruction::Unreachable:
          case llvm::Instruction::PHI:
          case llvm::Instruction::Freeze:
            break;
          case llvm::Instruction::Add:
          case llvm::Instruction::Sub:
          case llvm::Instruction::And:
          case llvm::Instruction::Or:
          case llvm::Instruction::Xor:
            if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
              if (!isSupportedVec128Type(vt) ||
                  !vt->getElementType()->isIntegerTy()) {
                return false;
              }
            }
            break;
          case llvm::Instruction::Mul:
            if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
              if (!isSupportedVec128Type(vt) ||
                  !vt->getElementType()->isIntegerTy() ||
                  vt->getElementType()->isIntegerTy(8)) {
                return false;
              }
            }
            break;
          case llvm::Instruction::FNeg:
          case llvm::Instruction::FAdd:
          case llvm::Instruction::FSub:
          case llvm::Instruction::FMul:
          case llvm::Instruction::FDiv:
            if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
              if (!isSupportedVec128Type(vt) ||
                  (!vt->getElementType()->isFloatTy() &&
                   !vt->getElementType()->isDoubleTy())) {
                return false;
              }
            }
            break;
          case llvm::Instruction::Shl:
          case llvm::Instruction::LShr:
          case llvm::Instruction::AShr:
            if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
              if (!isSupportedVec128Type(vt) ||
                  !vt->getElementType()->isIntegerTy()) {
                return false;
              }
              auto* c = llvm::dyn_cast<llvm::Constant>(inst.getOperand(1));
              auto* sv = c ? c->getSplatValue() : nullptr;
              auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(sv);
              if (!ci) {
                return false;
              }
            }
            break;
          case llvm::Instruction::UDiv:
          case llvm::Instruction::SDiv:
          case llvm::Instruction::URem:
          case llvm::Instruction::SRem:
          case llvm::Instruction::Trunc:
          case llvm::Instruction::ZExt:
          case llvm::Instruction::SExt:
          case llvm::Instruction::UIToFP:
          case llvm::Instruction::SIToFP:
          case llvm::Instruction::FPTrunc:
          case llvm::Instruction::FPExt:
          case llvm::Instruction::FCmp:
            if (inst.getType()->isVectorTy() ||
                inst.getOperand(0)->getType()->isVectorTy()) {
              return false;
            }
            break;
          case llvm::Instruction::FPToUI:
          case llvm::Instruction::FPToSI:
            // LLVM's fptosi/fptoui return poison rather than trapping on NaN or
            // out-of-range inputs and are speculatable; lifting to trapping
            // Wasm trunc would introduce spurious traps, so require trunc_sat.
            if (!state.wasmModule->features.hasTruncSat() ||
                inst.getType()->isVectorTy() ||
                inst.getOperand(0)->getType()->isVectorTy()) {
              return false;
            }
            break;
          case llvm::Instruction::Select: {
            auto* sel = llvm::cast<llvm::SelectInst>(&inst);
            if (sel->getCondition()->getType()->isVectorTy()) {
              return false;
            }
            break;
          }
          case llvm::Instruction::ExtractElement: {
            auto* ee = llvm::cast<llvm::ExtractElementInst>(&inst);
            auto* idx = llvm::dyn_cast<llvm::ConstantInt>(ee->getIndexOperand());
            auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(
              ee->getVectorOperand()->getType());
            if (!vt || !isSupportedVec128Type(vt) || !idx ||
                idx->getValue().uge(vt->getNumElements())) {
              return false;
            }
            break;
          }
          case llvm::Instruction::InsertElement: {
            auto* ie = llvm::cast<llvm::InsertElementInst>(&inst);
            auto* idx = llvm::dyn_cast<llvm::ConstantInt>(ie->getOperand(2));
            auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ie->getType());
            if (!vt || !isSupportedVec128Type(vt) || !idx ||
                idx->getValue().uge(vt->getNumElements())) {
              return false;
            }
            break;
          }
          case llvm::Instruction::ShuffleVector: {
            auto* sv = llvm::cast<llvm::ShuffleVectorInst>(&inst);
            if (!isSupportedVec128Type(sv->getType()) ||
                !isSupportedVec128Type(sv->getOperand(0)->getType())) {
              return false;
            }
            break;
          }
          case llvm::Instruction::BitCast: {
            auto* srcTy = inst.getOperand(0)->getType();
            auto* dstTy = inst.getType();
            if (isSupportedRefPtr(srcTy) || isSupportedRefPtr(dstTy)) {
              if (srcTy != dstTy) {
                return false;
              }
            } else if (srcTy->isVectorTy() || dstTy->isVectorTy()) {
              if (!isSupportedVec128Type(srcTy) || !isSupportedVec128Type(dstTy)) {
                return false;
              }
            }
            break;
          }
          case llvm::Instruction::ICmp: {
            auto* icmp = llvm::cast<llvm::ICmpInst>(&inst);
            if (icmp->getType()->isVectorTy() ||
                icmp->getOperand(0)->getType()->isVectorTy()) {
              return false;
            }
            if (isSupportedRefPtr(icmp->getOperand(0)->getType())) {
              auto pred = icmp->getPredicate();
              if (pred != llvm::CmpInst::ICMP_EQ &&
                  pred != llvm::CmpInst::ICMP_NE) {
                return false;
              }
            }
            break;
          }
          case llvm::Instruction::PtrToInt:
            if (!isSupportedLinearMemPtr(inst.getOperand(0)->getType())) {
              return false;
            }
            break;
          case llvm::Instruction::IntToPtr:
            if (!isSupportedLinearMemPtr(inst.getType())) {
              return false;
            }
            break;
          case llvm::Instruction::GetElementPtr:
            if (!isSupportedLinearMemPtr(inst.getType())) {
              return false;
            }
            break;
          case llvm::Instruction::Load: {
            auto* ld = llvm::cast<llvm::LoadInst>(&inst);
            if (ld->isAtomic() || ld->isVolatile()) {
              return false;
            }
            const llvm::Value* ptr = ld->getPointerOperand();
            unsigned as = ld->getPointerAddressSpace();
            if (as == kGlobalAddrSpace) {
              auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ptr);
              if (!gv) {
                return false;
              }
              if (auto it = state.regionLocalGlobals.find(gv);
                  it != state.regionLocalGlobals.end()) {
                if (ld->getType() !=
                    state.toLLVMType(state.wasmFunc->getLocalType(it->second))) {
                  return false;
                }
              } else if (state.globalVarToName.contains(gv)) {
                auto* g =
                  state.wasmModule->getGlobal(state.globalVarToName.at(gv));
                if (ld->getType() != state.toLLVMType(g->type)) {
                  return false;
                }
              } else {
                return false;
              }
            } else if (isSupportedLinearMemPtr(ptr->getType())) {
              if (!isSupportedLoadStoreType(ld->getType())) {
                return false;
              }
            } else {
              return false;
            }
            break;
          }
          case llvm::Instruction::Store: {
            auto* st = llvm::cast<llvm::StoreInst>(&inst);
            if (st->isAtomic() || st->isVolatile()) {
              return false;
            }
            const llvm::Value* ptr = st->getPointerOperand();
            unsigned as = st->getPointerAddressSpace();
            if (as == kGlobalAddrSpace) {
              auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ptr);
              if (!gv) {
                return false;
              }
              if (auto it = state.regionLocalGlobals.find(gv);
                  it != state.regionLocalGlobals.end()) {
                if (st->getValueOperand()->getType() !=
                    state.toLLVMType(state.wasmFunc->getLocalType(it->second))) {
                  return false;
                }
              } else if (state.globalVarToName.contains(gv)) {
                auto* g =
                  state.wasmModule->getGlobal(state.globalVarToName.at(gv));
                if (st->getValueOperand()->getType() !=
                    state.toLLVMType(g->type)) {
                  return false;
                }
              } else {
                return false;
              }
            } else if (isSupportedLinearMemPtr(ptr->getType())) {
              if (!isSupportedLoadStoreType(st->getValueOperand()->getType())) {
                return false;
              }
            } else {
              return false;
            }
            break;
          }
          case llvm::Instruction::ExtractValue: {
            auto* ev = llvm::cast<llvm::ExtractValueInst>(&inst);
            if (!isSupportedTupleStruct(ev->getAggregateOperand()->getType()) ||
                ev->getNumIndices() != 1) {
              return false;
            }
            break;
          }
          case llvm::Instruction::InsertValue: {
            auto* iv = llvm::cast<llvm::InsertValueInst>(&inst);
            if (!isSupportedTupleStruct(iv->getType()) ||
                iv->getNumIndices() != 1) {
              return false;
            }
            break;
          }
          case llvm::Instruction::Call: {
            auto* call = llvm::cast<llvm::CallInst>(&inst);
            auto* callee = call->getCalledFunction();
            if (!callee) {
              return false;
            }
            if (auto it = state.opaqueOps.find(callee);
                it != state.opaqueOps.end()) {
              if (it->second.kind == OpaqueOpKind::CheckMem) {
                if (!llvm::isa<llvm::ConstantInt>(call->getArgOperand(1)) ||
                    !llvm::isa<llvm::ConstantInt>(call->getArgOperand(2))) {
                  return false;
                }
              }
              break;
            }
            if (auto id = callee->getIntrinsicID();
                id != llvm::Intrinsic::not_intrinsic &&
                isSupportedIntrinsic(id, call)) {
              break;
            }
            return false;
          }
          default:
            return false;
        }

        // Check operands (skip basic block, callee, metadata, and direct global
        // variable operands already validated above).
        for (const auto& op : inst.operands()) {
          const llvm::Value* v = op.get();
          if (llvm::isa<llvm::BasicBlock>(v) || llvm::isa<llvm::Function>(v) ||
              llvm::isa<llvm::MetadataAsValue>(v)) {
            continue;
          }
          // Disallow ptr addrspace(9) anywhere except direct Load/Store ptr.
          if (auto* pt = llvm::dyn_cast<llvm::PointerType>(v->getType());
              pt && pt->getAddressSpace() == kGlobalAddrSpace) {
            if (!llvm::isa<llvm::LoadInst>(&inst) &&
                !llvm::isa<llvm::StoreInst>(&inst)) {
              return false;
            }
            continue;
          }
          if (!isValueSupported(v)) {
            return false;
          }
        }
      }
    }
    return true;
  }

  // Step 2: Monotone fixed-point Binaryen Type recovery via LUBFinder for
  // non-integral reference pointers and tuple structs containing references.
  // Returns false if the fixed point fails to converge within the bound.
  bool recoverTypes() {
    auto* F = state.llvmFunc;
    for (const auto& arg : F->args()) {
      Type wt = state.wasmFunc->getLocalType(argLocalIndex(&arg));
      if (isSupportedRefPtr(arg.getType())) {
        recoveredTypes[&arg] = wt;
      }
    }

    auto setRefType = [&](const llvm::Value* v, Type t) -> bool {
      if (t == Type::unreachable) {
        return false;
      }
      auto it = recoveredTypes.find(v);
      if (it == recoveredTypes.end() || it->second != t) {
        recoveredTypes[v] = t;
        return true;
      }
      return false;
    };

    auto setStructTypes = [&](const llvm::Value* v,
                              const std::vector<Type>& elems) -> bool {
      auto it = recoveredStructTypes.find(v);
      if (it == recoveredStructTypes.end() || it->second != elems) {
        recoveredStructTypes[v] = elems;
        return true;
      }
      return false;
    };

    // Seed direct producers (global loads & opaque calls with fixed types).
    for (const auto* bb : rpoBlocks) {
      for (const auto& inst : *bb) {
        if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          if (ld->getPointerAddressSpace() == kGlobalAddrSpace &&
              isSupportedRefPtr(ld->getType())) {
            auto* gv = llvm::cast<llvm::GlobalVariable>(ld->getPointerOperand());
            if (auto it = state.regionLocalGlobals.find(gv);
                it != state.regionLocalGlobals.end()) {
              setRefType(ld, state.wasmFunc->getLocalType(it->second));
            } else {
              Name gName = state.globalVarToName.at(gv);
              setRefType(ld, state.wasmModule->getGlobal(gName)->type);
            }
          }
          continue;
        }
        if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
          auto* callee = call->getCalledFunction();
          auto opIt = state.opaqueOps.find(callee);
          if (opIt != state.opaqueOps.end()) {
            Type resTy = opIt->second.resultType;
            if (isSupportedRefPtr(call->getType()) && resTy.isRef()) {
              setRefType(call, resTy);
            } else if (auto* st = llvm::dyn_cast<llvm::StructType>(call->getType());
                       st && resTy.isTuple()) {
              std::vector<Type> elems;
              elems.reserve(resTy.size());
              for (Type e : resTy) {
                elems.push_back(e);
              }
              setStructTypes(call, elems);
            }
          } else if (isOverflowIntrinsicCall(call)) {
            auto* st = llvm::cast<llvm::StructType>(call->getType());
            setStructTypes(call, {llvmValToWasmType(st->getElementType(0)), Type::i32});
          }
        }
      }
    }

    // Fixed-point propagation through PHIs, Selects, Freezes, Insert/Extract,
    // and operand-refined GC ops.
    bool changed = true;
    for (unsigned iter = 0; changed && iter < 64; ++iter) {
      changed = false;
      for (const auto* bb : rpoBlocks) {
        for (const auto& inst : *bb) {
          if (isSupportedRefPtr(inst.getType())) {
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
              LUBFinder lub;
              for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
                const llvm::Value* in = phi->getIncomingValue(i);
                if (llvm::isa<llvm::UndefValue>(in)) {
                  continue;
                }
                Type t = getRecoveredType(in);
                if (t != Type::unreachable) {
                  lub.note(t);
                }
              }
              if (lub.noted()) {
                changed |= setRefType(phi, lub.getLUB());
              }
            } else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
              LUBFinder lub;
              for (const llvm::Value* arm :
                   {sel->getTrueValue(), sel->getFalseValue()}) {
                if (llvm::isa<llvm::UndefValue>(arm)) {
                  continue;
                }
                Type t = getRecoveredType(arm);
                if (t != Type::unreachable) {
                  lub.note(t);
                }
              }
              if (lub.noted()) {
                changed |= setRefType(sel, lub.getLUB());
              }
            } else if (auto* fr = llvm::dyn_cast<llvm::FreezeInst>(&inst)) {
              Type opTy = getRecoveredType(fr->getOperand(0));
              if (opTy == Type::unreachable) {
                opTy = Type(bottomHeapTypeForRefAddrSpace(
                              fr->getType()->getPointerAddressSpace()),
                            Nullable);
              }
              changed |= setRefType(fr, opTy);
            } else if (llvm::isa<llvm::BitCastInst>(&inst)) {
              changed |= setRefType(&inst, getRecoveredType(inst.getOperand(0)));
            } else if (auto* ev = llvm::dyn_cast<llvm::ExtractValueInst>(&inst)) {
              Type t = getRecoveredTupleElemType(ev->getAggregateOperand(),
                                                 ev->getIndices()[0]);
              changed |= setRefType(ev, t);
            } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
              auto opIt = state.opaqueOps.find(call->getCalledFunction());
              if (opIt != state.opaqueOps.end()) {
                const auto& info = opIt->second;
                if (info.kind == OpaqueOpKind::StructGet) {
                  Type rTy = getRecoveredType(call->getArgOperand(0));
                  if (rTy.isRef() && !rTy.isBottomRef() &&
                      HeapType::isSubType(rTy.getHeapType(), info.heapType)) {
                    Type fieldTy =
                      rTy.getHeapType().getStruct().fields[info.fieldIdx].type;
                    if (fieldTy.isRef()) {
                      changed |= setRefType(call, fieldTy);
                    }
                  } else if (rTy.isBottomRef() && info.resultType.isRef()) {
                    changed |= setRefType(
                      call,
                      Type(info.resultType.getHeapType().getBottom(), NonNullable));
                  }
                } else if (info.kind == OpaqueOpKind::ArrayGet) {
                  Type rTy = getRecoveredType(call->getArgOperand(0));
                  if (rTy.isRef() && !rTy.isBottomRef() &&
                      HeapType::isSubType(rTy.getHeapType(), info.heapType)) {
                    Type elemTy = rTy.getHeapType().getArray().element.type;
                    if (elemTy.isRef()) {
                      changed |= setRefType(call, elemTy);
                    }
                  } else if (rTy.isBottomRef() && info.resultType.isRef()) {
                    changed |= setRefType(
                      call,
                      Type(info.resultType.getHeapType().getBottom(), NonNullable));
                  }
                } else if (info.kind == OpaqueOpKind::RefGetDesc) {
                  Type rTy = getRecoveredType(call->getArgOperand(0));
                  if (rTy.isRef() && !rTy.isBottomRef() &&
                      HeapType::isSubType(rTy.getHeapType(), info.heapType)) {
                    if (auto desc = rTy.getHeapType().getDescriptorType()) {
                      changed |= setRefType(
                        call, Type(*desc, NonNullable, rTy.getExactness()));
                    }
                  } else if (rTy.isBottomRef()) {
                    changed |= setRefType(call, rTy.with(NonNullable));
                  }
                } else if (info.kind == OpaqueOpKind::RefAs) {
                  Type rTy = getRecoveredType(call->getArgOperand(0));
                  if (rTy.isRef()) {
                    if (info.refAsOp == RefAsNonNull) {
                      changed |= setRefType(call, rTy.with(NonNullable));
                    } else if (info.refAsOp == AnyConvertExtern ||
                               info.refAsOp == ExternConvertAny) {
                      changed |= setRefType(
                        call, info.resultType.with(rTy.getNullability()));
                    }
                  }
                } else if (info.kind == OpaqueOpKind::Publish) {
                  Type rTy = getRecoveredType(call->getArgOperand(0));
                  if (rTy.isRef()) {
                    changed |= setRefType(call, rTy);
                  }
                } else if (info.kind == OpaqueOpKind::StructRMW ||
                           info.kind == OpaqueOpKind::StructCmpxchg) {
                  Type rTy = getRecoveredType(call->getArgOperand(0));
                  if (rTy.isRef() && !rTy.isBottomRef() &&
                      HeapType::isSubType(rTy.getHeapType(), info.heapType)) {
                    Type fieldTy =
                      rTy.getHeapType().getStruct().fields[info.fieldIdx].type;
                    if (fieldTy.isRef()) {
                      changed |= setRefType(call, fieldTy);
                    }
                  }
                } else if (info.kind == OpaqueOpKind::ArrayRMW ||
                           info.kind == OpaqueOpKind::ArrayCmpxchg) {
                  Type rTy = getRecoveredType(call->getArgOperand(0));
                  if (rTy.isRef() && !rTy.isBottomRef() &&
                      HeapType::isSubType(rTy.getHeapType(), info.heapType)) {
                    Type elemTy = rTy.getHeapType().getArray().element.type;
                    if (elemTy.isRef()) {
                      changed |= setRefType(call, elemTy);
                    }
                  }
                } else if (info.kind == OpaqueOpKind::CallRef) {
                  const llvm::Value* tgt =
                    call->getArgOperand(call->arg_size() - 1);
                  Type tTy = getRecoveredType(tgt);
                  if (tTy.isRef() && !tTy.isBottomRef() &&
                      HeapType::isSubType(tTy.getHeapType(), info.heapType)) {
                    Type res = tTy.getHeapType().getSignature().results;
                    if (res.isRef()) {
                      changed |= setRefType(call, res);
                    }
                  }
                }
              }
            }
          } else if (auto* st = llvm::dyn_cast<llvm::StructType>(inst.getType())) {
            unsigned n = st->getNumElements();
            if (auto* iv = llvm::dyn_cast<llvm::InsertValueInst>(&inst)) {
              std::vector<Type> elems(n, Type::unreachable);
              for (unsigned i = 0; i < n; ++i) {
                elems[i] = getRecoveredTupleElemType(iv->getAggregateOperand(), i);
              }
              unsigned idx = iv->getIndices()[0];
              elems[idx] = getRecoveredType(iv->getInsertedValueOperand());
              changed |= setStructTypes(iv, elems);
            } else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
              std::vector<Type> elems(n, Type::unreachable);
              for (unsigned i = 0; i < n; ++i) {
                if (!isSupportedRefPtr(st->getElementType(i))) {
                  elems[i] = llvmValToWasmType(st->getElementType(i));
                  continue;
                }
                LUBFinder lub;
                for (unsigned k = 0; k < phi->getNumIncomingValues(); ++k) {
                  const llvm::Value* in = phi->getIncomingValue(k);
                  if (llvm::isa<llvm::UndefValue>(in)) {
                    continue;
                  }
                  Type t = getRecoveredTupleElemType(in, i);
                  if (t != Type::unreachable) {
                    lub.note(t);
                  }
                }
                if (lub.noted()) {
                  elems[i] = lub.getLUB();
                }
              }
              changed |= setStructTypes(phi, elems);
            } else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
              std::vector<Type> elems(n, Type::unreachable);
              for (unsigned i = 0; i < n; ++i) {
                if (!isSupportedRefPtr(st->getElementType(i))) {
                  elems[i] = llvmValToWasmType(st->getElementType(i));
                  continue;
                }
                LUBFinder lub;
                for (const llvm::Value* arm :
                     {sel->getTrueValue(), sel->getFalseValue()}) {
                  if (llvm::isa<llvm::UndefValue>(arm)) {
                    continue;
                  }
                  Type t = getRecoveredTupleElemType(arm, i);
                  if (t != Type::unreachable) {
                    lub.note(t);
                  }
                }
                if (lub.noted()) {
                  elems[i] = lub.getLUB();
                }
              }
              changed |= setStructTypes(sel, elems);
            } else if (llvm::isa<llvm::FreezeInst>(&inst)) {
              std::vector<Type> elems(n, Type::unreachable);
              for (unsigned i = 0; i < n; ++i) {
                Type et = getRecoveredTupleElemType(inst.getOperand(0), i);
                if (et == Type::unreachable &&
                    isSupportedRefPtr(st->getElementType(i))) {
                  et = Type(bottomHeapTypeForRefAddrSpace(
                              st->getElementType(i)->getPointerAddressSpace()),
                            Nullable);
                }
                elems[i] = et;
              }
              changed |= setStructTypes(&inst, elems);
            }
          }
        }
      }
    }
    return !changed;
  }

  // Defensive subtype check for every reference-consuming site. If LLVM's
  // transforms ever widened a ref type beyond what Wasm validation permits,
  // bail out safely and keep the original Binaryen function untouched.
  bool verifyRefTypes() const {
    auto checkSub = [&](const llvm::Value* v, Type expected) -> bool {
      if (!expected.isRef()) {
        return true;
      }
      if (llvm::isa<llvm::UndefValue>(v)) {
        return true;
      }
      Type actual = getEffectiveWasmType(v);
      if (actual == Type::unreachable) {
        return false;
      }
      // Match sanitizeLocalType: if !hasGC(), non-param locals widen to top
      // nullable, so check against sanitized local type when needed.
      if (llvm::isa<llvm::Instruction>(v) &&
          !inlinedInsts.contains(llvm::cast<llvm::Instruction>(v)) &&
          !getImmutableGlobalLoad(v)) {
        actual = sanitizeLocalType(actual);
      }
      return Type::isSubType(actual, expected);
    };

    auto checkTupleSub = [&](const llvm::Value* agg, Type expected) -> bool {
      if (!expected.isTuple()) {
        return checkSub(agg, expected);
      }
      if (llvm::isa<llvm::UndefValue>(agg)) {
        return true;
      }
      auto* st = llvm::cast<llvm::StructType>(agg->getType());
      for (unsigned i = 0; i < expected.size(); ++i) {
        if (!expected[i].isRef()) {
          continue;
        }
        if (auto* cs = llvm::dyn_cast<llvm::ConstantStruct>(agg);
            cs && llvm::isa<llvm::UndefValue>(cs->getOperand(i))) {
          continue;
        }
        Type actual = getRecoveredTupleElemType(agg, i);
        if (actual == Type::unreachable) {
          actual = Type(bottomHeapTypeForRefAddrSpace(
                          st->getElementType(i)->getPointerAddressSpace()),
                        Nullable);
        }
        actual = sanitizeLocalType(actual);
        if (!Type::isSubType(actual, expected[i])) {
          return false;
        }
      }
      return true;
    };

    auto checkTupleElemSub = [&](const llvm::Value* agg,
                                 unsigned idx,
                                 Type expected) -> bool {
      if (!expected.isRef()) {
        return true;
      }
      if (llvm::isa<llvm::UndefValue>(agg)) {
        return true;
      }
      if (auto* cs = llvm::dyn_cast<llvm::ConstantStruct>(agg);
          cs && llvm::isa<llvm::UndefValue>(cs->getOperand(idx))) {
        return true;
      }
      auto* st = llvm::cast<llvm::StructType>(agg->getType());
      Type actual = getRecoveredTupleElemType(agg, idx);
      if (actual == Type::unreachable) {
        actual = Type(bottomHeapTypeForRefAddrSpace(
                        st->getElementType(idx)->getPointerAddressSpace()),
                      Nullable);
      }
      actual = sanitizeLocalType(actual);
      return Type::isSubType(actual, expected);
    };

    auto getEffectiveTupleElemType = [&](const llvm::Value* agg,
                                         unsigned idx) -> Type {
      auto* st = llvm::cast<llvm::StructType>(agg->getType());
      Type t = getRecoveredTupleElemType(agg, idx);
      if (t == Type::unreachable && isSupportedRefPtr(st->getElementType(idx))) {
        t = Type(bottomHeapTypeForRefAddrSpace(
                   st->getElementType(idx)->getPointerAddressSpace()),
                 Nullable);
      }
      return t;
    };

    for (const auto* bb : rpoBlocks) {
      for (const auto& inst : *bb) {
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
          if (isSupportedRefPtr(phi->getType())) {
            Type dstTy = sanitizeLocalType(getEffectiveWasmType(phi));
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
              if (!checkSub(phi->getIncomingValue(i), dstTy)) {
                return false;
              }
            }
          } else if (auto* st = llvm::dyn_cast<llvm::StructType>(phi->getType())) {
            for (unsigned elemIdx = 0; elemIdx < st->getNumElements();
                 ++elemIdx) {
              if (!isSupportedRefPtr(st->getElementType(elemIdx))) {
                continue;
              }
              Type dstTy =
                sanitizeLocalType(getEffectiveTupleElemType(phi, elemIdx));
              for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
                if (!checkTupleElemSub(
                      phi->getIncomingValue(i), elemIdx, dstTy)) {
                  return false;
                }
              }
            }
          }
          continue;
        }
        if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
          if (isSupportedRefPtr(sel->getType())) {
            Type dstTy = getEffectiveWasmType(sel);
            if (!inlinedInsts.contains(sel)) {
              dstTy = sanitizeLocalType(dstTy);
            }
            if (!checkSub(sel->getTrueValue(), dstTy) ||
                !checkSub(sel->getFalseValue(), dstTy)) {
              return false;
            }
          } else if (auto* st = llvm::dyn_cast<llvm::StructType>(sel->getType())) {
            for (unsigned elemIdx = 0; elemIdx < st->getNumElements();
                 ++elemIdx) {
              if (!isSupportedRefPtr(st->getElementType(elemIdx))) {
                continue;
              }
              Type dstTy =
                sanitizeLocalType(getEffectiveTupleElemType(sel, elemIdx));
              if (!checkTupleElemSub(sel->getTrueValue(), elemIdx, dstTy) ||
                  !checkTupleElemSub(sel->getFalseValue(), elemIdx, dstTy)) {
                return false;
              }
            }
          }
          continue;
        }
        if (auto* iv = llvm::dyn_cast<llvm::InsertValueInst>(&inst)) {
          auto* st = llvm::cast<llvm::StructType>(iv->getType());
          unsigned insertIdx = iv->getIndices()[0];
          for (unsigned elemIdx = 0; elemIdx < st->getNumElements();
               ++elemIdx) {
            if (!isSupportedRefPtr(st->getElementType(elemIdx))) {
              continue;
            }
            Type dstTy =
              sanitizeLocalType(getEffectiveTupleElemType(iv, elemIdx));
            if (elemIdx == insertIdx) {
              if (!checkSub(iv->getInsertedValueOperand(), dstTy)) {
                return false;
              }
            } else if (!checkTupleElemSub(
                         iv->getAggregateOperand(), elemIdx, dstTy)) {
              return false;
            }
          }
          continue;
        }
        if (llvm::isa<llvm::FreezeInst>(&inst) ||
            llvm::isa<llvm::BitCastInst>(&inst)) {
          if (isSupportedRefPtr(inst.getType())) {
            Type dstTy = getEffectiveWasmType(&inst);
            if (!inlinedInsts.contains(&inst)) {
              dstTy = sanitizeLocalType(dstTy);
            }
            if (!checkSub(inst.getOperand(0), dstTy)) {
              return false;
            }
          } else if (auto* st =
                       llvm::dyn_cast<llvm::StructType>(inst.getType())) {
            for (unsigned elemIdx = 0; elemIdx < st->getNumElements();
                 ++elemIdx) {
              if (!isSupportedRefPtr(st->getElementType(elemIdx))) {
                continue;
              }
              Type dstTy =
                sanitizeLocalType(getEffectiveTupleElemType(&inst, elemIdx));
              if (!checkTupleElemSub(inst.getOperand(0), elemIdx, dstTy)) {
                return false;
              }
            }
          }
          continue;
        }
        if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
          if (ret->getReturnValue()) {
            if (!checkTupleSub(ret->getReturnValue(), expectedResultType())) {
              return false;
            }
          }
          continue;
        }
        if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          if (st->getPointerAddressSpace() == kGlobalAddrSpace) {
            auto* gv = llvm::cast<llvm::GlobalVariable>(st->getPointerOperand());
            Type targetTy;
            if (auto it = state.regionLocalGlobals.find(gv);
                it != state.regionLocalGlobals.end()) {
              targetTy = state.wasmFunc->getLocalType(it->second);
            } else {
              targetTy =
                state.wasmModule->getGlobal(state.globalVarToName.at(gv))->type;
            }
            if (!checkSub(st->getValueOperand(), targetTy)) {
              return false;
            }
          }
          continue;
        }
        if (auto* icmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
          if (isSupportedRefPtr(icmp->getOperand(0)->getType())) {
            const llvm::Value* l = icmp->getOperand(0);
            const llvm::Value* r = icmp->getOperand(1);
            bool lNull = llvm::isa<llvm::ConstantPointerNull>(l);
            bool rNull = llvm::isa<llvm::ConstantPointerNull>(r);
            if (!lNull && !rNull) {
              unsigned as = l->getType()->getPointerAddressSpace();
              if (!state.wasmModule->features.hasGC()) {
                return false;
              }
              if (as != kRefAnyAS && as != kRefAnyAS + kSharedRefOffset) {
                return false;
              }
              Shareability share =
                isSharedRefAddrSpace(as) ? Shared : Unshared;
              Type eqNull(HeapType(HeapType::eq).getBasic(share), Nullable);
              if (!checkSub(l, eqNull) || !checkSub(r, eqNull)) {
                return false;
              }
            }
          }
          continue;
        }
        auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (!call) {
          continue;
        }
        auto opIt = state.opaqueOps.find(call->getCalledFunction());
        if (opIt == state.opaqueOps.end()) {
          continue;
        }
        const auto& info = opIt->second;
        switch (info.kind) {
          case OpaqueOpKind::Call:
          case OpaqueOpKind::ReturnCall: {
            Signature sig = state.wasmModule->getFunction(info.name)->getSig();
            Index i = 0;
            for (Type p : sig.params) {
              if (!checkSub(call->getArgOperand(i++), p)) {
                return false;
              }
            }
            break;
          }
          case OpaqueOpKind::CallIndirect:
          case OpaqueOpKind::ReturnCallIndirect: {
            Signature sig = info.heapType.getSignature();
            Index i = 0;
            for (Type p : sig.params) {
              if (!checkSub(call->getArgOperand(i++), p)) {
                return false;
              }
            }
            break;
          }
          case OpaqueOpKind::CallRef:
          case OpaqueOpKind::ReturnCallRef: {
            Signature sig = info.heapType.getSignature();
            Index i = 0;
            for (Type p : sig.params) {
              if (!checkSub(call->getArgOperand(i++), p)) {
                return false;
              }
            }
            if (!checkSub(call->getArgOperand(i), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          }
          case OpaqueOpKind::Throw: {
            Tag* tag = state.wasmModule->getTag(info.name);
            Index i = 0;
            for (Type p : tag->params()) {
              if (!checkSub(call->getArgOperand(i++), p)) {
                return false;
              }
            }
            break;
          }
          case OpaqueOpKind::ThrowRef: {
            unsigned as = call->getArgOperand(0)->getType()->getPointerAddressSpace();
            Shareability share = isSharedRefAddrSpace(as) ? Shared : Unshared;
            if (!checkSub(call->getArgOperand(0),
                          Type(HeapType(HeapType::exn).getBasic(share), Nullable))) {
              return false;
            }
            break;
          }
          case OpaqueOpKind::RegionBr:
          case OpaqueOpKind::RegionFuncReturn: {
            if (info.targetType.isTuple()) {
              Index i = 0;
              for (Type elem : info.targetType) {
                if (!checkSub(call->getArgOperand(i++), elem)) {
                  return false;
                }
              }
            } else if (info.targetType.isConcrete()) {
              if (!checkSub(call->getArgOperand(0), info.targetType)) {
                return false;
              }
            }
            break;
          }
          case OpaqueOpKind::RefAs: {
            if (info.refAsOp == AnyConvertExtern) {
              Shareability share = info.resultType.getHeapType().getShared();
              if (!checkSub(call->getArgOperand(0),
                            Type(HeapType(HeapType::ext).getBasic(share), Nullable))) {
                return false;
              }
            } else if (info.refAsOp == ExternConvertAny) {
              Shareability share = info.resultType.getHeapType().getShared();
              if (!checkSub(call->getArgOperand(0),
                            Type(HeapType(HeapType::any).getBasic(share), Nullable))) {
                return false;
              }
            }
            break;
          }
          case OpaqueOpKind::I31Get:
            if (!checkSub(call->getArgOperand(0),
                          Type(HeapType(HeapType::i31).getBasic(info.share), Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::RefTest:
          case OpaqueOpKind::RefCast:
          case OpaqueOpKind::RefTestDescEq: {
            Type refTy = getEffectiveWasmType(call->getArgOperand(0));
            if (!refTy.isRef() || !refTy.isCastable() ||
                refTy.getHeapType().getTop() !=
                  info.targetType.getHeapType().getTop()) {
              return false;
            }
            if (info.hasDesc) {
              const llvm::Value* descVal = call->getArgOperand(1);
              if (!llvm::isa<llvm::UndefValue>(descVal)) {
                Type dTy = getEffectiveWasmType(descVal);
                if (!dTy.isRef()) {
                  return false;
                }
                if (!dTy.isBottomRef()) {
                  auto described = dTy.getHeapType().getDescribedType();
                  if (!described ||
                      *described != info.targetType.getHeapType() ||
                      dTy.getExactness() != info.targetType.getExactness()) {
                    return false;
                  }
                }
              }
            }
            break;
          }
          case OpaqueOpKind::RefGetDesc:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::StructNew: {
            const auto& fields = info.heapType.getStruct().fields;
            unsigned argIdx = 0;
            if (!info.isWithDefault) {
              for (const auto& f : fields) {
                if (!checkSub(call->getArgOperand(argIdx++), f.type)) {
                  return false;
                }
              }
            }
            if (info.hasDesc) {
              auto descHT = info.heapType.getDescriptorType();
              if (!descHT ||
                  !checkSub(call->getArgOperand(argIdx),
                            Type(*descHT, Nullable, Exact))) {
                return false;
              }
            }
            break;
          }
          case OpaqueOpKind::StructGet:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::StructSet:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(1),
                          info.heapType.getStruct().fields[info.fieldIdx].type)) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayNew:
            if (!info.isWithDefault &&
                !checkSub(call->getArgOperand(0),
                          info.heapType.getArray().element.type)) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayNewFixed: {
            Type elemTy = info.heapType.getArray().element.type;
            for (unsigned i = 0; i < call->arg_size(); ++i) {
              if (!checkSub(call->getArgOperand(i), elemTy)) {
                return false;
              }
            }
            break;
          }
          case OpaqueOpKind::ArrayGet:
          case OpaqueOpKind::ArrayLoad:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::ArraySet:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(2),
                          info.heapType.getArray().element.type)) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayStore:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayLen:
            if (!checkSub(call->getArgOperand(0),
                          Type(HeapType(HeapType::array).getBasic(info.share), Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayCopy:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(2),
                          Type(info.secondaryHeapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayFill:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(2),
                          info.heapType.getArray().element.type)) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayInitData:
          case OpaqueOpKind::ArrayInitElem:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::TableSet:
            if (!checkSub(call->getArgOperand(1),
                          state.wasmModule->getTable(info.name)->type)) {
              return false;
            }
            break;
          case OpaqueOpKind::TableGrow:
            if (!checkSub(call->getArgOperand(0),
                          state.wasmModule->getTable(info.name)->type)) {
              return false;
            }
            break;
          case OpaqueOpKind::TableFill:
            if (!checkSub(call->getArgOperand(1),
                          state.wasmModule->getTable(info.name)->type)) {
              return false;
            }
            break;
          case OpaqueOpKind::StringNew:
            if (info.stringNewOp != StringNewFromCodePoint &&
                !checkSub(call->getArgOperand(0), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::StringMeasure:
          case OpaqueOpKind::StringWTF16Get:
          case OpaqueOpKind::StringSliceWTF:
          case OpaqueOpKind::StringTest:
            if (!checkSub(call->getArgOperand(0),
                          Type(HeapTypes::ext.getBasic(info.share), Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::StringEncode:
            if (!checkSub(call->getArgOperand(0),
                          Type(HeapTypes::ext.getBasic(info.share), Nullable)) ||
                !checkSub(call->getArgOperand(1), Type(info.heapType, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::StringConcat:
          case OpaqueOpKind::StringEq:
            if (!checkSub(call->getArgOperand(0),
                          Type(HeapTypes::ext.getBasic(info.share), Nullable)) ||
                !checkSub(call->getArgOperand(1),
                          Type(HeapTypes::ext.getBasic(info.share), Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::StructRMW:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(1),
                          info.heapType.getStruct().fields[info.fieldIdx].type)) {
              return false;
            }
            break;
          case OpaqueOpKind::StructCmpxchg:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(1),
                          info.heapType.getStruct().fields[info.fieldIdx].type) ||
                !checkSub(call->getArgOperand(2),
                          info.heapType.getStruct().fields[info.fieldIdx].type)) {
              return false;
            }
            break;
          case OpaqueOpKind::StructWait:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(1),
                          Type(HeapTypes::sharedWaitqueue, Nullable)) ||
                (info.targetType.isRef() &&
                 !checkSub(call->getArgOperand(2), info.targetType))) {
              return false;
            }
            break;
          case OpaqueOpKind::WaitqueueNotify:
            if (!checkSub(call->getArgOperand(0),
                          Type(HeapTypes::sharedWaitqueue, Nullable))) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayRMW:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(2),
                          info.heapType.getArray().element.type)) {
              return false;
            }
            break;
          case OpaqueOpKind::ArrayCmpxchg:
            if (!checkSub(call->getArgOperand(0), Type(info.heapType, Nullable)) ||
                !checkSub(call->getArgOperand(2),
                          info.heapType.getArray().element.type) ||
                !checkSub(call->getArgOperand(3),
                          info.heapType.getArray().element.type)) {
              return false;
            }
            break;
          default:
            break;
        }
      }
    }
    return true;
  }

  // ---- Integer Bitwidth Legalization Helpers (Always-Zero-Extended) ----

  Expression* makeIntConst(unsigned width, uint64_t val) {
    if (width <= 32) {
      return builder.makeConst(Literal(static_cast<uint32_t>(val)));
    }
    return builder.makeConst(Literal(val));
  }

  Expression* maskToWidth(Expression* expr, unsigned width) {
    if (width == 32 || width == 64) {
      return expr;
    }
    uint64_t mask = (uint64_t(1) << width) - 1;
    if (width < 32) {
      return builder.makeBinary(
        AndInt32, expr, builder.makeConst(Literal(static_cast<uint32_t>(mask))));
    }
    return builder.makeBinary(
      AndInt64, expr, builder.makeConst(Literal(mask)));
  }

  Expression* signExtendFromWidth(Expression* expr, unsigned width) {
    if (width == 32 || width == 64) {
      return expr;
    }
    bool hasSignExt = state.wasmModule->features.hasSignExt();
    if (width <= 32) {
      if (width == 1) {
        // Mask bit 0 first so callers passing unmasked i1 values (e.g. from
        // arithmetic overflow intrinsics) never corrupt the sign extension.
        return builder.makeBinary(
          SubInt32,
          builder.makeConst(Literal(int32_t(0))),
          builder.makeBinary(
            AndInt32, expr, builder.makeConst(Literal(int32_t(1)))));
      }
      if (width == 8 && hasSignExt) {
        return builder.makeUnary(ExtendS8Int32, expr);
      }
      if (width == 16 && hasSignExt) {
        return builder.makeUnary(ExtendS16Int32, expr);
      }
      uint32_t shift = 32 - width;
      return builder.makeBinary(
        ShrSInt32,
        builder.makeBinary(ShlInt32, expr, builder.makeConst(Literal(shift))),
        builder.makeConst(Literal(shift)));
    }
    uint64_t shift = 64 - width;
    return builder.makeBinary(
      ShrSInt64,
      builder.makeBinary(ShlInt64, expr, builder.makeConst(Literal(shift))),
      builder.makeConst(Literal(shift)));
  }

  Expression* adjustIntCarrier(Expression* expr,
                               unsigned srcWidth,
                               unsigned dstWidth) {
    bool src64 = srcWidth > 32;
    bool dst64 = dstWidth > 32;
    if (src64 && !dst64) {
      expr = builder.makeUnary(WrapInt64, expr);
    } else if (!src64 && dst64) {
      expr = builder.makeUnary(ExtendUInt32, expr);
    }
    return maskToWidth(expr, dstWidth);
  }

  // ---- GEP & Linear Memory Pointer Helpers ----

  Expression* lowerGEPOffset(const llvm::GEPOperator* gep) {
    unsigned as = gep->getPointerAddressSpace();
    unsigned memIdx = linearMemIndex(as);
    bool is64 = state.memories[memIdx]->is64();
    unsigned ptrW = is64 ? 64 : 32;

    const llvm::Value* basePtr = gep->getPointerOperand();
    Expression* acc = nullptr;
    if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(basePtr);
        !gv || !state.memGlobalToIdx.contains(gv)) {
      if (!llvm::isa<llvm::ConstantPointerNull>(basePtr)) {
        acc = getVal(basePtr);
      }
    }

    int64_t constOff = 0;
    auto gti = llvm::gep_type_begin(gep);
    auto gte = llvm::gep_type_end(gep);
    for (unsigned opIdx = 1; gti != gte; ++gti, ++opIdx) {
      const llvm::Value* idxVal = gep->getOperand(opIdx);
      if (auto* st = gti.getStructTypeOrNull()) {
        unsigned field = static_cast<unsigned>(
          llvm::cast<llvm::ConstantInt>(idxVal)->getZExtValue());
        constOff +=
          static_cast<int64_t>(dl.getStructLayout(st)->getElementOffset(field));
      } else {
        int64_t elemSize =
          static_cast<int64_t>(dl.getTypeAllocSize(gti.getIndexedType()));
        if (elemSize == 0) {
          continue;
        }
        if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
          constOff += ci->getSExtValue() * elemSize;
        } else {
          unsigned idxW = idxVal->getType()->getIntegerBitWidth();
          Expression* idxExpr = getVal(idxVal);
          if (idxW < ptrW) {
            idxExpr = signExtendFromWidth(idxExpr, idxW);
            if (idxW <= 32 && ptrW > 32) {
              idxExpr = builder.makeUnary(ExtendSInt32, idxExpr);
            }
          } else if (idxW > ptrW) {
            idxExpr = adjustIntCarrier(idxExpr, idxW, ptrW);
          }
          Expression* term =
            elemSize == 1
              ? idxExpr
              : static_cast<Expression*>(builder.makeBinary(
                  is64 ? MulInt64 : MulInt32,
                  idxExpr,
                  makeIntConst(ptrW, static_cast<uint64_t>(elemSize))));
          acc = acc ? static_cast<Expression*>(
                        builder.makeBinary(is64 ? AddInt64 : AddInt32, acc, term))
                    : term;
        }
      }
    }

    if (constOff != 0) {
      Expression* offConst =
        makeIntConst(ptrW, static_cast<uint64_t>(constOff));
      acc = acc ? static_cast<Expression*>(
                    builder.makeBinary(is64 ? AddInt64 : AddInt32, acc, offConst))
                : offConst;
    }
    return acc ? acc : makeIntConst(ptrW, 0);
  }

  // Decomposes a linear-memory pointer into (baseVal, constOffset) where
  // constOffset >= 0 was added via non-unsigned-wrapping GEPs/adds.
  struct DecomposedPtr {
    const llvm::Value* baseVal = nullptr; // nullptr means constant 0 base
    uint64_t constOffset = 0;
  };

  DecomposedPtr decomposeMemPtr(const llvm::Value* ptrVal,
                                unsigned memIdx) const {
    Memory* mem = state.memories[memIdx];
    bool is64 = mem->is64();
    uint64_t maxOff = is64 ? std::numeric_limits<uint64_t>::max()
                           : uint64_t(std::numeric_limits<uint32_t>::max());

    uint64_t totalOff = 0;
    const llvm::Value* cur = ptrVal;
    while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(cur)) {
      if (!gep->hasNoUnsignedWrap()) {
        break;
      }
      // Case 1: constant-offset GEP (e.g. gep nuw i8, %base, 16)
      llvm::APInt offAP(is64 ? 64 : 32, 0);
      if (gep->accumulateConstantOffset(dl, offAP)) {
        uint64_t c = offAP.getZExtValue();
        if (c > maxOff - totalOff) {
          break;
        }
        totalOff += c;
        cur = gep->getPointerOperand();
        continue;
      }
      // Case 2: gep nuw i8, @__byn.mem.m, %idx  (or %idx = add nuw %b, C)
      // Require %idx to match the memory address width so narrow signed GEP
      // indices (e.g. i8/i16) or mismatched i64 indices fall back to lowerGEP.
      if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(gep->getPointerOperand());
          gv && state.memGlobalToIdx.contains(gv) &&
          gep->getNumIndices() == 1 &&
          gep->getSourceElementType()->isIntegerTy(8) &&
          gep->getOperand(1)->getType()->isIntegerTy(is64 ? 64 : 32)) {
        const llvm::Value* idx = gep->getOperand(1);
        if (auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(idx);
            bo && bo->getOpcode() == llvm::Instruction::Add &&
            bo->hasNoUnsignedWrap()) {
          if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
            uint64_t c = ci->getZExtValue();
            const llvm::Value* innerBase = bo->getOperand(0);
            bool innerInlined =
              llvm::isa<llvm::Instruction>(innerBase) &&
              inlinedInsts.contains(llvm::cast<llvm::Instruction>(innerBase));
            if (c <= maxOff - totalOff && !innerInlined) {
              return DecomposedPtr{innerBase, totalOff + c};
            }
          }
        }
        bool idxInlined =
          llvm::isa<llvm::Instruction>(idx) &&
          inlinedInsts.contains(llvm::cast<llvm::Instruction>(idx));
        if (!idxInlined) {
          return DecomposedPtr{idx, totalOff};
        }
      }
      break;
    }

    if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(cur);
        gv && state.memGlobalToIdx.contains(gv)) {
      return DecomposedPtr{nullptr, totalOff};
    }
    if (llvm::isa<llvm::ConstantPointerNull>(cur)) {
      return DecomposedPtr{nullptr, totalOff};
    }
    return DecomposedPtr{cur, totalOff};
  }

  // ---- Value Reading ----

  // Returns the Wasm Global* if `v` is an LLVM LoadInst reading an immutable
  // scalar/ref Wasm global (addrspace 9). Such loads are rematerialized
  // directly as `global.get` at each use rather than spilled into a local,
  // avoiding local/tee bloat and non-nullable dominance breaks while still
  // letting LLVM CSE dependent operations (e.g. struct.get(global.get $g)).
  Global* getImmutableGlobalLoad(const llvm::Value* v) const {
    auto* ld = llvm::dyn_cast<llvm::LoadInst>(v);
    if (!ld || ld->getPointerAddressSpace() != kGlobalAddrSpace ||
        ld->getType()->isStructTy()) {
      return nullptr;
    }
    auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ld->getPointerOperand());
    if (!gv) {
      return nullptr;
    }
    auto it = state.globalVarToName.find(gv);
    if (it == state.globalVarToName.end()) {
      return nullptr;
    }
    Global* g = state.wasmModule->getGlobal(it->second);
    return (g && !g->mutable_ && !g->type.isTuple()) ? g : nullptr;
  }

  Index getReadLocal(const llvm::Value* v) const {
    if (auto* arg = llvm::dyn_cast<llvm::Argument>(v)) {
      return argLocalIndex(arg);
    }
    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(v)) {
      if (auto it = earlyIVPhiToOldLocal.find(phi);
          it != earlyIVPhiToOldLocal.end()) {
        return it->second;
      }
    }
    if (auto it = valueLocals.find(v); it != valueLocals.end()) {
      return it->second;
    }
    return kNoLocal;
  }

  Expression* getVal(const llvm::Value* v) {
    if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
      unsigned width = ci->getBitWidth();
      return makeIntConst(width, ci->getZExtValue());
    }
    if (auto* cfp = llvm::dyn_cast<llvm::ConstantFP>(v)) {
      if (cfp->getType()->isFloatTy()) {
        uint32_t bits = static_cast<uint32_t>(
          cfp->getValueAPF().bitcastToAPInt().getZExtValue());
        return builder.makeConst(Literal(bits).castToF32());
      }
      uint64_t bits = cfp->getValueAPF().bitcastToAPInt().getZExtValue();
      return builder.makeConst(Literal(bits).castToF64());
    }
    if (llvm::isa<llvm::UndefValue>(v)) {
      if (isSupportedRefPtr(v->getType())) {
        // Poison/undef reference (only reachable on UB paths; PHI/Select/
        // InsertValue handle undef specially before calling getVal).
        return builder.makeUnreachable();
      }
      Type wt = llvmValToWasmType(v->getType());
      return builder.makeConst(Literal::makeZero(wt));
    }
    if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(v)) {
      unsigned memIdx = state.memGlobalToIdx.at(gv);
      return makeIntConst(state.memories[memIdx]->is64() ? 64 : 32, 0);
    }
    if (auto* cpn = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      unsigned as = cpn->getType()->getAddressSpace();
      if (isRefAddrSpace(as)) {
        return builder.makeRefNull(bottomHeapTypeForRefAddrSpace(as));
      }
      unsigned memIdx = linearMemIndex(as);
      return makeIntConst(state.memories[memIdx]->is64() ? 64 : 32, 0);
    }
    if (v->getType()->isVectorTy() &&
        (llvm::isa<llvm::ConstantDataVector>(v) ||
         llvm::isa<llvm::ConstantVector>(v) ||
         llvm::isa<llvm::ConstantAggregateZero>(v))) {
      uint8_t bytes[16] = {};
      if (!llvm::isa<llvm::ConstantAggregateZero>(v) &&
          !llvm::isa<llvm::UndefValue>(v)) {
        auto* vt = llvm::cast<llvm::FixedVectorType>(v->getType());
        auto* c = llvm::cast<llvm::Constant>(v);
        unsigned lanes = vt->getNumElements();
        unsigned laneBytes = 16 / lanes;
        for (unsigned i = 0; i < lanes; ++i) {
          llvm::Constant* elem = c->getAggregateElement(i);
          uint64_t bits = 0;
          if (auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(elem)) {
            bits = ci->getZExtValue();
          } else if (auto* cfp =
                       llvm::dyn_cast_or_null<llvm::ConstantFP>(elem)) {
            bits = cfp->getValueAPF().bitcastToAPInt().getZExtValue();
          }
          for (unsigned b = 0; b < laneBytes; ++b) {
            bytes[i * laneBytes + b] =
              static_cast<uint8_t>((bits >> (b * 8)) & 0xFF);
          }
        }
      }
      return builder.makeConst(Literal(bytes));
    }
    if (auto* ce = llvm::dyn_cast<llvm::ConstantExpr>(v)) {
      if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(ce)) {
        return lowerGEPOffset(gep);
      }
      if (ce->getOpcode() == llvm::Instruction::BitCast) {
        auto* srcTy = ce->getOperand(0)->getType();
        auto* dstTy = ce->getType();
        Expression* inner = getVal(ce->getOperand(0));
        if (srcTy == dstTy ||
            (isSupportedLinearMemPtr(srcTy) && isSupportedLinearMemPtr(dstTy)) ||
            (isSupportedVec128Type(srcTy) && isSupportedVec128Type(dstTy))) {
          return inner;
        }
        if (srcTy->isFloatTy() && dstTy->isIntegerTy(32)) {
          return builder.makeUnary(ReinterpretFloat32, inner);
        }
        if (srcTy->isDoubleTy() && dstTy->isIntegerTy(64)) {
          return builder.makeUnary(ReinterpretFloat64, inner);
        }
        if (srcTy->isIntegerTy(32) && dstTy->isFloatTy()) {
          return builder.makeUnary(ReinterpretInt32, inner);
        }
        if (srcTy->isIntegerTy(64) && dstTy->isDoubleTy()) {
          return builder.makeUnary(ReinterpretInt64, inner);
        }
      }
      if (ce->getOpcode() == llvm::Instruction::PtrToInt ||
          ce->getOpcode() == llvm::Instruction::IntToPtr) {
        return adjustIntCarrier(getVal(ce->getOperand(0)),
                                llvmIntOrPtrWidth(ce->getOperand(0)->getType()),
                                llvmIntOrPtrWidth(ce->getType()));
      }
      WASM_UNREACHABLE("unexpected ConstantExpr");
    }
    if (auto* arg = llvm::dyn_cast<llvm::Argument>(v)) {
      Index idx = argLocalIndex(arg);
      return builder.makeLocalGet(idx, state.wasmFunc->getLocalType(idx));
    }
    if (Global* g = getImmutableGlobalLoad(v)) {
      return builder.makeGlobalGet(g->name, g->type);
    }
    if (auto* inst = llvm::dyn_cast<llvm::Instruction>(v)) {
      if (auto it = inlinedExprs.find(inst); it != inlinedExprs.end()) {
        Expression* expr = it->second;
        inlinedExprs.erase(it);
        return expr;
      }
    }
    Index loc = getReadLocal(v);
    assert(loc != kNoLocal);
    return builder.makeLocalGet(loc, getLocalType(loc));
  }

  // Returns true if element `idx` of a StructType value is statically undef/poison.
  bool isTupleElemUndef(const llvm::Value* agg, unsigned idx) const {
    if (llvm::isa<llvm::UndefValue>(agg)) {
      return true;
    }
    if (auto* cs = llvm::dyn_cast<llvm::ConstantStruct>(agg)) {
      return llvm::isa<llvm::UndefValue>(cs->getOperand(idx));
    }
    if (llvm::isa<llvm::ConstantAggregateZero>(agg)) {
      return false;
    }
    auto it = tupleElemLocals.find(agg);
    return it == tupleElemLocals.end() || it->second[idx] == kNoLocal;
  }

  Expression* getTupleElemVal(const llvm::Value* agg, unsigned idx) {
    auto* st = llvm::cast<llvm::StructType>(agg->getType());
    auto* elemTy = st->getElementType(idx);
    if (llvm::isa<llvm::ConstantAggregateZero>(agg)) {
      if (isSupportedRefPtr(elemTy)) {
        return builder.makeRefNull(
          bottomHeapTypeForRefAddrSpace(elemTy->getPointerAddressSpace()));
      }
      return builder.makeConst(Literal::makeZero(llvmValToWasmType(elemTy)));
    }
    if (auto* cs = llvm::dyn_cast<llvm::ConstantStruct>(agg)) {
      return getVal(cs->getOperand(idx));
    }
    if (llvm::isa<llvm::UndefValue>(agg)) {
      if (isSupportedRefPtr(elemTy)) {
        return builder.makeUnreachable();
      }
      return builder.makeConst(Literal::makeZero(llvmValToWasmType(elemTy)));
    }
    const auto& locs = tupleElemLocals.at(agg);
    Index loc = locs[idx];
    if (loc == kNoLocal) {
      if (isSupportedRefPtr(elemTy)) {
        return builder.makeUnreachable();
      }
      return builder.makeConst(Literal::makeZero(llvmValToWasmType(elemTy)));
    }
    return builder.makeLocalGet(loc, getLocalType(loc));
  }

  Index materialize(Expression* expr, Type ty, Block* targetBlock) {
    Index loc = allocLocal(ty);
    targetBlock->list.push_back(builder.makeLocalSet(loc, expr));
    return loc;
  }

  // ---- Overflow & Saturating Intrinsic Helpers ----

  void emitOverflowIntrinsic(unsigned width,
                             Index aLoc,
                             Index bLoc,
                             llvm::Intrinsic::ID id,
                             Block* outBlock,
                             Index valLoc,
                             Index flagLoc) {
    bool is64 = width > 32;
    Type wt = is64 ? Type::i64 : Type::i32;

    auto getA = [&]() { return builder.makeLocalGet(aLoc, wt); };
    auto getB = [&]() { return builder.makeLocalGet(bLoc, wt); };

    switch (id) {
      case llvm::Intrinsic::uadd_with_overflow: {
        Expression* sum =
          maskToWidth(builder.makeBinary(is64 ? AddInt64 : AddInt32, getA(), getB()),
                      width);
        outBlock->list.push_back(builder.makeLocalSet(valLoc, sum));
        Expression* ov = builder.makeBinary(
          is64 ? LtUInt64 : LtUInt32, builder.makeLocalGet(valLoc, wt), getA());
        outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        return;
      }
      case llvm::Intrinsic::usub_with_overflow: {
        Expression* diff =
          maskToWidth(builder.makeBinary(is64 ? SubInt64 : SubInt32, getA(), getB()),
                      width);
        outBlock->list.push_back(builder.makeLocalSet(valLoc, diff));
        Expression* ov =
          builder.makeBinary(is64 ? LtUInt64 : LtUInt32, getA(), getB());
        outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        return;
      }
      case llvm::Intrinsic::sadd_with_overflow: {
        Index saLoc = materialize(signExtendFromWidth(getA(), width), wt, outBlock);
        Index sbLoc = materialize(signExtendFromWidth(getB(), width), wt, outBlock);
        Index sLoc = materialize(
          signExtendFromWidth(
            builder.makeBinary(is64 ? AddInt64 : AddInt32,
                               builder.makeLocalGet(saLoc, wt),
                               builder.makeLocalGet(sbLoc, wt)),
            width),
          wt,
          outBlock);
        outBlock->list.push_back(builder.makeLocalSet(
          valLoc, maskToWidth(builder.makeLocalGet(sLoc, wt), width)));
        Expression* x1 = builder.makeBinary(is64 ? XorInt64 : XorInt32,
                                            builder.makeLocalGet(sLoc, wt),
                                            builder.makeLocalGet(saLoc, wt));
        Expression* x2 = builder.makeBinary(is64 ? XorInt64 : XorInt32,
                                            builder.makeLocalGet(sLoc, wt),
                                            builder.makeLocalGet(sbLoc, wt));
        Expression* ov = builder.makeBinary(
          is64 ? LtSInt64 : LtSInt32,
          builder.makeBinary(is64 ? AndInt64 : AndInt32, x1, x2),
          makeIntConst(width, 0));
        outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        return;
      }
      case llvm::Intrinsic::ssub_with_overflow: {
        Index saLoc = materialize(signExtendFromWidth(getA(), width), wt, outBlock);
        Index sbLoc = materialize(signExtendFromWidth(getB(), width), wt, outBlock);
        Index dLoc = materialize(
          signExtendFromWidth(
            builder.makeBinary(is64 ? SubInt64 : SubInt32,
                               builder.makeLocalGet(saLoc, wt),
                               builder.makeLocalGet(sbLoc, wt)),
            width),
          wt,
          outBlock);
        outBlock->list.push_back(builder.makeLocalSet(
          valLoc, maskToWidth(builder.makeLocalGet(dLoc, wt), width)));
        Expression* x1 = builder.makeBinary(is64 ? XorInt64 : XorInt32,
                                            builder.makeLocalGet(saLoc, wt),
                                            builder.makeLocalGet(sbLoc, wt));
        Expression* x2 = builder.makeBinary(is64 ? XorInt64 : XorInt32,
                                            builder.makeLocalGet(saLoc, wt),
                                            builder.makeLocalGet(dLoc, wt));
        Expression* ov = builder.makeBinary(
          is64 ? LtSInt64 : LtSInt32,
          builder.makeBinary(is64 ? AndInt64 : AndInt32, x1, x2),
          makeIntConst(width, 0));
        outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        return;
      }
      case llvm::Intrinsic::umul_with_overflow: {
        if (width <= 32) {
          Expression* a64 = builder.makeUnary(ExtendUInt32, getA());
          Expression* b64 = builder.makeUnary(ExtendUInt32, getB());
          Index p64Loc = materialize(
            builder.makeBinary(MulInt64, a64, b64), Type::i64, outBlock);
          outBlock->list.push_back(builder.makeLocalSet(
            valLoc,
            maskToWidth(
              builder.makeUnary(WrapInt64,
                                builder.makeLocalGet(p64Loc, Type::i64)),
              width)));
          Expression* hi = builder.makeBinary(
            ShrUInt64,
            builder.makeLocalGet(p64Loc, Type::i64),
            builder.makeConst(Literal(static_cast<uint64_t>(width))));
          Expression* ov = builder.makeBinary(
            NeInt64, hi, builder.makeConst(Literal(uint64_t(0))));
          outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        } else {
          Index p64Loc = materialize(
            builder.makeBinary(MulInt64, getA(), getB()), Type::i64, outBlock);
          outBlock->list.push_back(builder.makeLocalSet(
            valLoc, maskToWidth(builder.makeLocalGet(p64Loc, Type::i64), width)));
          Expression* bIsZero = builder.makeUnary(EqZInt64, getB());
          Expression* safeB = builder.makeSelect(
            bIsZero, builder.makeConst(Literal(uint64_t(1))), getB());
          Expression* ov64 = builder.makeBinary(
            AndInt32,
            builder.makeBinary(
              NeInt64, getB(), builder.makeConst(Literal(uint64_t(0)))),
            builder.makeBinary(
              NeInt64,
              builder.makeBinary(
                DivUInt64, builder.makeLocalGet(p64Loc, Type::i64), safeB),
              getA()));
          Expression* ov = ov64;
          if (width < 64) {
            Expression* hi = builder.makeBinary(
              ShrUInt64,
              builder.makeLocalGet(p64Loc, Type::i64),
              builder.makeConst(Literal(static_cast<uint64_t>(width))));
            ov = builder.makeBinary(
              OrInt32,
              ov64,
              builder.makeBinary(
                NeInt64, hi, builder.makeConst(Literal(uint64_t(0)))));
          }
          outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        }
        return;
      }
      case llvm::Intrinsic::smul_with_overflow: {
        if (width <= 32) {
          Expression* a64 =
            builder.makeUnary(ExtendSInt32, signExtendFromWidth(getA(), width));
          Expression* b64 =
            builder.makeUnary(ExtendSInt32, signExtendFromWidth(getB(), width));
          Index p64Loc = materialize(
            builder.makeBinary(MulInt64, a64, b64), Type::i64, outBlock);
          Expression* res32 = maskToWidth(
            builder.makeUnary(WrapInt64, builder.makeLocalGet(p64Loc, Type::i64)),
            width);
          outBlock->list.push_back(builder.makeLocalSet(valLoc, res32));
          Expression* sextBack = builder.makeUnary(
            ExtendSInt32,
            signExtendFromWidth(builder.makeLocalGet(valLoc, Type::i32), width));
          Expression* ov = builder.makeBinary(
            NeInt64, builder.makeLocalGet(p64Loc, Type::i64), sextBack);
          outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        } else {
          Index saLoc =
            materialize(signExtendFromWidth(getA(), width), Type::i64, outBlock);
          Index sbLoc =
            materialize(signExtendFromWidth(getB(), width), Type::i64, outBlock);
          Index p64Loc = materialize(
            builder.makeBinary(MulInt64,
                               builder.makeLocalGet(saLoc, Type::i64),
                               builder.makeLocalGet(sbLoc, Type::i64)),
            Type::i64,
            outBlock);
          outBlock->list.push_back(builder.makeLocalSet(
            valLoc, maskToWidth(builder.makeLocalGet(p64Loc, Type::i64), width)));
          Index isMinNeg1Loc = materialize(
            builder.makeBinary(
              AndInt32,
              builder.makeBinary(
                EqInt64,
                builder.makeLocalGet(saLoc, Type::i64),
                builder.makeConst(
                  Literal(std::numeric_limits<int64_t>::min()))),
              builder.makeBinary(EqInt64,
                                 builder.makeLocalGet(sbLoc, Type::i64),
                                 builder.makeConst(Literal(int64_t(-1))))),
            Type::i32,
            outBlock);
          Expression* unsafeDiv = builder.makeBinary(
            OrInt32,
            builder.makeUnary(EqZInt64, builder.makeLocalGet(sbLoc, Type::i64)),
            builder.makeLocalGet(isMinNeg1Loc, Type::i32));
          Expression* safeB = builder.makeSelect(
            unsafeDiv,
            builder.makeConst(Literal(int64_t(1))),
            builder.makeLocalGet(sbLoc, Type::i64));
          Expression* divMismatch = builder.makeBinary(
            AndInt32,
            builder.makeBinary(NeInt64,
                               builder.makeLocalGet(sbLoc, Type::i64),
                               builder.makeConst(Literal(int64_t(0)))),
            builder.makeBinary(
              NeInt64,
              builder.makeBinary(
                DivSInt64, builder.makeLocalGet(p64Loc, Type::i64), safeB),
              builder.makeLocalGet(saLoc, Type::i64)));
          Expression* ov = builder.makeBinary(
            OrInt32,
            builder.makeLocalGet(isMinNeg1Loc, Type::i32),
            divMismatch);
          if (width < 64) {
            Expression* sextBack = signExtendFromWidth(
              builder.makeLocalGet(valLoc, Type::i64), width);
            ov = builder.makeBinary(
              OrInt32,
              ov,
              builder.makeBinary(
                NeInt64, builder.makeLocalGet(p64Loc, Type::i64), sextBack));
          }
          outBlock->list.push_back(builder.makeLocalSet(flagLoc, ov));
        }
        return;
      }
      default:
        WASM_UNREACHABLE("unexpected overflow intrinsic");
    }
  }

  // ---- Lower a Single LLVM Instruction to a Binaryen Expression ----

  Expression* lowerFCmp(const llvm::FCmpInst* fcmp, Block* outBlock) {
    llvm::CmpInst::Predicate pred = fcmp->getPredicate();
    const llvm::Value* lv = fcmp->getOperand(0);
    const llvm::Value* rv = fcmp->getOperand(1);
    bool is64 = lv->getType()->isDoubleTy();
    auto mk = [&](BinaryOp f32op, BinaryOp f64op, Expression* a, Expression* b) {
      return builder.makeBinary(is64 ? f64op : f32op, a, b);
    };
    auto isNonNaNConst = [](const llvm::Value* v) {
      auto* cfp = llvm::dyn_cast<llvm::ConstantFP>(v);
      return cfp && !cfp->isNaN();
    };
    Type ft = is64 ? Type::f64 : Type::f32;
    switch (pred) {
      case llvm::CmpInst::FCMP_FALSE:
        return builder.makeConst(Literal(int32_t(0)));
      case llvm::CmpInst::FCMP_TRUE:
        return builder.makeConst(Literal(int32_t(1)));
      case llvm::CmpInst::FCMP_ORD:
      case llvm::CmpInst::FCMP_UNO: {
        bool isUno = pred == llvm::CmpInst::FCMP_UNO;
        BinaryOp op32 = isUno ? NeFloat32 : EqFloat32;
        BinaryOp op64 = isUno ? NeFloat64 : EqFloat64;
        auto selfCmp = [&](const llvm::Value* v) {
          Index loc = materialize(getVal(v), ft, outBlock);
          return mk(op32,
                    op64,
                    builder.makeLocalGet(loc, ft),
                    builder.makeLocalGet(loc, ft));
        };
        if (lv == rv || isNonNaNConst(rv)) {
          if (isNonNaNConst(lv)) {
            return builder.makeConst(Literal(int32_t(isUno ? 0 : 1)));
          }
          return selfCmp(lv);
        }
        if (isNonNaNConst(lv)) {
          return selfCmp(rv);
        }
        return builder.makeBinary(
          isUno ? OrInt32 : AndInt32, selfCmp(lv), selfCmp(rv));
      }
      default:
        break;
    }
    Expression* l = getVal(lv);
    Expression* r = getVal(rv);
    switch (pred) {
      case llvm::CmpInst::FCMP_OEQ:
        return mk(EqFloat32, EqFloat64, l, r);
      case llvm::CmpInst::FCMP_UNE:
        return mk(NeFloat32, NeFloat64, l, r);
      case llvm::CmpInst::FCMP_OLT:
        return mk(LtFloat32, LtFloat64, l, r);
      case llvm::CmpInst::FCMP_OLE:
        return mk(LeFloat32, LeFloat64, l, r);
      case llvm::CmpInst::FCMP_OGT:
        return mk(GtFloat32, GtFloat64, l, r);
      case llvm::CmpInst::FCMP_OGE:
        return mk(GeFloat32, GeFloat64, l, r);
      case llvm::CmpInst::FCMP_ULT:
        return builder.makeUnary(EqZInt32, mk(GeFloat32, GeFloat64, l, r));
      case llvm::CmpInst::FCMP_ULE:
        return builder.makeUnary(EqZInt32, mk(GtFloat32, GtFloat64, l, r));
      case llvm::CmpInst::FCMP_UGT:
        return builder.makeUnary(EqZInt32, mk(LeFloat32, LeFloat64, l, r));
      case llvm::CmpInst::FCMP_UGE:
        return builder.makeUnary(EqZInt32, mk(LtFloat32, LtFloat64, l, r));
      case llvm::CmpInst::FCMP_ONE: {
        Index ll = materialize(l, ft, outBlock);
        Index rl = materialize(r, ft, outBlock);
        return builder.makeBinary(
          OrInt32,
          mk(LtFloat32, LtFloat64, builder.makeLocalGet(ll, ft), builder.makeLocalGet(rl, ft)),
          mk(GtFloat32, GtFloat64, builder.makeLocalGet(ll, ft), builder.makeLocalGet(rl, ft)));
      }
      case llvm::CmpInst::FCMP_UEQ: {
        Index ll = materialize(l, ft, outBlock);
        Index rl = materialize(r, ft, outBlock);
        return builder.makeUnary(
          EqZInt32,
          builder.makeBinary(
            OrInt32,
            mk(LtFloat32, LtFloat64, builder.makeLocalGet(ll, ft), builder.makeLocalGet(rl, ft)),
            mk(GtFloat32, GtFloat64, builder.makeLocalGet(ll, ft), builder.makeLocalGet(rl, ft))));
      }
      default:
        WASM_UNREACHABLE("unexpected fcmp predicate");
    }
  }

  Expression* lowerOpaqueCall(const llvm::CallInst* call,
                              const OpaqueOpInfo& info) {
    switch (info.kind) {
      case OpaqueOpKind::Trap:
        return builder.makeUnreachable();
      case OpaqueOpKind::TruncS32F32:
      case OpaqueOpKind::TruncU32F32:
      case OpaqueOpKind::TruncS32F64:
      case OpaqueOpKind::TruncU32F64:
      case OpaqueOpKind::TruncS64F32:
      case OpaqueOpKind::TruncU64F32:
      case OpaqueOpKind::TruncS64F64:
      case OpaqueOpKind::TruncU64F64:
        return builder.makeUnary(info.unaryOp, getVal(call->getArgOperand(0)));
      case OpaqueOpKind::CheckMem: {
        if (elidedCheckMems.contains(call)) {
          return nullptr;
        }
        uint64_t offset =
          llvm::cast<llvm::ConstantInt>(call->getArgOperand(1))->getZExtValue();
        uint32_t bytes = static_cast<uint32_t>(
          llvm::cast<llvm::ConstantInt>(call->getArgOperand(2))->getZExtValue());
        if (bytes == 0) {
          return nullptr;
        }
        if (!info.is64 && offset + uint64_t(bytes) > 0x100000000ULL) {
          return builder.makeUnreachable();
        }
        if (info.is64 &&
            offset > std::numeric_limits<uint64_t>::max() - (bytes - 1)) {
          return builder.makeUnreachable();
        }
        // Orphaned bounds check (load/store was eliminated by LLVM): emit a
        // 1-byte load at offset + bytes - 1 to preserve the exact trap condition.
        return builder.makeDrop(
          builder.makeLoad(1,
                           /*signed_=*/false,
                           Address(offset + bytes - 1),
                           /*align=*/1,
                           getVal(call->getArgOperand(0)),
                           Type::i32,
                           info.name));
      }
      case OpaqueOpKind::MemorySize:
        return builder.makeMemorySize(info.name);
      case OpaqueOpKind::MemoryGrow:
        return builder.makeMemoryGrow(getVal(call->getArgOperand(0)), info.name);
      case OpaqueOpKind::MemoryCopy:
        return builder.makeMemoryCopy(getVal(call->getArgOperand(0)),
                                      getVal(call->getArgOperand(1)),
                                      getVal(call->getArgOperand(2)),
                                      info.name,
                                      info.secondaryName);
      case OpaqueOpKind::MemoryFill:
        return builder.makeMemoryFill(getVal(call->getArgOperand(0)),
                                      getVal(call->getArgOperand(1)),
                                      getVal(call->getArgOperand(2)),
                                      info.name);
      case OpaqueOpKind::MemoryInit:
        return builder.makeMemoryInit(info.secondaryName,
                                      getVal(call->getArgOperand(0)),
                                      getVal(call->getArgOperand(1)),
                                      getVal(call->getArgOperand(2)),
                                      info.name);
      case OpaqueOpKind::DataDrop:
        return builder.makeDataDrop(info.name);
      case OpaqueOpKind::Call:
      case OpaqueOpKind::ReturnCall: {
        std::vector<Expression*> args;
        args.reserve(call->arg_size());
        for (const auto& arg : call->args()) {
          args.push_back(getVal(arg.get()));
        }
        return builder.makeCall(
          info.name, args, info.resultType, info.kind == OpaqueOpKind::ReturnCall);
      }
      case OpaqueOpKind::CallIndirect:
      case OpaqueOpKind::ReturnCallIndirect: {
        assert(call->arg_size() >= 1);
        size_t numOperands = call->arg_size() - 1;
        std::vector<Expression*> args;
        args.reserve(numOperands);
        for (size_t i = 0; i < numOperands; ++i) {
          args.push_back(getVal(call->getArgOperand(i)));
        }
        Expression* targetIdx = getVal(call->getArgOperand(numOperands));
        return builder.makeCallIndirect(
          info.name,
          targetIdx,
          args,
          info.heapType,
          info.kind == OpaqueOpKind::ReturnCallIndirect);
      }
      case OpaqueOpKind::CallRef:
      case OpaqueOpKind::ReturnCallRef: {
        assert(call->arg_size() >= 1);
        size_t numOperands = call->arg_size() - 1;
        std::vector<Expression*> args;
        args.reserve(numOperands);
        for (size_t i = 0; i < numOperands; ++i) {
          args.push_back(getVal(call->getArgOperand(i)));
        }
        Expression* targetRef = getVal(call->getArgOperand(numOperands));
        return builder.makeCallRef(
          targetRef,
          args,
          info.resultType,
          info.kind == OpaqueOpKind::ReturnCallRef);
      }
      case OpaqueOpKind::Throw: {
        std::vector<Expression*> args;
        args.reserve(call->arg_size());
        for (const auto& arg : call->args()) {
          args.push_back(getVal(arg.get()));
        }
        return builder.makeThrow(info.name, args);
      }
      case OpaqueOpKind::ThrowRef:
        return builder.makeThrowRef(getVal(call->getArgOperand(0)));
      case OpaqueOpKind::RefFunc:
        return builder.makeRefFunc(info.name, info.resultType);
      case OpaqueOpKind::RefAs: {
        Expression* valExpr = getVal(call->getArgOperand(0));
        if (info.refAsOp == RefAsNonNull && valExpr->type.isNonNullableRef()) {
          return valExpr;
        }
        return builder.makeRefAs(info.refAsOp, valExpr);
      }
      case OpaqueOpKind::RefI31:
        return builder.makeRefI31(getVal(call->getArgOperand(0)), info.share);
      case OpaqueOpKind::I31Get:
        return builder.makeI31Get(getVal(call->getArgOperand(0)), info.signed_);
      case OpaqueOpKind::RefTest: {
        Expression* refExpr = getVal(call->getArgOperand(0));
        Type castTy = info.targetType;
        if (!state.wasmModule->features.hasCustomDescriptors() &&
            castTy.isExact() && refExpr->type.isRef() &&
            castTy.with(Nullable) != refExpr->type.with(Nullable)) {
          castTy = castTy.with(Inexact);
        }
        return builder.makeRefTest(refExpr, castTy);
      }
      case OpaqueOpKind::RefTestDescEq: {
        Expression* refExpr = getVal(call->getArgOperand(0));
        Expression* descExpr = getVal(call->getArgOperand(1));
        if (descExpr->type.isBottomRef()) {
          return builder.makeBlock({builder.makeDrop(refExpr),
                                    builder.makeDrop(descExpr),
                                    builder.makeUnreachable()});
        }
        Type castTy = info.targetType;
        if (refExpr->type.isNonNullableRef() && castTy.isNullableRef()) {
          castTy = castTy.with(NonNullable);
        }
        Name outName("__llvm_desc_out_" + std::to_string(synthLabelId++));
        Name hitName("__llvm_desc_hit_" + std::to_string(synthLabelId++));
        auto* brOn =
          builder.makeBrOn(BrOnCastDescEq, hitName, refExpr, castTy, descExpr);
        auto* hitBlk = builder.makeBlock(
          hitName,
          {builder.makeDrop(brOn),
           builder.makeBreak(outName, builder.makeConst(Literal(int32_t(0))))},
          castTy);
        return builder.makeBlock(
          outName,
          {builder.makeDrop(hitBlk), builder.makeConst(Literal(int32_t(1)))},
          Type::i32);
      }
      case OpaqueOpKind::RefCast: {
        Expression* refExpr = getVal(call->getArgOperand(0));
        Type castTy = info.targetType;
        if (!info.hasDesc) {
          if (refExpr->type != Type::unreachable &&
              Type::isSubType(refExpr->type, castTy)) {
            return refExpr;
          }
          if (refExpr->type.isNonNullableRef() && castTy.isNullableRef()) {
            castTy = castTy.with(NonNullable);
          }
          if (!state.wasmModule->features.hasCustomDescriptors() &&
              castTy.isExact() && refExpr->type.isRef() &&
              castTy.with(Nullable) != refExpr->type.with(Nullable)) {
            castTy = castTy.with(Inexact);
          }
          return builder.makeRefCast(refExpr, castTy);
        }
        Expression* descExpr = getVal(call->getArgOperand(1));
        if (refExpr->type.isNonNullableRef() && castTy.isNullableRef()) {
          castTy = castTy.with(NonNullable);
        }
        return builder.makeRefCast(refExpr, descExpr, castTy);
      }
      case OpaqueOpKind::RefGetDesc:
        return builder.makeRefGetDesc(getVal(call->getArgOperand(0)));
      case OpaqueOpKind::StructNew: {
        std::vector<Expression*> ops;
        unsigned argIdx = 0;
        if (!info.isWithDefault) {
          size_t numFields = info.heapType.getStruct().fields.size();
          ops.reserve(numFields);
          for (size_t i = 0; i < numFields; ++i) {
            ops.push_back(getVal(call->getArgOperand(argIdx++)));
          }
        }
        Expression* descExpr =
          info.hasDesc ? getVal(call->getArgOperand(argIdx)) : nullptr;
        return builder.makeStructNew(info.heapType, ops, descExpr);
      }
      case OpaqueOpKind::StructGet:
        return builder.makeStructGet(info.fieldIdx,
                                     getVal(call->getArgOperand(0)),
                                     info.order,
                                     info.resultType,
                                     info.signed_);
      case OpaqueOpKind::StructSet:
        return builder.makeStructSet(info.fieldIdx,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     info.order);
      case OpaqueOpKind::ArrayNew: {
        if (info.isWithDefault) {
          return builder.makeArrayNew(
            info.heapType, getVal(call->getArgOperand(0)), nullptr);
        }
        Expression* initExpr = getVal(call->getArgOperand(0));
        Expression* sizeExpr = getVal(call->getArgOperand(1));
        return builder.makeArrayNew(info.heapType, sizeExpr, initExpr);
      }
      case OpaqueOpKind::ArrayNewData:
        return builder.makeArrayNewData(info.heapType,
                                        info.name,
                                        getVal(call->getArgOperand(0)),
                                        getVal(call->getArgOperand(1)));
      case OpaqueOpKind::ArrayNewElem:
        return builder.makeArrayNewElem(info.heapType,
                                        info.name,
                                        getVal(call->getArgOperand(0)),
                                        getVal(call->getArgOperand(1)));
      case OpaqueOpKind::ArrayNewFixed: {
        std::vector<Expression*> vals;
        vals.reserve(call->arg_size());
        for (const auto& arg : call->args()) {
          vals.push_back(getVal(arg.get()));
        }
        return builder.makeArrayNewFixed(info.heapType, vals);
      }
      case OpaqueOpKind::ArrayGet:
        return builder.makeArrayGet(getVal(call->getArgOperand(0)),
                                    getVal(call->getArgOperand(1)),
                                    info.order,
                                    info.resultType,
                                    info.signed_);
      case OpaqueOpKind::ArraySet:
        return builder.makeArraySet(getVal(call->getArgOperand(0)),
                                    getVal(call->getArgOperand(1)),
                                    getVal(call->getArgOperand(2)),
                                    info.order);
      case OpaqueOpKind::ArrayLoad:
        return builder.makeArrayLoad(info.bytes,
                                     info.signed_,
                                     info.offset,
                                     info.align,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     info.resultType);
      case OpaqueOpKind::ArrayStore:
        return builder.makeArrayStore(info.bytes,
                                      info.offset,
                                      info.align,
                                      getVal(call->getArgOperand(0)),
                                      getVal(call->getArgOperand(1)),
                                      getVal(call->getArgOperand(2)));
      case OpaqueOpKind::ArrayLen:
        return builder.makeArrayLen(getVal(call->getArgOperand(0)));
      case OpaqueOpKind::ArrayCopy:
        return builder.makeArrayCopy(getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     getVal(call->getArgOperand(2)),
                                     getVal(call->getArgOperand(3)),
                                     getVal(call->getArgOperand(4)));
      case OpaqueOpKind::ArrayFill:
        return builder.makeArrayFill(getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     getVal(call->getArgOperand(2)),
                                     getVal(call->getArgOperand(3)));
      case OpaqueOpKind::ArrayInitData:
        return builder.makeArrayInitData(info.name,
                                         getVal(call->getArgOperand(0)),
                                         getVal(call->getArgOperand(1)),
                                         getVal(call->getArgOperand(2)),
                                         getVal(call->getArgOperand(3)));
      case OpaqueOpKind::ArrayInitElem:
        return builder.makeArrayInitElem(info.name,
                                         getVal(call->getArgOperand(0)),
                                         getVal(call->getArgOperand(1)),
                                         getVal(call->getArgOperand(2)),
                                         getVal(call->getArgOperand(3)));
      case OpaqueOpKind::TableGet:
        return builder.makeTableGet(
          info.name, getVal(call->getArgOperand(0)), info.resultType);
      case OpaqueOpKind::TableSet:
        return builder.makeTableSet(
          info.name, getVal(call->getArgOperand(0)), getVal(call->getArgOperand(1)));
      case OpaqueOpKind::TableSize:
        return builder.makeTableSize(info.name);
      case OpaqueOpKind::TableGrow:
        return builder.makeTableGrow(
          info.name, getVal(call->getArgOperand(0)), getVal(call->getArgOperand(1)));
      case OpaqueOpKind::TableFill:
        return builder.makeTableFill(info.name,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     getVal(call->getArgOperand(2)));
      case OpaqueOpKind::TableCopy:
        return builder.makeTableCopy(getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     getVal(call->getArgOperand(2)),
                                     info.name,
                                     info.secondaryName);
      case OpaqueOpKind::TableInit:
        return builder.makeTableInit(info.secondaryName,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     getVal(call->getArgOperand(2)),
                                     info.name);
      case OpaqueOpKind::ElemDrop:
        return builder.makeElemDrop(info.name);
      case OpaqueOpKind::StringConst:
        return builder.makeStringConst(info.name);
      case OpaqueOpKind::StringNew:
        if (info.stringNewOp == StringNewFromCodePoint) {
          return builder.makeStringNew(
            info.stringNewOp, getVal(call->getArgOperand(0)));
        }
        return builder.makeStringNew(info.stringNewOp,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     getVal(call->getArgOperand(2)));
      case OpaqueOpKind::StringMeasure:
        return builder.makeStringMeasure(
          info.stringMeasureOp, getVal(call->getArgOperand(0)));
      case OpaqueOpKind::StringEncode:
        return builder.makeStringEncode(info.stringEncodeOp,
                                        getVal(call->getArgOperand(0)),
                                        getVal(call->getArgOperand(1)),
                                        getVal(call->getArgOperand(2)));
      case OpaqueOpKind::StringConcat:
        return builder.makeStringConcat(
          getVal(call->getArgOperand(0)), getVal(call->getArgOperand(1)));
      case OpaqueOpKind::StringEq:
        return builder.makeStringEq(info.stringEqOp,
                                    getVal(call->getArgOperand(0)),
                                    getVal(call->getArgOperand(1)));
      case OpaqueOpKind::StringTest:
        return builder.makeStringTest(getVal(call->getArgOperand(0)));
      case OpaqueOpKind::StringWTF16Get:
        return builder.makeStringWTF16Get(
          getVal(call->getArgOperand(0)), getVal(call->getArgOperand(1)));
      case OpaqueOpKind::StringSliceWTF:
        return builder.makeStringSliceWTF(getVal(call->getArgOperand(0)),
                                          getVal(call->getArgOperand(1)),
                                          getVal(call->getArgOperand(2)));
      case OpaqueOpKind::SIMDUnary:
        return builder.makeUnary(info.unaryOp, getVal(call->getArgOperand(0)));
      case OpaqueOpKind::SIMDBinary:
        return builder.makeBinary(info.binaryOp,
                                  getVal(call->getArgOperand(0)),
                                  getVal(call->getArgOperand(1)));
      case OpaqueOpKind::SIMDTernary:
        return builder.makeSIMDTernary(info.simdTernaryOp,
                                       getVal(call->getArgOperand(0)),
                                       getVal(call->getArgOperand(1)),
                                       getVal(call->getArgOperand(2)));
      case OpaqueOpKind::SIMDShift:
        return builder.makeSIMDShift(info.simdShiftOp,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)));
      case OpaqueOpKind::SIMDExtract:
        return builder.makeSIMDExtract(
          info.simdExtractOp, getVal(call->getArgOperand(0)), info.laneIdx);
      case OpaqueOpKind::SIMDReplace:
        return builder.makeSIMDReplace(info.simdReplaceOp,
                                       getVal(call->getArgOperand(0)),
                                       info.laneIdx,
                                       getVal(call->getArgOperand(1)));
      case OpaqueOpKind::SIMDLoad:
        return builder.makeSIMDLoad(info.simdLoadOp,
                                    info.offset,
                                    info.align,
                                    getVal(call->getArgOperand(0)),
                                    info.name);
      case OpaqueOpKind::SIMDLoadStoreLane:
        return builder.makeSIMDLoadStoreLane(info.simdLoadStoreLaneOp,
                                             info.offset,
                                             info.align,
                                             info.laneIdx,
                                             getVal(call->getArgOperand(0)),
                                             getVal(call->getArgOperand(1)),
                                             info.name);
      case OpaqueOpKind::SharedMemLoad:
        if (info.order != MemoryOrder::Unordered) {
          return builder.makeAtomicLoad(info.bytes,
                                        info.offset,
                                        getVal(call->getArgOperand(0)),
                                        info.resultType,
                                        info.name,
                                        info.order);
        }
        return builder.makeLoad(info.bytes,
                                info.signed_,
                                info.offset,
                                info.align,
                                getVal(call->getArgOperand(0)),
                                info.resultType,
                                info.name);
      case OpaqueOpKind::SharedMemStore:
        if (info.order != MemoryOrder::Unordered) {
          return builder.makeAtomicStore(info.bytes,
                                         info.offset,
                                         getVal(call->getArgOperand(0)),
                                         getVal(call->getArgOperand(1)),
                                         info.targetType,
                                         info.name,
                                         info.order);
        }
        return builder.makeStore(info.bytes,
                                 info.offset,
                                 info.align,
                                 getVal(call->getArgOperand(0)),
                                 getVal(call->getArgOperand(1)),
                                 info.targetType,
                                 info.name);
      case OpaqueOpKind::AtomicRMW:
        return builder.makeAtomicRMW(info.atomicRMWOp,
                                     info.bytes,
                                     info.offset,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     info.resultType,
                                     info.name,
                                     info.order);
      case OpaqueOpKind::AtomicCmpxchg:
        return builder.makeAtomicCmpxchg(info.bytes,
                                         info.offset,
                                         getVal(call->getArgOperand(0)),
                                         getVal(call->getArgOperand(1)),
                                         getVal(call->getArgOperand(2)),
                                         info.resultType,
                                         info.name,
                                         info.order);
      case OpaqueOpKind::AtomicWait:
        return builder.makeAtomicWait(getVal(call->getArgOperand(0)),
                                      getVal(call->getArgOperand(1)),
                                      getVal(call->getArgOperand(2)),
                                      info.targetType,
                                      info.offset,
                                      info.name);
      case OpaqueOpKind::AtomicNotify:
        return builder.makeAtomicNotify(getVal(call->getArgOperand(0)),
                                        getVal(call->getArgOperand(1)),
                                        info.offset,
                                        info.name);
      case OpaqueOpKind::AtomicFence:
        return builder.makeAtomicFence(info.order);
      case OpaqueOpKind::Pause:
        return builder.makePause();
      case OpaqueOpKind::StructRMW:
        return builder.makeStructRMW(info.atomicRMWOp,
                                     info.fieldIdx,
                                     getVal(call->getArgOperand(0)),
                                     getVal(call->getArgOperand(1)),
                                     info.order);
      case OpaqueOpKind::StructCmpxchg:
        return builder.makeStructCmpxchg(info.fieldIdx,
                                         getVal(call->getArgOperand(0)),
                                         getVal(call->getArgOperand(1)),
                                         getVal(call->getArgOperand(2)),
                                         info.order);
      case OpaqueOpKind::StructWait:
        return builder.makeStructWait(info.fieldIdx,
                                      getVal(call->getArgOperand(0)),
                                      getVal(call->getArgOperand(1)),
                                      getVal(call->getArgOperand(2)),
                                      getVal(call->getArgOperand(3)));
      case OpaqueOpKind::WaitqueueNew:
        return builder.makeWaitqueueNew();
      case OpaqueOpKind::WaitqueueNotify:
        return builder.makeWaitqueueNotify(getVal(call->getArgOperand(0)),
                                           getVal(call->getArgOperand(1)));
      case OpaqueOpKind::Publish:
        return builder.makePublish(getVal(call->getArgOperand(0)));
      case OpaqueOpKind::ArrayRMW:
        return builder.makeArrayRMW(info.atomicRMWOp,
                                    getVal(call->getArgOperand(0)),
                                    getVal(call->getArgOperand(1)),
                                    getVal(call->getArgOperand(2)),
                                    info.order);
      case OpaqueOpKind::ArrayCmpxchg:
        return builder.makeArrayCmpxchg(getVal(call->getArgOperand(0)),
                                        getVal(call->getArgOperand(1)),
                                        getVal(call->getArgOperand(2)),
                                        getVal(call->getArgOperand(3)),
                                        info.order);
      case OpaqueOpKind::WideIntAddSub:
        return builder.makeWideIntAddSub(info.wideIntAddSubOp,
                                         getVal(call->getArgOperand(0)),
                                         getVal(call->getArgOperand(1)),
                                         getVal(call->getArgOperand(2)),
                                         getVal(call->getArgOperand(3)));
      case OpaqueOpKind::WideIntMul:
        return builder.makeWideIntMul(info.wideIntMulOp,
                                      getVal(call->getArgOperand(0)),
                                      getVal(call->getArgOperand(1)));
      case OpaqueOpKind::RegionBr: {
        Expression* val = nullptr;
        if (info.targetType.isTuple()) {
          std::vector<Expression*> elems;
          elems.reserve(call->arg_size());
          for (const auto& arg : call->args()) {
            elems.push_back(getVal(arg.get()));
          }
          val = builder.makeTupleMake(elems);
        } else if (info.targetType.isConcrete()) {
          val = getVal(call->getArgOperand(0));
        }
        return builder.makeBreak(info.name, val);
      }
      case OpaqueOpKind::RegionFuncReturn: {
        Expression* val = nullptr;
        if (info.targetType.isTuple()) {
          std::vector<Expression*> elems;
          elems.reserve(call->arg_size());
          for (const auto& arg : call->args()) {
            elems.push_back(getVal(arg.get()));
          }
          val = builder.makeTupleMake(elems);
        } else if (info.targetType.isConcrete()) {
          val = getVal(call->getArgOperand(0));
        }
        return builder.makeReturn(val);
      }
      case OpaqueOpKind::RegionLocalGet:
        return builder.makeLocalGet(info.fieldIdx, info.resultType);
    }
    WASM_UNREACHABLE("unexpected opaque op kind");
  }

  Expression* lowerIntrinsic(const llvm::CallInst* call,
                             llvm::Intrinsic::ID id,
                             Block* outBlock) {
    switch (id) {
      case llvm::Intrinsic::assume:
      case llvm::Intrinsic::lifetime_start:
      case llvm::Intrinsic::lifetime_end:
      case llvm::Intrinsic::experimental_noalias_scope_decl:
      case llvm::Intrinsic::dbg_declare:
      case llvm::Intrinsic::dbg_value:
      case llvm::Intrinsic::dbg_label:
      case llvm::Intrinsic::dbg_assign:
        return nullptr;
      case llvm::Intrinsic::trap:
        return builder.makeUnreachable();
      case llvm::Intrinsic::expect:
      case llvm::Intrinsic::expect_with_probability:
        return getVal(call->getArgOperand(0));
      case llvm::Intrinsic::is_constant:
        return builder.makeConst(Literal(int32_t(0)));

      case llvm::Intrinsic::memcpy:
      case llvm::Intrinsic::memmove: {
        auto* mi = llvm::cast<llvm::MemTransferInst>(call);
        unsigned dstIdx =
          linearMemIndex(mi->getRawDest()->getType()->getPointerAddressSpace());
        unsigned srcIdx =
          linearMemIndex(mi->getRawSource()->getType()->getPointerAddressSpace());
        Memory* dm = state.memories[dstIdx];
        Memory* sm = state.memories[srcIdx];
        unsigned targetLenW = (dm->is64() && sm->is64()) ? 64 : 32;
        Expression* len = adjustIntCarrier(
          getVal(mi->getLength()),
          mi->getLength()->getType()->getIntegerBitWidth(),
          targetLenW);
        return builder.makeMemoryCopy(
          getVal(mi->getRawDest()), getVal(mi->getRawSource()), len, dm->name, sm->name);
      }
      case llvm::Intrinsic::memset: {
        auto* ms = llvm::cast<llvm::MemSetInst>(call);
        unsigned memIdx =
          linearMemIndex(ms->getRawDest()->getType()->getPointerAddressSpace());
        Memory* m = state.memories[memIdx];
        unsigned targetLenW = m->is64() ? 64 : 32;
        Expression* len = adjustIntCarrier(
          getVal(ms->getLength()),
          ms->getLength()->getType()->getIntegerBitWidth(),
          targetLenW);
        return builder.makeMemoryFill(
          getVal(ms->getRawDest()), getVal(ms->getValue()), len, m->name);
      }

      case llvm::Intrinsic::ctlz: {
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        unsigned W = is64 ? 64 : 32;
        Expression* res = builder.makeUnary(
          is64 ? ClzInt64 : ClzInt32, getVal(call->getArgOperand(0)));
        if (width < W) {
          res = builder.makeBinary(
            is64 ? SubInt64 : SubInt32, res, makeIntConst(width, W - width));
        }
        return res;
      }
      case llvm::Intrinsic::cttz: {
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        unsigned W = is64 ? 64 : 32;
        Expression* arg = getVal(call->getArgOperand(0));
        if (width < W) {
          arg = builder.makeBinary(
            is64 ? OrInt64 : OrInt32, arg, makeIntConst(width, uint64_t(1) << width));
        }
        return builder.makeUnary(is64 ? CtzInt64 : CtzInt32, arg);
      }
      case llvm::Intrinsic::ctpop: {
        if (call->getType()->isVectorTy()) {
          return builder.makeUnary(PopcntVecI8x16, getVal(call->getArgOperand(0)));
        }
        bool is64 = call->getType()->getIntegerBitWidth() > 32;
        return builder.makeUnary(
          is64 ? PopcntInt64 : PopcntInt32, getVal(call->getArgOperand(0)));
      }
      case llvm::Intrinsic::abs: {
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          unsigned ew = vt->getElementType()->getIntegerBitWidth();
          UnaryOp op = ew == 8    ? AbsVecI8x16
                       : ew == 16 ? AbsVecI16x8
                       : ew == 32 ? AbsVecI32x4
                                  : AbsVecI64x2;
          return builder.makeUnary(op, getVal(call->getArgOperand(0)));
        }
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        Type wt = is64 ? Type::i64 : Type::i32;
        Index sx = materialize(
          signExtendFromWidth(getVal(call->getArgOperand(0)), width), wt, outBlock);
        Expression* neg = builder.makeBinary(
          is64 ? SubInt64 : SubInt32,
          makeIntConst(width, 0),
          builder.makeLocalGet(sx, wt));
        Expression* isNeg = builder.makeBinary(
          is64 ? LtSInt64 : LtSInt32,
          builder.makeLocalGet(sx, wt),
          makeIntConst(width, 0));
        return maskToWidth(
          builder.makeSelect(isNeg, neg, builder.makeLocalGet(sx, wt)), width);
      }
      case llvm::Intrinsic::smin:
      case llvm::Intrinsic::smax:
      case llvm::Intrinsic::umin:
      case llvm::Intrinsic::umax: {
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          unsigned ew = vt->getElementType()->getIntegerBitWidth();
          BinaryOp op;
          if (id == llvm::Intrinsic::smin) {
            op = ew == 8 ? MinSVecI8x16 : (ew == 16 ? MinSVecI16x8 : MinSVecI32x4);
          } else if (id == llvm::Intrinsic::smax) {
            op = ew == 8 ? MaxSVecI8x16 : (ew == 16 ? MaxSVecI16x8 : MaxSVecI32x4);
          } else if (id == llvm::Intrinsic::umin) {
            op = ew == 8 ? MinUVecI8x16 : (ew == 16 ? MinUVecI16x8 : MinUVecI32x4);
          } else {
            op = ew == 8 ? MaxUVecI8x16 : (ew == 16 ? MaxUVecI16x8 : MaxUVecI32x4);
          }
          return builder.makeBinary(
            op, getVal(call->getArgOperand(0)), getVal(call->getArgOperand(1)));
        }
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        Type wt = is64 ? Type::i64 : Type::i32;
        bool isSigned =
          id == llvm::Intrinsic::smin || id == llvm::Intrinsic::smax;
        bool isMin = id == llvm::Intrinsic::smin || id == llvm::Intrinsic::umin;
        Index a = materialize(getVal(call->getArgOperand(0)), wt, outBlock);
        Index b = materialize(getVal(call->getArgOperand(1)), wt, outBlock);
        Expression* ca = builder.makeLocalGet(a, wt);
        Expression* cb = builder.makeLocalGet(b, wt);
        if (isSigned) {
          ca = signExtendFromWidth(ca, width);
          cb = signExtendFromWidth(cb, width);
        }
        BinaryOp cmpOp;
        if (isSigned) {
          cmpOp = isMin ? (is64 ? LtSInt64 : LtSInt32)
                        : (is64 ? GtSInt64 : GtSInt32);
        } else {
          cmpOp = isMin ? (is64 ? LtUInt64 : LtUInt32)
                        : (is64 ? GtUInt64 : GtUInt32);
        }
        return builder.makeSelect(builder.makeBinary(cmpOp, ca, cb),
                                  builder.makeLocalGet(a, wt),
                                  builder.makeLocalGet(b, wt));
      }
      case llvm::Intrinsic::scmp:
      case llvm::Intrinsic::ucmp: {
        unsigned argWidth =
          call->getArgOperand(0)->getType()->getIntegerBitWidth();
        unsigned resWidth = call->getType()->getIntegerBitWidth();
        bool arg64 = argWidth > 32;
        bool res64 = resWidth > 32;
        bool isSigned = id == llvm::Intrinsic::scmp;
        Type argT = arg64 ? Type::i64 : Type::i32;
        Index a = materialize(getVal(call->getArgOperand(0)), argT, outBlock);
        Index b = materialize(getVal(call->getArgOperand(1)), argT, outBlock);
        auto getA = [&]() {
          Expression* e = builder.makeLocalGet(a, argT);
          return isSigned ? signExtendFromWidth(e, argWidth) : e;
        };
        auto getB = [&]() {
          Expression* e = builder.makeLocalGet(b, argT);
          return isSigned ? signExtendFromWidth(e, argWidth) : e;
        };
        BinaryOp gtOp =
          isSigned ? (arg64 ? GtSInt64 : GtSInt32) : (arg64 ? GtUInt64 : GtUInt32);
        BinaryOp ltOp =
          isSigned ? (arg64 ? LtSInt64 : LtSInt32) : (arg64 ? LtUInt64 : LtUInt32);
        Expression* diff32 = builder.makeBinary(
          SubInt32,
          builder.makeBinary(gtOp, getA(), getB()),
          builder.makeBinary(ltOp, getA(), getB()));
        Expression* res =
          res64 ? static_cast<Expression*>(builder.makeUnary(ExtendSInt32, diff32))
                : diff32;
        return maskToWidth(res, resWidth);
      }
      case llvm::Intrinsic::fshl:
      case llvm::Intrinsic::fshr: {
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        bool isLeft = id == llvm::Intrinsic::fshl;
        Type wt = is64 ? Type::i64 : Type::i32;
        const llvm::Value* opA = call->getArgOperand(0);
        const llvm::Value* opB = call->getArgOperand(1);
        const llvm::Value* opS = call->getArgOperand(2);
        if ((width == 32 || width == 64) && opA == opB) {
          BinaryOp rotOp =
            isLeft ? (is64 ? RotLInt64 : RotLInt32) : (is64 ? RotRInt64 : RotRInt32);
          return builder.makeBinary(rotOp, getVal(opA), getVal(opS));
        }
        Index aLoc = materialize(getVal(opA), wt, outBlock);
        Index bLoc = materialize(getVal(opB), wt, outBlock);
        Expression* sExpr = getVal(opS);
        if ((width & (width - 1)) == 0) {
          sExpr = builder.makeBinary(
            is64 ? AndInt64 : AndInt32, sExpr, makeIntConst(width, width - 1));
        } else {
          sExpr = builder.makeBinary(
            is64 ? RemUInt64 : RemUInt32, sExpr, makeIntConst(width, width));
        }
        Index sLoc = materialize(sExpr, wt, outBlock);
        Expression* invS = builder.makeBinary(
          is64 ? SubInt64 : SubInt32,
          makeIntConst(width, width),
          builder.makeLocalGet(sLoc, wt));
        Expression* shifted;
        if (isLeft) {
          shifted = builder.makeBinary(
            is64 ? OrInt64 : OrInt32,
            builder.makeBinary(is64 ? ShlInt64 : ShlInt32,
                               builder.makeLocalGet(aLoc, wt),
                               builder.makeLocalGet(sLoc, wt)),
            builder.makeBinary(is64 ? ShrUInt64 : ShrUInt32,
                               builder.makeLocalGet(bLoc, wt),
                               invS));
        } else {
          shifted = builder.makeBinary(
            is64 ? OrInt64 : OrInt32,
            builder.makeBinary(is64 ? ShrUInt64 : ShrUInt32,
                               builder.makeLocalGet(bLoc, wt),
                               builder.makeLocalGet(sLoc, wt)),
            builder.makeBinary(is64 ? ShlInt64 : ShlInt32,
                               builder.makeLocalGet(aLoc, wt),
                               invS));
        }
        Expression* sIsZero =
          builder.makeUnary(is64 ? EqZInt64 : EqZInt32,
                            builder.makeLocalGet(sLoc, wt));
        Expression* zeroRes = builder.makeLocalGet(isLeft ? aLoc : bLoc, wt);
        return maskToWidth(builder.makeSelect(sIsZero, zeroRes, shifted), width);
      }
      case llvm::Intrinsic::bswap: {
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        Type wt = is64 ? Type::i64 : Type::i32;
        Index xLoc = materialize(getVal(call->getArgOperand(0)), wt, outBlock);
        auto getX = [&]() { return builder.makeLocalGet(xLoc, wt); };
        if (width == 16) {
          Expression* lo = builder.makeBinary(
            ShlInt32,
            builder.makeBinary(AndInt32, getX(), builder.makeConst(Literal(0xFFu))),
            builder.makeConst(Literal(8u)));
          Expression* hi = builder.makeBinary(
            ShrUInt32, getX(), builder.makeConst(Literal(8u)));
          return builder.makeBinary(OrInt32, lo, hi);
        }
        if (width == 32) {
          auto byteAt = [&](uint32_t mask, uint32_t shift, bool left) {
            Expression* masked = builder.makeBinary(
              AndInt32, getX(), builder.makeConst(Literal(mask)));
            return builder.makeBinary(
              left ? ShlInt32 : ShrUInt32, masked, builder.makeConst(Literal(shift)));
          };
          return builder.makeBinary(
            OrInt32,
            builder.makeBinary(OrInt32,
                               byteAt(0x000000FFu, 24, true),
                               byteAt(0x0000FF00u, 8, true)),
            builder.makeBinary(OrInt32,
                               byteAt(0x00FF0000u, 8, false),
                               byteAt(0xFF000000u, 24, false)));
        }
        unsigned bytes = width / 8;
        Expression* acc = nullptr;
        for (unsigned i = 0; i < bytes; ++i) {
          Expression* b = builder.makeBinary(
            is64 ? AndInt64 : AndInt32,
            builder.makeBinary(is64 ? ShrUInt64 : ShrUInt32,
                               getX(),
                               makeIntConst(width, i * 8)),
            makeIntConst(width, 0xFF));
          Expression* shifted = builder.makeBinary(
            is64 ? ShlInt64 : ShlInt32,
            b,
            makeIntConst(width, (bytes - 1 - i) * 8));
          acc = acc ? builder.makeBinary(is64 ? OrInt64 : OrInt32, acc, shifted)
                    : shifted;
        }
        return acc;
      }
      case llvm::Intrinsic::bitreverse: {
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        unsigned W = is64 ? 64 : 32;
        Type wt = is64 ? Type::i64 : Type::i32;
        Index xLoc = materialize(getVal(call->getArgOperand(0)), wt, outBlock);
        auto step = [&](uint64_t mask, unsigned shift) {
          Expression* cur = builder.makeLocalGet(xLoc, wt);
          Expression* cur2 = builder.makeLocalGet(xLoc, wt);
          Expression* lo = builder.makeBinary(
            is64 ? ShlInt64 : ShlInt32,
            builder.makeBinary(is64 ? AndInt64 : AndInt32, cur, makeIntConst(width, mask)),
            makeIntConst(width, shift));
          Expression* hi = builder.makeBinary(
            is64 ? AndInt64 : AndInt32,
            builder.makeBinary(is64 ? ShrUInt64 : ShrUInt32, cur2, makeIntConst(width, shift)),
            makeIntConst(width, mask));
          outBlock->list.push_back(builder.makeLocalSet(
            xLoc, builder.makeBinary(is64 ? OrInt64 : OrInt32, lo, hi)));
        };
        if (is64) {
          step(0x5555555555555555ULL, 1);
          step(0x3333333333333333ULL, 2);
          step(0x0F0F0F0F0F0F0F0FULL, 4);
          step(0x00FF00FF00FF00FFULL, 8);
          step(0x0000FFFF0000FFFFULL, 16);
          step(0x00000000FFFFFFFFULL, 32);
        } else {
          step(0x55555555u, 1);
          step(0x33333333u, 2);
          step(0x0F0F0F0Fu, 4);
          step(0x00FF00FFu, 8);
          step(0x0000FFFFu, 16);
        }
        Expression* res = builder.makeLocalGet(xLoc, wt);
        if (width < W) {
          res = builder.makeBinary(
            is64 ? ShrUInt64 : ShrUInt32, res, makeIntConst(width, W - width));
        }
        return res;
      }
      case llvm::Intrinsic::uadd_sat:
      case llvm::Intrinsic::usub_sat:
      case llvm::Intrinsic::sadd_sat:
      case llvm::Intrinsic::ssub_sat: {
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        Type wt = is64 ? Type::i64 : Type::i32;
        Index valLoc = allocLocal(wt);
        Index flagLoc = allocLocal(Type::i32);
        llvm::Intrinsic::ID ovId;
        switch (id) {
          case llvm::Intrinsic::uadd_sat:
            ovId = llvm::Intrinsic::uadd_with_overflow;
            break;
          case llvm::Intrinsic::usub_sat:
            ovId = llvm::Intrinsic::usub_with_overflow;
            break;
          case llvm::Intrinsic::sadd_sat:
            ovId = llvm::Intrinsic::sadd_with_overflow;
            break;
          case llvm::Intrinsic::ssub_sat:
            ovId = llvm::Intrinsic::ssub_with_overflow;
            break;
          default:
            WASM_UNREACHABLE("unexpected sat op");
        }
        Index aLoc = materialize(getVal(call->getArgOperand(0)), wt, outBlock);
        Index bLoc = materialize(getVal(call->getArgOperand(1)), wt, outBlock);
        Index aSignLoc = 0;
        bool isSigned =
          id == llvm::Intrinsic::sadd_sat || id == llvm::Intrinsic::ssub_sat;
        if (isSigned) {
          aSignLoc = materialize(
            builder.makeBinary(
              is64 ? LtSInt64 : LtSInt32,
              signExtendFromWidth(builder.makeLocalGet(aLoc, wt), width),
              makeIntConst(width, 0)),
            Type::i32,
            outBlock);
        }
        emitOverflowIntrinsic(width, aLoc, bLoc, ovId, outBlock, valLoc, flagLoc);
        uint64_t mask = (width == 64) ? ~uint64_t(0) : ((uint64_t(1) << width) - 1);
        Expression* satVal;
        if (id == llvm::Intrinsic::uadd_sat) {
          satVal = makeIntConst(width, mask);
        } else if (id == llvm::Intrinsic::usub_sat) {
          satVal = makeIntConst(width, 0);
        } else {
          uint64_t minSigned = uint64_t(1) << (width - 1);
          uint64_t maxSigned = minSigned - 1;
          satVal = builder.makeSelect(builder.makeLocalGet(aSignLoc, Type::i32),
                                      makeIntConst(width, minSigned),
                                      makeIntConst(width, maxSigned));
        }
        return builder.makeSelect(builder.makeLocalGet(flagLoc, Type::i32),
                                  satVal,
                                  builder.makeLocalGet(valLoc, wt));
      }
      case llvm::Intrinsic::ushl_sat:
      case llvm::Intrinsic::sshl_sat: {
        unsigned width = call->getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        bool isSigned = id == llvm::Intrinsic::sshl_sat;
        Type wt = is64 ? Type::i64 : Type::i32;
        Index aLoc = materialize(getVal(call->getArgOperand(0)), wt, outBlock);
        Index sLoc = materialize(getVal(call->getArgOperand(1)), wt, outBlock);
        Expression* sa = isSigned
                           ? signExtendFromWidth(builder.makeLocalGet(aLoc, wt), width)
                           : builder.makeLocalGet(aLoc, wt);
        Index saLoc = materialize(sa, wt, outBlock);
        Expression* shifted = maskToWidth(
          builder.makeBinary(is64 ? ShlInt64 : ShlInt32,
                             builder.makeLocalGet(aLoc, wt),
                             builder.makeLocalGet(sLoc, wt)),
          width);
        Index resLoc = materialize(shifted, wt, outBlock);
        Expression* back = isSigned
                             ? builder.makeBinary(
                                 is64 ? ShrSInt64 : ShrSInt32,
                                 signExtendFromWidth(builder.makeLocalGet(resLoc, wt), width),
                                 builder.makeLocalGet(sLoc, wt))
                             : builder.makeBinary(
                                 is64 ? ShrUInt64 : ShrUInt32,
                                 builder.makeLocalGet(resLoc, wt),
                                 builder.makeLocalGet(sLoc, wt));
        Expression* tooBig = builder.makeBinary(
          is64 ? GeUInt64 : GeUInt32,
          builder.makeLocalGet(sLoc, wt),
          makeIntConst(width, width));
        Expression* nonZero = builder.makeBinary(
          is64 ? NeInt64 : NeInt32,
          builder.makeLocalGet(aLoc, wt),
          makeIntConst(width, 0));
        Expression* ov = builder.makeBinary(
          OrInt32,
          builder.makeBinary(AndInt32, tooBig, nonZero),
          builder.makeBinary(
            is64 ? NeInt64 : NeInt32, back, builder.makeLocalGet(saLoc, wt)));
        uint64_t mask = (width == 64) ? ~uint64_t(0) : ((uint64_t(1) << width) - 1);
        Expression* satVal;
        if (!isSigned) {
          satVal = makeIntConst(width, mask);
        } else {
          uint64_t minSigned = uint64_t(1) << (width - 1);
          uint64_t maxSigned = minSigned - 1;
          Expression* isNeg = builder.makeBinary(
            is64 ? LtSInt64 : LtSInt32,
            builder.makeLocalGet(saLoc, wt),
            makeIntConst(width, 0));
          satVal = builder.makeSelect(
            isNeg, makeIntConst(width, minSigned), makeIntConst(width, maxSigned));
        }
        return builder.makeSelect(
          ov, satVal, builder.makeLocalGet(resLoc, wt));
      }
      case llvm::Intrinsic::fabs:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeUnary(
            vt->getElementType()->isDoubleTy() ? AbsVecF64x2 : AbsVecF32x4,
            getVal(call->getArgOperand(0)));
        }
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? AbsFloat64 : AbsFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::ceil:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeUnary(
            vt->getElementType()->isDoubleTy() ? CeilVecF64x2 : CeilVecF32x4,
            getVal(call->getArgOperand(0)));
        }
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? CeilFloat64 : CeilFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::floor:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeUnary(
            vt->getElementType()->isDoubleTy() ? FloorVecF64x2 : FloorVecF32x4,
            getVal(call->getArgOperand(0)));
        }
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? FloorFloat64 : FloorFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::trunc:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeUnary(
            vt->getElementType()->isDoubleTy() ? TruncVecF64x2 : TruncVecF32x4,
            getVal(call->getArgOperand(0)));
        }
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? TruncFloat64 : TruncFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::roundeven:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeUnary(
            vt->getElementType()->isDoubleTy() ? NearestVecF64x2 : NearestVecF32x4,
            getVal(call->getArgOperand(0)));
        }
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? NearestFloat64 : NearestFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::sqrt:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeUnary(
            vt->getElementType()->isDoubleTy() ? SqrtVecF64x2 : SqrtVecF32x4,
            getVal(call->getArgOperand(0)));
        }
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? SqrtFloat64 : SqrtFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::copysign:
        return builder.makeBinary(
          call->getType()->isDoubleTy() ? CopySignFloat64 : CopySignFloat32,
          getVal(call->getArgOperand(0)),
          getVal(call->getArgOperand(1)));
      case llvm::Intrinsic::minimum:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeBinary(
            vt->getElementType()->isDoubleTy() ? MinVecF64x2 : MinVecF32x4,
            getVal(call->getArgOperand(0)),
            getVal(call->getArgOperand(1)));
        }
        return builder.makeBinary(
          call->getType()->isDoubleTy() ? MinFloat64 : MinFloat32,
          getVal(call->getArgOperand(0)),
          getVal(call->getArgOperand(1)));
      case llvm::Intrinsic::maximum:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(call->getType())) {
          return builder.makeBinary(
            vt->getElementType()->isDoubleTy() ? MaxVecF64x2 : MaxVecF32x4,
            getVal(call->getArgOperand(0)),
            getVal(call->getArgOperand(1)));
        }
        return builder.makeBinary(
          call->getType()->isDoubleTy() ? MaxFloat64 : MaxFloat32,
          getVal(call->getArgOperand(0)),
          getVal(call->getArgOperand(1)));
      case llvm::Intrinsic::minnum:
      case llvm::Intrinsic::minimumnum:
      case llvm::Intrinsic::maxnum:
      case llvm::Intrinsic::maximumnum: {
        bool is64 = call->getType()->isDoubleTy();
        bool isMin = id == llvm::Intrinsic::minnum ||
                     id == llvm::Intrinsic::minimumnum;
        Type ft = is64 ? Type::f64 : Type::f32;
        Index aLoc = materialize(getVal(call->getArgOperand(0)), ft, outBlock);
        Index bLoc = materialize(getVal(call->getArgOperand(1)), ft, outBlock);
        auto getA = [&]() { return builder.makeLocalGet(aLoc, ft); };
        auto getB = [&]() { return builder.makeLocalGet(bLoc, ft); };
        Expression* aNaN =
          builder.makeBinary(is64 ? NeFloat64 : NeFloat32, getA(), getA());
        Expression* bNaN =
          builder.makeBinary(is64 ? NeFloat64 : NeFloat32, getB(), getB());
        BinaryOp mmOp =
          isMin ? (is64 ? MinFloat64 : MinFloat32) : (is64 ? MaxFloat64 : MaxFloat32);
        return builder.makeSelect(
          aNaN,
          getB(),
          builder.makeSelect(bNaN, getA(), builder.makeBinary(mmOp, getA(), getB())));
      }
      case llvm::Intrinsic::fmuladd: {
        bool is64 = call->getType()->isDoubleTy();
        return builder.makeBinary(
          is64 ? AddFloat64 : AddFloat32,
          builder.makeBinary(is64 ? MulFloat64 : MulFloat32,
                             getVal(call->getArgOperand(0)),
                             getVal(call->getArgOperand(1))),
          getVal(call->getArgOperand(2)));
      }
      case llvm::Intrinsic::fptosi_sat:
      case llvm::Intrinsic::fptoui_sat: {
        bool isSigned = id == llvm::Intrinsic::fptosi_sat;
        bool src64 = call->getArgOperand(0)->getType()->isDoubleTy();
        unsigned width = call->getType()->getIntegerBitWidth();
        bool dst64 = width > 32;
        UnaryOp op;
        if (isSigned) {
          op = dst64 ? (src64 ? TruncSatSFloat64ToInt64 : TruncSatSFloat32ToInt64)
                     : (src64 ? TruncSatSFloat64ToInt32 : TruncSatSFloat32ToInt32);
        } else {
          op = dst64 ? (src64 ? TruncSatUFloat64ToInt64 : TruncSatUFloat32ToInt64)
                     : (src64 ? TruncSatUFloat64ToInt32 : TruncSatUFloat32ToInt32);
        }
        Expression* res = builder.makeUnary(op, getVal(call->getArgOperand(0)));
        if (width == 32 || width == 64) {
          return res;
        }
        Type wt = dst64 ? Type::i64 : Type::i32;
        Index rLoc = materialize(res, wt, outBlock);
        auto getR = [&]() { return builder.makeLocalGet(rLoc, wt); };
        if (!isSigned) {
          uint64_t maxU = (uint64_t(1) << width) - 1;
          return builder.makeSelect(
            builder.makeBinary(dst64 ? GtUInt64 : GtUInt32, getR(), makeIntConst(width, maxU)),
            makeIntConst(width, maxU),
            getR());
        }
        int64_t minS = -(int64_t(1) << (width - 1));
        int64_t maxS = (int64_t(1) << (width - 1)) - 1;
        Expression* clampedLo = builder.makeSelect(
          builder.makeBinary(dst64 ? LtSInt64 : LtSInt32,
                             getR(),
                             makeIntConst(width, static_cast<uint64_t>(minS))),
          makeIntConst(width, static_cast<uint64_t>(minS)),
          getR());
        Index cLoc = materialize(clampedLo, wt, outBlock);
        Expression* clamped = builder.makeSelect(
          builder.makeBinary(dst64 ? GtSInt64 : GtSInt32,
                             builder.makeLocalGet(cLoc, wt),
                             makeIntConst(width, static_cast<uint64_t>(maxS))),
          makeIntConst(width, static_cast<uint64_t>(maxS)),
          builder.makeLocalGet(cLoc, wt));
        return maskToWidth(clamped, width);
      }
      default:
        WASM_UNREACHABLE("unhandled supported intrinsic");
    }
  }

  Expression* lowerInstruction(const llvm::Instruction& inst, Block* outBlock) {
    switch (inst.getOpcode()) {
      case llvm::Instruction::GetElementPtr:
        return lowerGEPOffset(llvm::cast<llvm::GEPOperator>(&inst));
      case llvm::Instruction::PtrToInt:
      case llvm::Instruction::IntToPtr:
        return adjustIntCarrier(getVal(inst.getOperand(0)),
                                llvmIntOrPtrWidth(inst.getOperand(0)->getType()),
                                llvmIntOrPtrWidth(inst.getType()));
      case llvm::Instruction::Load: {
        auto* ld = llvm::cast<llvm::LoadInst>(&inst);
        unsigned as = ld->getPointerAddressSpace();
        if (as == kGlobalAddrSpace) {
          auto* gv = llvm::cast<llvm::GlobalVariable>(ld->getPointerOperand());
          if (auto it = state.regionLocalGlobals.find(gv);
              it != state.regionLocalGlobals.end()) {
            return builder.makeLocalGet(
              it->second, state.wasmFunc->getLocalType(it->second));
          }
          Name gName = state.globalVarToName.at(gv);
          return builder.makeGlobalGet(gName,
                                       state.wasmModule->getGlobal(gName)->type);
        }
        unsigned memIdx = linearMemIndex(as);
        Memory* mem = state.memories[memIdx];
        auto dp = decomposeMemPtr(ld->getPointerOperand(), memIdx);
        Expression* baseExpr =
          dp.baseVal ? getVal(dp.baseVal)
                     : makeIntConst(mem->is64() ? 64 : 32, 0);
        unsigned bytes = memAccessBytes(ld->getType());
        Type wasmTy = llvmValToWasmType(ld->getType());
        Expression* res = builder.makeLoad(
          bytes, /*signed_=*/false, Address(dp.constOffset), /*align=*/1,
          baseExpr, wasmTy, mem->name);
        if (ld->getType()->isIntegerTy(1)) {
          res = builder.makeBinary(
            AndInt32, res, builder.makeConst(Literal(int32_t(1))));
        }
        return res;
      }
      case llvm::Instruction::Store: {
        auto* st = llvm::cast<llvm::StoreInst>(&inst);
        unsigned as = st->getPointerAddressSpace();
        if (as == kGlobalAddrSpace) {
          auto* gv = llvm::cast<llvm::GlobalVariable>(st->getPointerOperand());
          if (auto it = state.regionLocalGlobals.find(gv);
              it != state.regionLocalGlobals.end()) {
            return builder.makeLocalSet(it->second,
                                        getVal(st->getValueOperand()));
          }
          Name gName = state.globalVarToName.at(gv);
          return builder.makeGlobalSet(gName, getVal(st->getValueOperand()));
        }
        unsigned memIdx = linearMemIndex(as);
        Memory* mem = state.memories[memIdx];
        auto dp = decomposeMemPtr(st->getPointerOperand(), memIdx);
        Expression* baseExpr =
          dp.baseVal ? getVal(dp.baseVal)
                     : makeIntConst(mem->is64() ? 64 : 32, 0);
        llvm::Type* valTy = st->getValueOperand()->getType();
        unsigned bytes = memAccessBytes(valTy);
        Type wasmValTy = llvmValToWasmType(valTy);
        return builder.makeStore(
          bytes, Address(dp.constOffset), /*align=*/1, baseExpr,
          getVal(st->getValueOperand()), wasmValTy, mem->name);
      }
      case llvm::Instruction::Add:
      case llvm::Instruction::Sub:
      case llvm::Instruction::Mul:
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr:
      case llvm::Instruction::UDiv:
      case llvm::Instruction::SDiv:
      case llvm::Instruction::URem:
      case llvm::Instruction::SRem: {
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
          unsigned ew = vt->getElementType()->getIntegerBitWidth();
          Expression* l = getVal(inst.getOperand(0));
          Expression* r = getVal(inst.getOperand(1));
          switch (inst.getOpcode()) {
            case llvm::Instruction::And:
              return builder.makeBinary(AndVec128, l, r);
            case llvm::Instruction::Or:
              return builder.makeBinary(OrVec128, l, r);
            case llvm::Instruction::Xor:
              return builder.makeBinary(XorVec128, l, r);
            case llvm::Instruction::Add: {
              BinaryOp op = ew == 8    ? AddVecI8x16
                            : ew == 16 ? AddVecI16x8
                            : ew == 32 ? AddVecI32x4
                                       : AddVecI64x2;
              return builder.makeBinary(op, l, r);
            }
            case llvm::Instruction::Sub: {
              BinaryOp op = ew == 8    ? SubVecI8x16
                            : ew == 16 ? SubVecI16x8
                            : ew == 32 ? SubVecI32x4
                                       : SubVecI64x2;
              return builder.makeBinary(op, l, r);
            }
            case llvm::Instruction::Mul: {
              BinaryOp op =
                ew == 16 ? MulVecI16x8 : (ew == 32 ? MulVecI32x4 : MulVecI64x2);
              return builder.makeBinary(op, l, r);
            }
            case llvm::Instruction::Shl:
            case llvm::Instruction::LShr:
            case llvm::Instruction::AShr: {
              auto* c = llvm::cast<llvm::Constant>(inst.getOperand(1));
              uint32_t amt = static_cast<uint32_t>(
                llvm::cast<llvm::ConstantInt>(c->getSplatValue())->getZExtValue());
              SIMDShiftOp op;
              if (inst.getOpcode() == llvm::Instruction::Shl) {
                op = ew == 8    ? ShlVecI8x16
                     : ew == 16 ? ShlVecI16x8
                     : ew == 32 ? ShlVecI32x4
                                : ShlVecI64x2;
              } else if (inst.getOpcode() == llvm::Instruction::LShr) {
                op = ew == 8    ? ShrUVecI8x16
                     : ew == 16 ? ShrUVecI16x8
                     : ew == 32 ? ShrUVecI32x4
                                : ShrUVecI64x2;
              } else {
                op = ew == 8    ? ShrSVecI8x16
                     : ew == 16 ? ShrSVecI16x8
                     : ew == 32 ? ShrSVecI32x4
                                : ShrSVecI64x2;
              }
              return builder.makeSIMDShift(
                op, l, builder.makeConst(Literal(amt)));
            }
            default:
              WASM_UNREACHABLE("unexpected vector int binop");
          }
        }
        unsigned width = inst.getType()->getIntegerBitWidth();
        bool is64 = width > 32;
        Expression* l = getVal(inst.getOperand(0));
        Expression* r = getVal(inst.getOperand(1));
        switch (inst.getOpcode()) {
          case llvm::Instruction::Add:
            return maskToWidth(
              builder.makeBinary(is64 ? AddInt64 : AddInt32, l, r), width);
          case llvm::Instruction::Sub:
            return maskToWidth(
              builder.makeBinary(is64 ? SubInt64 : SubInt32, l, r), width);
          case llvm::Instruction::Mul:
            return maskToWidth(
              builder.makeBinary(is64 ? MulInt64 : MulInt32, l, r), width);
          case llvm::Instruction::And:
            return builder.makeBinary(is64 ? AndInt64 : AndInt32, l, r);
          case llvm::Instruction::Or:
            return builder.makeBinary(is64 ? OrInt64 : OrInt32, l, r);
          case llvm::Instruction::Xor:
            return builder.makeBinary(is64 ? XorInt64 : XorInt32, l, r);
          case llvm::Instruction::Shl:
            return maskToWidth(
              builder.makeBinary(is64 ? ShlInt64 : ShlInt32, l, r), width);
          case llvm::Instruction::LShr:
            return builder.makeBinary(is64 ? ShrUInt64 : ShrUInt32, l, r);
          case llvm::Instruction::AShr:
            return maskToWidth(
              builder.makeBinary(
                is64 ? ShrSInt64 : ShrSInt32, signExtendFromWidth(l, width), r),
              width);
          case llvm::Instruction::UDiv:
            return builder.makeBinary(is64 ? DivUInt64 : DivUInt32, l, r);
          case llvm::Instruction::URem:
            return builder.makeBinary(is64 ? RemUInt64 : RemUInt32, l, r);
          case llvm::Instruction::SDiv:
            return maskToWidth(
              builder.makeBinary(is64 ? DivSInt64 : DivSInt32,
                                 signExtendFromWidth(l, width),
                                 signExtendFromWidth(r, width)),
              width);
          case llvm::Instruction::SRem:
            return maskToWidth(
              builder.makeBinary(is64 ? RemSInt64 : RemSInt32,
                                 signExtendFromWidth(l, width),
                                 signExtendFromWidth(r, width)),
              width);
          default:
            WASM_UNREACHABLE("unexpected int binop");
        }
      }
      case llvm::Instruction::FNeg:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
          return builder.makeUnary(
            vt->getElementType()->isDoubleTy() ? NegVecF64x2 : NegVecF32x4,
            getVal(inst.getOperand(0)));
        }
        return builder.makeUnary(
          inst.getType()->isDoubleTy() ? NegFloat64 : NegFloat32,
          getVal(inst.getOperand(0)));
      case llvm::Instruction::FAdd:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
          return builder.makeBinary(
            vt->getElementType()->isDoubleTy() ? AddVecF64x2 : AddVecF32x4,
            getVal(inst.getOperand(0)),
            getVal(inst.getOperand(1)));
        }
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? AddFloat64 : AddFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
      case llvm::Instruction::FSub:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
          return builder.makeBinary(
            vt->getElementType()->isDoubleTy() ? SubVecF64x2 : SubVecF32x4,
            getVal(inst.getOperand(0)),
            getVal(inst.getOperand(1)));
        }
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? SubFloat64 : SubFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
      case llvm::Instruction::FMul:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
          return builder.makeBinary(
            vt->getElementType()->isDoubleTy() ? MulVecF64x2 : MulVecF32x4,
            getVal(inst.getOperand(0)),
            getVal(inst.getOperand(1)));
        }
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? MulFloat64 : MulFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
      case llvm::Instruction::FDiv:
        if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(inst.getType())) {
          return builder.makeBinary(
            vt->getElementType()->isDoubleTy() ? DivVecF64x2 : DivVecF32x4,
            getVal(inst.getOperand(0)),
            getVal(inst.getOperand(1)));
        }
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? DivFloat64 : DivFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
      case llvm::Instruction::ExtractElement: {
        auto* ee = llvm::cast<llvm::ExtractElementInst>(&inst);
        auto* vt =
          llvm::cast<llvm::FixedVectorType>(ee->getVectorOperand()->getType());
        uint8_t idx = static_cast<uint8_t>(
          llvm::cast<llvm::ConstantInt>(ee->getIndexOperand())->getZExtValue());
        const llvm::Type* elem = vt->getElementType();
        SIMDExtractOp op;
        if (elem->isIntegerTy(8)) {
          op = ExtractLaneUVecI8x16;
        } else if (elem->isIntegerTy(16)) {
          op = ExtractLaneUVecI16x8;
        } else if (elem->isIntegerTy(32)) {
          op = ExtractLaneVecI32x4;
        } else if (elem->isIntegerTy(64)) {
          op = ExtractLaneVecI64x2;
        } else if (elem->isFloatTy()) {
          op = ExtractLaneVecF32x4;
        } else {
          op = ExtractLaneVecF64x2;
        }
        return builder.makeSIMDExtract(op, getVal(ee->getVectorOperand()), idx);
      }
      case llvm::Instruction::InsertElement: {
        auto* ie = llvm::cast<llvm::InsertElementInst>(&inst);
        auto* vt = llvm::cast<llvm::FixedVectorType>(ie->getType());
        uint8_t idx = static_cast<uint8_t>(
          llvm::cast<llvm::ConstantInt>(ie->getOperand(2))->getZExtValue());
        const llvm::Type* elem = vt->getElementType();
        SIMDReplaceOp op;
        if (elem->isIntegerTy(8)) {
          op = ReplaceLaneVecI8x16;
        } else if (elem->isIntegerTy(16)) {
          op = ReplaceLaneVecI16x8;
        } else if (elem->isIntegerTy(32)) {
          op = ReplaceLaneVecI32x4;
        } else if (elem->isIntegerTy(64)) {
          op = ReplaceLaneVecI64x2;
        } else if (elem->isFloatTy()) {
          op = ReplaceLaneVecF32x4;
        } else {
          op = ReplaceLaneVecF64x2;
        }
        return builder.makeSIMDReplace(
          op, getVal(ie->getOperand(0)), idx, getVal(ie->getOperand(1)));
      }
      case llvm::Instruction::ShuffleVector: {
        auto* sv = llvm::cast<llvm::ShuffleVectorInst>(&inst);
        auto* vt = llvm::cast<llvm::FixedVectorType>(sv->getType());
        unsigned lanes = vt->getNumElements();
        unsigned laneBytes = 16 / lanes;
        std::array<uint8_t, 16> byteMask{};
        auto mask = sv->getShuffleMask();
        for (unsigned i = 0; i < lanes; ++i) {
          int m = mask[i];
          if (m < 0 || m >= static_cast<int>(2 * lanes)) {
            m = 0;
          }
          for (unsigned b = 0; b < laneBytes; ++b) {
            byteMask[i * laneBytes + b] =
              static_cast<uint8_t>(m * laneBytes + b);
          }
        }
        return builder.makeSIMDShuffle(
          getVal(sv->getOperand(0)), getVal(sv->getOperand(1)), byteMask);
      }
      case llvm::Instruction::Trunc: {
        unsigned srcW = inst.getOperand(0)->getType()->getIntegerBitWidth();
        unsigned dstW = inst.getType()->getIntegerBitWidth();
        Expression* v = getVal(inst.getOperand(0));
        if (srcW > 32 && dstW <= 32) {
          v = builder.makeUnary(WrapInt64, v);
        }
        return maskToWidth(v, dstW);
      }
      case llvm::Instruction::ZExt: {
        unsigned srcW = inst.getOperand(0)->getType()->getIntegerBitWidth();
        unsigned dstW = inst.getType()->getIntegerBitWidth();
        Expression* v = getVal(inst.getOperand(0));
        if (srcW <= 32 && dstW > 32) {
          return builder.makeUnary(ExtendUInt32, v);
        }
        return v;
      }
      case llvm::Instruction::SExt: {
        unsigned srcW = inst.getOperand(0)->getType()->getIntegerBitWidth();
        unsigned dstW = inst.getType()->getIntegerBitWidth();
        Expression* v = signExtendFromWidth(getVal(inst.getOperand(0)), srcW);
        if (srcW <= 32 && dstW > 32) {
          v = builder.makeUnary(ExtendSInt32, v);
        }
        return maskToWidth(v, dstW);
      }
      case llvm::Instruction::FPToUI:
      case llvm::Instruction::FPToSI: {
        bool isSigned = inst.getOpcode() == llvm::Instruction::FPToSI;
        bool src64 = inst.getOperand(0)->getType()->isDoubleTy();
        unsigned dstW = inst.getType()->getIntegerBitWidth();
        bool dst64 = dstW > 32;
        UnaryOp op;
        if (isSigned) {
          op = dst64
                 ? (src64 ? TruncSatSFloat64ToInt64 : TruncSatSFloat32ToInt64)
                 : (src64 ? TruncSatSFloat64ToInt32 : TruncSatSFloat32ToInt32);
        } else {
          op = dst64
                 ? (src64 ? TruncSatUFloat64ToInt64 : TruncSatUFloat32ToInt64)
                 : (src64 ? TruncSatUFloat64ToInt32 : TruncSatUFloat32ToInt32);
        }
        return maskToWidth(builder.makeUnary(op, getVal(inst.getOperand(0))), dstW);
      }
      case llvm::Instruction::UIToFP:
      case llvm::Instruction::SIToFP: {
        bool isSigned = inst.getOpcode() == llvm::Instruction::SIToFP;
        unsigned srcW = inst.getOperand(0)->getType()->getIntegerBitWidth();
        bool src64 = srcW > 32;
        bool dst64 = inst.getType()->isDoubleTy();
        Expression* v = getVal(inst.getOperand(0));
        if (isSigned) {
          v = signExtendFromWidth(v, srcW);
        }
        UnaryOp op;
        if (isSigned) {
          op = dst64 ? (src64 ? ConvertSInt64ToFloat64 : ConvertSInt32ToFloat64)
                     : (src64 ? ConvertSInt64ToFloat32 : ConvertSInt32ToFloat32);
        } else {
          op = dst64 ? (src64 ? ConvertUInt64ToFloat64 : ConvertUInt32ToFloat64)
                     : (src64 ? ConvertUInt64ToFloat32 : ConvertUInt32ToFloat32);
        }
        return builder.makeUnary(op, v);
      }
      case llvm::Instruction::FPTrunc:
        return builder.makeUnary(DemoteFloat64, getVal(inst.getOperand(0)));
      case llvm::Instruction::FPExt:
        return builder.makeUnary(PromoteFloat32, getVal(inst.getOperand(0)));
      case llvm::Instruction::BitCast: {
        auto* srcTy = inst.getOperand(0)->getType();
        auto* dstTy = inst.getType();
        Expression* v = getVal(inst.getOperand(0));
        if (srcTy == dstTy ||
            (isSupportedLinearMemPtr(srcTy) && isSupportedLinearMemPtr(dstTy)) ||
            (isSupportedVec128Type(srcTy) && isSupportedVec128Type(dstTy))) {
          return v;
        }
        if (srcTy->isFloatTy() && dstTy->isIntegerTy(32)) {
          return builder.makeUnary(ReinterpretFloat32, v);
        }
        if (srcTy->isDoubleTy() && dstTy->isIntegerTy(64)) {
          return builder.makeUnary(ReinterpretFloat64, v);
        }
        if (srcTy->isIntegerTy(32) && dstTy->isFloatTy()) {
          return builder.makeUnary(ReinterpretInt32, v);
        }
        if (srcTy->isIntegerTy(64) && dstTy->isDoubleTy()) {
          return builder.makeUnary(ReinterpretInt64, v);
        }
        WASM_UNREACHABLE("unexpected scalar bitcast");
      }
      case llvm::Instruction::ICmp: {
        return lowerICmp(llvm::cast<llvm::ICmpInst>(&inst));
      }
      case llvm::Instruction::FCmp: {
        return lowerFCmp(llvm::cast<llvm::FCmpInst>(&inst), outBlock);
      }
      case llvm::Instruction::Select: {
        const llvm::Value* tv = inst.getOperand(1);
        const llvm::Value* fv = inst.getOperand(2);
        if (llvm::isa<llvm::UndefValue>(tv) && !llvm::isa<llvm::UndefValue>(fv)) {
          return getVal(fv);
        }
        if (llvm::isa<llvm::UndefValue>(fv) && !llvm::isa<llvm::UndefValue>(tv)) {
          return getVal(tv);
        }
        Expression* t = getVal(tv);
        Expression* f = getVal(fv);
        Expression* c = getVal(inst.getOperand(0));
        return builder.makeSelect(c, t, f);
      }
      case llvm::Instruction::Freeze:
        if (isSupportedRefPtr(inst.getType()) &&
            llvm::isa<llvm::UndefValue>(inst.getOperand(0))) {
          // freeze poison/undef must produce a well-defined value, not trap.
          return builder.makeRefNull(bottomHeapTypeForRefAddrSpace(
            inst.getType()->getPointerAddressSpace()));
        }
        return getVal(inst.getOperand(0));
      case llvm::Instruction::ExtractValue: {
        auto* ev = llvm::cast<llvm::ExtractValueInst>(&inst);
        return getTupleElemVal(ev->getAggregateOperand(), ev->getIndices()[0]);
      }
      case llvm::Instruction::Call: {
        auto* call = llvm::cast<llvm::CallInst>(&inst);
        auto* callee = call->getCalledFunction();
        if (auto it = state.opaqueOps.find(callee); it != state.opaqueOps.end()) {
          return lowerOpaqueCall(call, it->second);
        }
        return lowerIntrinsic(call, callee->getIntrinsicID(), outBlock);
      }
      default:
        WASM_UNREACHABLE("unexpected instruction opcode");
    }
  }

  // ---- Elide @__byn.check_mem Calls Covered by a Paired Load/Store ----

  void computeElidedCheckMems(const llvm::BasicBlock* bb) {
    for (auto it = bb->begin(), end = bb->end(); it != end; ++it) {
      auto* call = llvm::dyn_cast<llvm::CallInst>(&*it);
      if (!call) {
        continue;
      }
      auto* callee = call->getCalledFunction();
      auto opIt = state.opaqueOps.find(callee);
      if (opIt == state.opaqueOps.end() ||
          opIt->second.kind != OpaqueOpKind::CheckMem) {
        continue;
      }
      unsigned checkMemIdx = opIt->second.memIdx;
      const llvm::Value* checkBase = call->getArgOperand(0);
      uint64_t checkOff =
        llvm::cast<llvm::ConstantInt>(call->getArgOperand(1))->getZExtValue();
      uint32_t checkBytes = static_cast<uint32_t>(
        llvm::cast<llvm::ConstantInt>(call->getArgOperand(2))->getZExtValue());

      uint64_t maxOff = state.memories[checkMemIdx]->is64()
                          ? std::numeric_limits<uint64_t>::max()
                          : uint64_t(std::numeric_limits<uint32_t>::max());

      auto normalizeBaseOff = [&](const llvm::Value*& base, uint64_t& off) {
        if (auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(base)) {
          uint64_t c = ci->getZExtValue();
          if (c <= maxOff - off) {
            off += c;
            base = nullptr;
          }
        }
      };

      // Normalize constant bases into offsets to match LLVM folding
      // gep(gep(@__byn.mem, C1), C2) -> gep(@__byn.mem, C1 + C2).
      normalizeBaseOff(checkBase, checkOff);

      auto coversCheck = [&](DecomposedPtr dp, unsigned accessBytes) {
        normalizeBaseOff(dp.baseVal, dp.constOffset);
        if (dp.baseVal != checkBase) {
          return false;
        }
        // In Wasm, effective address + access size is evaluated without wrap.
        // If access end >= check end with the same base, the access traps in a
        // superset of cases and executes immediately next with no intervening
        // side effects, so the explicit check is redundant.
        return (__uint128_t(dp.constOffset) + accessBytes) >=
               (__uint128_t(checkOff) + checkBytes);
      };

      // Scan forward until the first potentially-trapping or side-effecting
      // instruction. If that instruction is a Load/Store on the same memory
      // and base covering the check's upper bound, Wasm checks bounds natively!
      for (auto scan = std::next(it); scan != end; ++scan) {
        const llvm::Instruction& other = *scan;
        if (other.isTerminator()) {
          break;
        }
        if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&other)) {
          if (isLinearMemAddrSpace(ld->getPointerAddressSpace()) &&
              linearMemIndex(ld->getPointerAddressSpace()) == checkMemIdx) {
            auto dp = decomposeMemPtr(ld->getPointerOperand(), checkMemIdx);
            if (coversCheck(dp, memAccessBytes(ld->getType()))) {
              elidedCheckMems.insert(call);
            }
            break;
          }
          // Global load cannot trap; keep scanning.
          continue;
        }
        if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&other)) {
          if (isLinearMemAddrSpace(st->getPointerAddressSpace()) &&
              linearMemIndex(st->getPointerAddressSpace()) == checkMemIdx) {
            auto dp = decomposeMemPtr(st->getPointerOperand(), checkMemIdx);
            if (coversCheck(dp, memAccessBytes(st->getValueOperand()->getType()))) {
              elidedCheckMems.insert(call);
            }
          }
          break;
        }
        if (other.mayHaveSideEffects() || other.mayReadFromMemory()) {
          break;
        }
        switch (other.getOpcode()) {
          case llvm::Instruction::UDiv:
          case llvm::Instruction::SDiv:
          case llvm::Instruction::URem:
          case llvm::Instruction::SRem:
          case llvm::Instruction::FPToSI:
          case llvm::Instruction::FPToUI:
            goto stop_scan;
          default:
            break;
        }
      }
    stop_scan:;
    }
  }

  // ---- Intra-Block Mini-Stackification Analysis ----

  static bool isPureForInline(const llvm::Instruction& inst) {
    if (inst.mayHaveSideEffects() || inst.mayReadFromMemory() ||
        inst.isTerminator() || llvm::isa<llvm::PHINode>(&inst)) {
      return false;
    }
    switch (inst.getOpcode()) {
      case llvm::Instruction::UDiv:
      case llvm::Instruction::SDiv:
      case llvm::Instruction::URem:
      case llvm::Instruction::SRem:
      case llvm::Instruction::FPToSI:
      case llvm::Instruction::FPToUI:
      case llvm::Instruction::Call:
      case llvm::Instruction::GetElementPtr:
      case llvm::Instruction::Load:
      case llvm::Instruction::Store:
      case llvm::Instruction::InsertValue:
      case llvm::Instruction::ExtractValue:
        return false;
      default:
        return true;
    }
  }

  void computeInlinedInsts(const llvm::BasicBlock* bb) {
    for (const auto& inst : *bb) {
      if (earlyIVByStep.contains(&inst)) {
        continue;
      }
      if (!isPureForInline(inst) || inst.getType()->isVoidTy() ||
          !isSupportedScalarType(inst.getType())) {
        continue;
      }
      if (!inst.hasOneUse()) {
        continue;
      }
      const auto* user = llvm::dyn_cast<llvm::Instruction>(*inst.user_begin());
      if (!user || user->getParent() != bb || llvm::isa<llvm::PHINode>(user)) {
        continue;
      }
      if (llvm::isa<llvm::SwitchInst>(user) ||
          llvm::isa<llvm::GetElementPtrInst>(user)) {
        continue;
      }
      if (auto* br = llvm::dyn_cast<llvm::BranchInst>(user);
          br && br->isConditional()) {
        continue;
      }
      if (auto* icmp = llvm::dyn_cast<llvm::ICmpInst>(user);
          icmp && deferredBranchICmps.contains(icmp)) {
        continue;
      }
      // Do not inline an add nuw used by a GEP (decomposeMemPtr looks through it).
      if (inst.getOpcode() == llvm::Instruction::Add) {
        if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
          (void)gep;
          continue;
        }
      }
      inlinedInsts.insert(&inst);
    }
  }

  // ---- PHI Parallel Copy Sequentialization ----

  bool isConstantLike(const llvm::Value* v) const {
    return llvm::isa<llvm::ConstantInt>(v) || llvm::isa<llvm::ConstantFP>(v) ||
           llvm::isa<llvm::GlobalVariable>(v) ||
           llvm::isa<llvm::ConstantPointerNull>(v) ||
           llvm::isa<llvm::ConstantDataVector>(v) ||
           llvm::isa<llvm::ConstantVector>(v) ||
           llvm::isa<llvm::ConstantAggregateZero>(v) ||
           llvm::isa<llvm::ConstantExpr>(v) ||
           getImmutableGlobalLoad(v) != nullptr;
  }

  struct EdgePhiCopies {
    struct RegCopy {
      Index dst;
      Index src;
    };
    struct ConstCopy {
      Index dst;
      const llvm::Value* srcVal;
    };
    struct TupleConstCopy {
      Index dst;
      const llvm::Value* agg;
      unsigned idx;
    };

    std::vector<RegCopy> regCopies;
    std::vector<ConstCopy> constCopies;
    std::vector<TupleConstCopy> tupleConstCopies;

    bool empty() const {
      return regCopies.empty() && constCopies.empty() &&
             tupleConstCopies.empty();
    }
  };

  void appendPhiCopiesForEdge(const llvm::PHINode& phi,
                              const llvm::BasicBlock* pred,
                              EdgePhiCopies& out) const {
    const llvm::Value* incoming = phi.getIncomingValueForBlock(pred);
    if (llvm::isa<llvm::UndefValue>(incoming)) {
      return;
    }
    if (auto* st = llvm::dyn_cast<llvm::StructType>(phi.getType())) {
      const auto& dstLocs = tupleElemLocals.at(&phi);
      for (unsigned i = 0; i < st->getNumElements(); ++i) {
        Index dstLoc = dstLocs[i];
        if (dstLoc == kNoLocal || isTupleElemUndef(incoming, i)) {
          continue;
        }
        if (llvm::isa<llvm::ConstantAggregateZero>(incoming) ||
            llvm::isa<llvm::ConstantStruct>(incoming)) {
          out.tupleConstCopies.push_back(
            EdgePhiCopies::TupleConstCopy{dstLoc, incoming, i});
        } else {
          Index srcLoc = tupleElemLocals.at(incoming)[i];
          if (srcLoc != kNoLocal && srcLoc != dstLoc) {
            out.regCopies.push_back(EdgePhiCopies::RegCopy{dstLoc, srcLoc});
          }
        }
      }
      return;
    }

    Index dstLoc = valueLocals.at(&phi);

    if (isConstantLike(incoming)) {
      out.constCopies.push_back(EdgePhiCopies::ConstCopy{dstLoc, incoming});
    } else {
      Index srcLoc = getReadLocal(incoming);
      assert(srcLoc != kNoLocal);
      if (srcLoc != dstLoc) {
        out.regCopies.push_back(EdgePhiCopies::RegCopy{dstLoc, srcLoc});
      }
    }
  }

  Expression* emitPhiCopies(EdgePhiCopies copies) {
    if (copies.empty()) {
      return nullptr;
    }

    auto* block = builder.makeBlock();
    auto& regCopies = copies.regCopies;
    while (!regCopies.empty()) {
      int readyIdx = -1;
      for (size_t i = 0; i < regCopies.size(); ++i) {
        bool dstRead = false;
        for (size_t j = 0; j < regCopies.size(); ++j) {
          if (regCopies[j].src == regCopies[i].dst) {
            dstRead = true;
            break;
          }
        }
        if (!dstRead) {
          readyIdx = static_cast<int>(i);
          break;
        }
      }
      if (readyIdx != -1) {
        auto c = regCopies[readyIdx];
        regCopies.erase(regCopies.begin() + readyIdx);
        block->list.push_back(builder.makeLocalSet(
          c.dst, builder.makeLocalGet(c.src, getLocalType(c.src))));
      } else {
        auto c = regCopies.back();
        Type dstTy = getLocalType(c.dst);
        Index tmp = allocLocal(dstTy);
        block->list.push_back(
          builder.makeLocalSet(tmp, builder.makeLocalGet(c.dst, dstTy)));
        for (auto& other : regCopies) {
          if (other.src == c.dst) {
            other.src = tmp;
          }
        }
      }
    }

    for (const auto& c : copies.constCopies) {
      block->list.push_back(builder.makeLocalSet(c.dst, getVal(c.srcVal)));
    }
    for (const auto& c : copies.tupleConstCopies) {
      block->list.push_back(
        builder.makeLocalSet(c.dst, getTupleElemVal(c.agg, c.idx)));
    }

    block->finalize();
    return block;
  }

  Expression* emitEdgePhis(const llvm::BasicBlock* pred,
                           const llvm::BasicBlock* succ) {
    EdgePhiCopies copies;
    for (const auto& phi : succ->phis()) {
      appendPhiCopiesForEdge(phi, pred, copies);
    }
    return emitPhiCopies(std::move(copies));
  }

  bool blockHasWasmCall(const llvm::BasicBlock* bb) const {
    for (const auto& inst : *bb) {
      auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (!call) {
        continue;
      }
      auto* callee = call->getCalledFunction();
      if (!callee) {
        return true;
      }
      if (auto it = state.opaqueOps.find(callee); it != state.opaqueOps.end()) {
        switch (it->second.kind) {
          case OpaqueOpKind::Call:
          case OpaqueOpKind::ReturnCall:
          case OpaqueOpKind::CallIndirect:
          case OpaqueOpKind::ReturnCallIndirect:
          case OpaqueOpKind::CallRef:
          case OpaqueOpKind::ReturnCallRef:
            return true;
          default:
            break;
        }
      }
    }
    return false;
  }

  Expression* lowerICmp(
    const llvm::ICmpInst* icmp,
    const std::unordered_map<Index, Index>* savedLocs = nullptr) {
    auto getOpVal = [&](const llvm::Value* v) -> Expression* {
      if (savedLocs) {
        Index loc = getReadLocal(v);
        if (loc != kNoLocal) {
          if (auto sit = savedLocs->find(loc); sit != savedLocs->end()) {
            return builder.makeLocalGet(sit->second, getLocalType(sit->second));
          }
        }
      }
      return getVal(v);
    };

    auto pred = icmp->getPredicate();
    if (invertedBranchICmps.contains(icmp)) {
      pred = llvm::CmpInst::getInversePredicate(pred);
    }
    if (isSupportedRefPtr(icmp->getOperand(0)->getType())) {
      const llvm::Value* l = icmp->getOperand(0);
      const llvm::Value* r = icmp->getOperand(1);
      bool isNe = pred == llvm::CmpInst::ICMP_NE;
      bool lNull = llvm::isa<llvm::ConstantPointerNull>(l);
      bool rNull = llvm::isa<llvm::ConstantPointerNull>(r);
      if (lNull && rNull) {
        return builder.makeConst(Literal(int32_t(isNe ? 0 : 1)));
      }
      if (lNull || rNull) {
        Expression* isNull = builder.makeRefIsNull(getOpVal(lNull ? r : l));
        return isNe ? static_cast<Expression*>(
                        builder.makeUnary(EqZInt32, isNull))
                    : isNull;
      }
      Expression* eq = builder.makeRefEq(getOpVal(l), getOpVal(r));
      return isNe ? static_cast<Expression*>(builder.makeUnary(EqZInt32, eq))
                  : eq;
    }
    unsigned width = llvmIntOrPtrWidth(icmp->getOperand(0)->getType());
    bool is64 = width > 32;
    Expression* l = getOpVal(icmp->getOperand(0));
    Expression* r = getOpVal(icmp->getOperand(1));
    if (llvm::CmpInst::isSigned(pred)) {
      l = signExtendFromWidth(l, width);
      r = signExtendFromWidth(r, width);
    }
    BinaryOp op;
    switch (pred) {
      case llvm::CmpInst::ICMP_EQ:
        op = is64 ? EqInt64 : EqInt32;
        break;
      case llvm::CmpInst::ICMP_NE:
        op = is64 ? NeInt64 : NeInt32;
        break;
      case llvm::CmpInst::ICMP_ULT:
        op = is64 ? LtUInt64 : LtUInt32;
        break;
      case llvm::CmpInst::ICMP_ULE:
        op = is64 ? LeUInt64 : LeUInt32;
        break;
      case llvm::CmpInst::ICMP_UGT:
        op = is64 ? GtUInt64 : GtUInt32;
        break;
      case llvm::CmpInst::ICMP_UGE:
        op = is64 ? GeUInt64 : GeUInt32;
        break;
      case llvm::CmpInst::ICMP_SLT:
        op = is64 ? LtSInt64 : LtSInt32;
        break;
      case llvm::CmpInst::ICMP_SLE:
        op = is64 ? LeSInt64 : LeSInt32;
        break;
      case llvm::CmpInst::ICMP_SGT:
        op = is64 ? GtSInt64 : GtSInt32;
        break;
      case llvm::CmpInst::ICMP_SGE:
        op = is64 ? GeSInt64 : GeSInt32;
        break;
      default:
        WASM_UNREACHABLE("unexpected icmp predicate");
    }
    return builder.makeBinary(op, l, r);
  }

  void computeBranchOptInfo() {
    for (const auto* bb : rpoBlocks) {
      auto* br = llvm::dyn_cast<llvm::BranchInst>(bb->getTerminator());
      if (!br || !br->isConditional() ||
          br->getSuccessor(0) == br->getSuccessor(1)) {
        continue;
      }
      const auto* trueBB = br->getSuccessor(0);
      const auto* falseBB = br->getSuccessor(1);
      size_t bbIdx = rpoIndex.at(bb);
      bool flipBackedge =
        rpoIndex.at(falseBB) <= bbIdx && rpoIndex.at(trueBB) > bbIdx;
      bool directBackedge =
        rpoIndex.at(trueBB) <= bbIdx && rpoIndex.at(falseBB) > bbIdx;
      if (flipBackedge) {
        invertedBranches.insert(br);
      }
      if (flipBackedge || directBackedge) {
        if (auto* icmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
            icmp && icmp->getParent() == bb && icmp->hasOneUse()) {
          if (flipBackedge) {
            invertedBranchICmps.insert(icmp);
          }
          deferredBranchICmps.insert(icmp);
        }
      }
    }
  }

  void computeEarlyIVUpdates() {
    for (const auto* bb : rpoBlocks) {
      auto* br = llvm::dyn_cast<llvm::BranchInst>(bb->getTerminator());
      if (!br || !br->isConditional() ||
          br->getSuccessor(0) == br->getSuccessor(1)) {
        continue;
      }
      const auto* header = br->getSuccessor(0);
      const auto* exitBB = br->getSuccessor(1);
      if (invertedBranches.contains(br)) {
        std::swap(header, exitBB);
      }
      size_t bbIdx = rpoIndex.at(bb);
      if (!(rpoIndex.at(header) <= bbIdx && rpoIndex.at(exitBB) > bbIdx)) {
        continue;
      }
      if (header->phis().empty()) {
        continue;
      }
      // Require `bb` to be the unique backedge predecessor of `header` so no
      // other backedge can hoist a conflicting write to `phi`'s local.
      size_t headerIdx = rpoIndex.at(header);
      bool uniqueBackedge = true;
      for (const auto* pred : llvm::predecessors(header)) {
        auto it = rpoIndex.find(pred);
        if (it == rpoIndex.end()) {
          continue;
        }
        if (it->second >= headerIdx && pred != bb) {
          uniqueBackedge = false;
          break;
        }
      }
      if (!uniqueBackedge) {
        continue;
      }

      for (const auto& phi : header->phis()) {
        if (earlyIVPhis.contains(&phi)) {
          continue;
        }
        auto* intTy = llvm::dyn_cast<llvm::IntegerType>(phi.getType());
        if (!intTy ||
            (intTy->getBitWidth() != 32 && intTy->getBitWidth() != 64)) {
          continue;
        }
        auto* stepInst =
          llvm::dyn_cast<llvm::BinaryOperator>(phi.getIncomingValueForBlock(bb));
        if (!stepInst || stepInst->getParent() != header ||
            earlyIVByStep.contains(stepInst)) {
          continue;
        }
        auto opc = stepInst->getOpcode();
        if (opc != llvm::Instruction::Add && opc != llvm::Instruction::Sub) {
          continue;
        }
        const llvm::Value* other = nullptr;
        if (stepInst->getOperand(0) == &phi) {
          other = stepInst->getOperand(1);
        } else if (opc == llvm::Instruction::Add &&
                   stepInst->getOperand(1) == &phi) {
          other = stepInst->getOperand(0);
        } else {
          continue;
        }
        // Require `other` to be available before any instruction in `header`
        // (constant, argument, or defined in a strictly dominating block).
        if (auto* otherInst = llvm::dyn_cast<llvm::Instruction>(other);
            otherInst && otherInst->getParent() == header) {
          continue;
        }
        // Only apply when `phi` has at least one other use besides `stepInst`
        // (e.g., an array index or exit check) so `$old` anchors the step at
        // the top of the loop.
        if (phi.hasOneUse()) {
          continue;
        }
        earlyIVPhis.insert(&phi);
        earlyIVByStep[stepInst] = &phi;
        earlyIVOrderByHeader[header].push_back(stepInst);
      }
    }
  }

  // Returns true if `phi` (defined in `backedgeBB`) may still be read along any
  // path starting with the edge `pred -> exitBB` before `backedgeBB` redefines
  // it. Because every SSA PHINode owns distinct Wasm local(s), a PHI that is
  // dead on the exit edge can safely be updated unconditionally before the
  // branch (after evaluating the branch condition).
  bool isPhiLiveOnExit(
    const llvm::PHINode& phi,
    const llvm::BasicBlock* pred,
    const llvm::BasicBlock* exitBB,
    const std::unordered_set<const llvm::BasicBlock*>& exitReachable,
    const std::vector<const llvm::BasicBlock*>& reentryPreds) const {
    // Walk through GEP / `add nuw` pointer chains as well as direct uses:
    // `decomposeMemPtr()` can look through a GEP/`add nuw` defined inside the
    // loop and emit a direct `local.get` of `phi` at a Load/Store in
    // `exitReachable`.
    std::vector<const llvm::Value*> worklist = {&phi};
    std::unordered_set<const llvm::Value*> visited = {&phi};
    while (!worklist.empty()) {
      const llvm::Value* cur = worklist.back();
      worklist.pop_back();
      for (const llvm::Use& U : cur->uses()) {
        if (auto* userPhi = llvm::dyn_cast<llvm::PHINode>(U.getUser())) {
          const llvm::BasicBlock* incBB = userPhi->getIncomingBlock(U);
          const llvm::BasicBlock* phiBB = userPhi->getParent();
          if ((incBB == pred && phiBB == exitBB) ||
              exitReachable.contains(incBB)) {
            return true;
          }
        } else if (auto* userInst =
                     llvm::dyn_cast<llvm::Instruction>(U.getUser())) {
          if (exitReachable.contains(userInst->getParent())) {
            return true;
          }
          if (llvm::isa<llvm::GetElementPtrInst>(userInst) ||
              (userInst->getOpcode() == llvm::Instruction::Add &&
               llvm::cast<llvm::OverflowingBinaryOperator>(userInst)
                 ->hasNoUnsignedWrap())) {
            if (visited.insert(userInst).second) {
              worklist.push_back(userInst);
            }
          }
        }
      }
    }
    for (const auto* u : reentryPreds) {
      const llvm::Value* inc = phi.getIncomingValueForBlock(u);
      if (llvm::isa<llvm::UndefValue>(inc)) {
        return true;
      }
      if (auto* st = llvm::dyn_cast<llvm::StructType>(phi.getType())) {
        const auto& dstLocs = tupleElemLocals.at(&phi);
        for (unsigned i = 0; i < st->getNumElements(); ++i) {
          if (dstLocs[i] != kNoLocal && isTupleElemUndef(inc, i)) {
            return true;
          }
        }
      }
    }
    return false;
  }

  // Splits edge PHI copies for a loop backedge `pred -> backedgeBB` (whose
  // sibling edge is `pred -> exitBB`) into copies safe to hoist before the
  // conditional branch (`hoisted`) and copies that must stay on the backedge
  // (`remaining`). Any copy writing a local in `protectedLocs` (locals read by
  // the branch condition itself) stays in `remaining` so we neither clobber the
  // condition nor introduce extra temp-save copies and speculative updates.
  void splitBackedgePhis(const llvm::BasicBlock* pred,
                         const llvm::BasicBlock* backedgeBB,
                         const llvm::BasicBlock* exitBB,
                         const std::unordered_set<Index>& protectedLocs,
                         EdgePhiCopies& hoisted,
                         EdgePhiCopies& remaining) const {
    if (backedgeBB->phis().empty()) {
      return;
    }

    std::unordered_set<const llvm::BasicBlock*> exitReachable;
    std::vector<const llvm::BasicBlock*> reentryPreds;
    std::vector<const llvm::BasicBlock*> worklist = {exitBB};
    exitReachable.insert(exitBB);
    while (!worklist.empty()) {
      const auto* u = worklist.back();
      worklist.pop_back();
      bool hitsBackedge = false;
      for (const auto* v : llvm::successors(u)) {
        if (v == backedgeBB) {
          hitsBackedge = true;
        } else if (exitReachable.insert(v).second) {
          worklist.push_back(v);
        }
      }
      if (hitsBackedge) {
        reentryPreds.push_back(u);
      }
    }

    for (const auto& phi : backedgeBB->phis()) {
      if (isPhiLiveOnExit(phi, pred, exitBB, exitReachable, reentryPreds)) {
        appendPhiCopiesForEdge(phi, pred, remaining);
      } else {
        appendPhiCopiesForEdge(phi, pred, hoisted);
      }
    }

    // Hoisted copies run before remaining copies and before a deferred branch
    // condition, so no hoisted copy may overwrite a source local read by any
    // remaining copy or by `protectedLocs`.
    if (!hoisted.empty() &&
        (!remaining.regCopies.empty() || !protectedLocs.empty())) {
      std::unordered_set<Index> remainingSrcs = protectedLocs;
      for (const auto& c : remaining.regCopies) {
        remainingSrcs.insert(c.src);
      }
      bool changed = true;
      while (changed) {
        changed = false;
        for (size_t i = 0; i < hoisted.regCopies.size();) {
          if (remainingSrcs.contains(hoisted.regCopies[i].dst)) {
            auto c = hoisted.regCopies[i];
            hoisted.regCopies.erase(hoisted.regCopies.begin() + i);
            remaining.regCopies.push_back(c);
            remainingSrcs.insert(c.src);
            changed = true;
          } else {
            ++i;
          }
        }
        for (size_t i = 0; i < hoisted.constCopies.size();) {
          if (remainingSrcs.contains(hoisted.constCopies[i].dst)) {
            remaining.constCopies.push_back(hoisted.constCopies[i]);
            hoisted.constCopies.erase(hoisted.constCopies.begin() + i);
            changed = true;
          } else {
            ++i;
          }
        }
        for (size_t i = 0; i < hoisted.tupleConstCopies.size();) {
          if (remainingSrcs.contains(hoisted.tupleConstCopies[i].dst)) {
            remaining.tupleConstCopies.push_back(hoisted.tupleConstCopies[i]);
            hoisted.tupleConstCopies.erase(hoisted.tupleConstCopies.begin() +
                                           i);
            changed = true;
          } else {
            ++i;
          }
        }
      }
    }
  }

  // ---- Dense-Cluster + Binary-Search Switch Lowering ----

  using SwitchCase = std::pair<uint64_t, const llvm::BasicBlock*>;

  void emitSwitchSubtree(CFG::Relooper& relooper,
                         CFG::Block* currCfg,
                         const llvm::BasicBlock* origPred,
                         Index condLoc,
                         unsigned width,
                         const llvm::BasicBlock* defaultBB,
                         const std::vector<SwitchCase>& cases,
                         size_t lo,
                         size_t hi) {
    bool is64 = width > 32;
    Type condTy = is64 ? Type::i64 : Type::i32;
    auto getCond = [&]() { return builder.makeLocalGet(condLoc, condTy); };

    size_t count = hi - lo;
    if (count == 0) {
      currCfg->AddBranchTo(
        cfgBlocks.at(defaultBB), nullptr, emitEdgePhis(origPred, defaultBB));
      return;
    }

    if (count <= 3) {
      InsertOrderedMap<const llvm::BasicBlock*, std::vector<uint64_t>> byTarget;
      for (size_t i = lo; i < hi; ++i) {
        byTarget[cases[i].second].push_back(cases[i].first);
      }
      for (const auto& [dest, vals] : byTarget) {
        Expression* condExpr = nullptr;
        for (uint64_t v : vals) {
          Expression* eq = builder.makeBinary(
            is64 ? EqInt64 : EqInt32, getCond(), makeIntConst(width, v));
          condExpr = condExpr ? builder.makeBinary(OrInt32, condExpr, eq) : eq;
        }
        currCfg->AddBranchTo(
          cfgBlocks.at(dest), condExpr, emitEdgePhis(origPred, dest));
      }
      currCfg->AddBranchTo(
        cfgBlocks.at(defaultBB), nullptr, emitEdgePhis(origPred, defaultBB));
      return;
    }

    uint64_t minVal = cases[lo].first;
    uint64_t maxVal = cases[hi - 1].first;
    uint64_t span = maxVal - minVal;

    if (span <= std::max<uint64_t>(2 * count, 32) && span < 4096) {
      Expression* shifted =
        minVal == 0
          ? static_cast<Expression*>(getCond())
          : static_cast<Expression*>(builder.makeBinary(
              is64 ? SubInt64 : SubInt32, getCond(), makeIntConst(width, minVal)));
      if (is64) {
        Index diffLoc = allocLocal(Type::i64);
        auto* codeBlk = currCfg->Code->cast<Block>();
        codeBlk->list.push_back(builder.makeLocalSet(diffLoc, shifted));
        codeBlk->finalize();
        Expression* outOfRange = builder.makeBinary(
          GtUInt64,
          builder.makeLocalGet(diffLoc, Type::i64),
          builder.makeConst(Literal(span)));
        shifted = builder.makeSelect(
          outOfRange,
          builder.makeConst(Literal(static_cast<uint32_t>(span + 1))),
          builder.makeUnary(WrapInt64,
                            builder.makeLocalGet(diffLoc, Type::i64)));
      }
      currCfg->SwitchCondition = shifted;

      InsertOrderedMap<const llvm::BasicBlock*, std::vector<Index>> byTarget;
      for (size_t i = lo; i < hi; ++i) {
        byTarget[cases[i].second].push_back(
          static_cast<Index>(cases[i].first - minVal));
      }
      for (auto& [dest, indices] : byTarget) {
        currCfg->AddSwitchBranchTo(
          cfgBlocks.at(dest), std::move(indices), emitEdgePhis(origPred, dest));
      }
      currCfg->AddSwitchBranchTo(
        cfgBlocks.at(defaultBB), {}, emitEdgePhis(origPred, defaultBB));
      return;
    }

    size_t mid = lo + count / 2;
    uint64_t pivot = cases[mid].first;
    CFG::Block* leftCfg = relooper.AddBlock(builder.makeBlock());
    CFG::Block* rightCfg = relooper.AddBlock(builder.makeBlock());

    Expression* goLeft = builder.makeBinary(
      is64 ? LtUInt64 : LtUInt32, getCond(), makeIntConst(width, pivot));
    currCfg->AddBranchTo(leftCfg, goLeft);
    currCfg->AddBranchTo(rightCfg, nullptr);

    emitSwitchSubtree(
      relooper, leftCfg, origPred, condLoc, width, defaultBB, cases, lo, mid);
    emitSwitchSubtree(
      relooper, rightCfg, origPred, condLoc, width, defaultBB, cases, mid, hi);
  }

  // ---- Main Lifting Driver ----

  bool run() {
    if (!checkFeasible()) {
      return false;
    }

    if (!recoverTypes()) {
      return false;
    }

    computeBranchOptInfo();
    computeEarlyIVUpdates();
    for (const auto* bb : rpoBlocks) {
      computeInlinedInsts(bb);
      computeElidedCheckMems(bb);
    }

    if (!verifyRefTypes()) {
      return false;
    }

    for (const auto* bb : rpoBlocks) {
      for (const auto& inst : *bb) {
        if (inst.getType()->isVoidTy() || inlinedInsts.contains(&inst) ||
            deferredBranchICmps.contains(
              llvm::dyn_cast<llvm::ICmpInst>(&inst)) ||
            earlyIVByStep.contains(&inst) || getImmutableGlobalLoad(&inst)) {
          continue;
        }
        if (auto* st = llvm::dyn_cast<llvm::StructType>(inst.getType())) {
          unsigned n = st->getNumElements();
          std::vector<Index> locs(n, kNoLocal);
          if (isOverflowIntrinsicCall(&inst)) {
            locs[0] = allocLocal(llvmValToWasmType(st->getElementType(0)));
            locs[1] = allocLocal(Type::i32);
          } else {
            for (unsigned i = 0; i < n; ++i) {
              Type et = getRecoveredTupleElemType(&inst, i);
              if (et != Type::unreachable) {
                locs[i] = allocLocal(et);
              }
            }
          }
          tupleElemLocals[&inst] = std::move(locs);
        } else {
          Type wt = getEffectiveWasmType(&inst);
          valueLocals[&inst] = allocLocal(wt);
          if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&inst);
              phi && earlyIVPhis.contains(phi)) {
            earlyIVPhiToOldLocal[phi] = allocLocal(wt);
          }
        }
      }
    }
    for (const auto& [stepInst, phi] : earlyIVByStep) {
      valueLocals[stepInst] = valueLocals.at(phi);
    }

    CFG::Relooper relooper(state.wasmModule);
    relooper.SetMinSize(state.options.shrinkLevel > 0);
    for (const auto* bb : rpoBlocks) {
      cfgBlocks[bb] = relooper.AddBlock(builder.makeBlock());
    }

    for (const auto* bb : rpoBlocks) {
      CFG::Block* cfgBB = cfgBlocks.at(bb);
      Block* wasmBlk = cfgBB->Code->cast<Block>();
      inlinedExprs.clear();

      if (auto it = earlyIVOrderByHeader.find(bb);
          it != earlyIVOrderByHeader.end()) {
        for (const auto* stepInst : it->second) {
          const llvm::PHINode* phi = earlyIVByStep.at(stepInst);
          Index phiLoc = valueLocals.at(phi);
          Index oldLoc = earlyIVPhiToOldLocal.at(phi);
          wasmBlk->list.push_back(builder.makeLocalSet(
            oldLoc, builder.makeLocalGet(phiLoc, getLocalType(phiLoc))));
          Expression* stepExpr = lowerInstruction(*stepInst, wasmBlk);
          wasmBlk->list.push_back(builder.makeLocalSet(phiLoc, stepExpr));
        }
      }

      for (const auto& inst : *bb) {
        if (llvm::isa<llvm::PHINode>(&inst) || inst.isTerminator() ||
            deferredBranchICmps.contains(
              llvm::dyn_cast<llvm::ICmpInst>(&inst)) ||
            earlyIVByStep.contains(&inst) || getImmutableGlobalLoad(&inst)) {
          continue;
        }

        if (auto* st = llvm::dyn_cast<llvm::StructType>(inst.getType())) {
          const auto& locs = tupleElemLocals.at(&inst);
          unsigned n = st->getNumElements();
          if (isOverflowIntrinsicCall(&inst)) {
            auto* call = llvm::cast<llvm::CallInst>(&inst);
            unsigned width =
              call->getArgOperand(0)->getType()->getIntegerBitWidth();
            Type wt = width > 32 ? Type::i64 : Type::i32;
            Index aLoc = materialize(getVal(call->getArgOperand(0)), wt, wasmBlk);
            Index bLoc = materialize(getVal(call->getArgOperand(1)), wt, wasmBlk);
            emitOverflowIntrinsic(width,
                                  aLoc,
                                  bLoc,
                                  call->getCalledFunction()->getIntrinsicID(),
                                  wasmBlk,
                                  locs[0],
                                  locs[1]);
          } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
            auto* callee = call->getCalledFunction();
            const auto& info = state.opaqueOps.at(callee);
            Expression* callExpr = lowerOpaqueCall(call, info);
            Index tmpLoc = allocLocal(info.resultType);
            wasmBlk->list.push_back(builder.makeLocalSet(tmpLoc, callExpr));
            Type tmpTy = getLocalType(tmpLoc);
            for (unsigned i = 0; i < n; ++i) {
              if (locs[i] != kNoLocal) {
                wasmBlk->list.push_back(builder.makeLocalSet(
                  locs[i],
                  builder.makeTupleExtract(builder.makeLocalGet(tmpLoc, tmpTy),
                                           i)));
              }
            }
          } else if (auto* iv = llvm::dyn_cast<llvm::InsertValueInst>(&inst)) {
            unsigned insertIdx = iv->getIndices()[0];
            for (unsigned i = 0; i < n; ++i) {
              if (locs[i] == kNoLocal) {
                continue;
              }
              if (i == insertIdx) {
                if (!llvm::isa<llvm::UndefValue>(iv->getInsertedValueOperand())) {
                  wasmBlk->list.push_back(builder.makeLocalSet(
                    locs[i], getVal(iv->getInsertedValueOperand())));
                }
              } else if (!isTupleElemUndef(iv->getAggregateOperand(), i)) {
                wasmBlk->list.push_back(builder.makeLocalSet(
                  locs[i], getTupleElemVal(iv->getAggregateOperand(), i)));
              }
            }
          } else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
            Index condLoc =
              materialize(getVal(sel->getCondition()), Type::i32, wasmBlk);
            const llvm::Value* tv = sel->getTrueValue();
            const llvm::Value* fv = sel->getFalseValue();
            for (unsigned i = 0; i < n; ++i) {
              if (locs[i] == kNoLocal) {
                continue;
              }
              bool tUndef = isTupleElemUndef(tv, i);
              bool fUndef = isTupleElemUndef(fv, i);
              if (tUndef && fUndef) {
                continue;
              }
              if (tUndef) {
                wasmBlk->list.push_back(
                  builder.makeLocalSet(locs[i], getTupleElemVal(fv, i)));
              } else if (fUndef) {
                wasmBlk->list.push_back(
                  builder.makeLocalSet(locs[i], getTupleElemVal(tv, i)));
              } else {
                wasmBlk->list.push_back(builder.makeLocalSet(
                  locs[i],
                  builder.makeSelect(builder.makeLocalGet(condLoc, Type::i32),
                                     getTupleElemVal(tv, i),
                                     getTupleElemVal(fv, i))));
              }
            }
          } else if (llvm::isa<llvm::FreezeInst>(&inst)) {
            const llvm::Value* op0 = inst.getOperand(0);
            for (unsigned i = 0; i < n; ++i) {
              if (locs[i] == kNoLocal) {
                continue;
              }
              if (isTupleElemUndef(op0, i)) {
                auto* elemTy = st->getElementType(i);
                Expression* val =
                  isSupportedRefPtr(elemTy)
                    ? static_cast<Expression*>(builder.makeRefNull(
                        bottomHeapTypeForRefAddrSpace(
                          elemTy->getPointerAddressSpace())))
                    : static_cast<Expression*>(builder.makeConst(
                        Literal::makeZero(llvmValToWasmType(elemTy))));
                wasmBlk->list.push_back(builder.makeLocalSet(locs[i], val));
              } else {
                wasmBlk->list.push_back(
                  builder.makeLocalSet(locs[i], getTupleElemVal(op0, i)));
              }
            }
          } else {
            return false;
          }
          continue;
        }

        Expression* expr = lowerInstruction(inst, wasmBlk);
        if (!expr) {
          continue;
        }

        if (inst.getType()->isVoidTy()) {
          wasmBlk->list.push_back(expr);
          if (expr->type == Type::unreachable) {
            break;
          }
        } else if (inlinedInsts.contains(&inst)) {
          inlinedExprs[&inst] = expr;
        } else {
          Index dst = valueLocals.at(&inst);
          wasmBlk->list.push_back(builder.makeLocalSet(dst, expr));
        }
      }

      const llvm::Instruction* term = bb->getTerminator();
      if (wasmBlk->list.empty() ||
          wasmBlk->list.back()->type != Type::unreachable) {
        if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(term)) {
          Expression* retVal = nullptr;
          if (const llvm::Value* rv = ret->getReturnValue()) {
            if (auto* st = llvm::dyn_cast<llvm::StructType>(rv->getType())) {
              std::vector<Expression*> elems;
              elems.reserve(st->getNumElements());
              for (unsigned i = 0; i < st->getNumElements(); ++i) {
                elems.push_back(getTupleElemVal(rv, i));
              }
              retVal = builder.makeTupleMake(elems);
            } else {
              retVal = getVal(rv);
            }
          }
          if (state.region) {
            usedRegionExitLabel = true;
            wasmBlk->list.push_back(
              builder.makeBreak(state.region->exitLabel, retVal));
          } else {
            wasmBlk->list.push_back(builder.makeReturn(retVal));
          }
        } else if (llvm::isa<llvm::UnreachableInst>(term)) {
          wasmBlk->list.push_back(builder.makeUnreachable());
        } else if (auto* br = llvm::dyn_cast<llvm::BranchInst>(term)) {
          if (br->isUnconditional() ||
              br->getSuccessor(0) == br->getSuccessor(1)) {
            const auto* dest = br->getSuccessor(0);
            cfgBB->AddBranchTo(
              cfgBlocks.at(dest), nullptr, emitEdgePhis(bb, dest));
          } else {
            const auto* trueBB = br->getSuccessor(0);
            const auto* falseBB = br->getSuccessor(1);
            const llvm::Value* condVal = br->getCondition();
            auto* deferredICmp = llvm::dyn_cast<llvm::ICmpInst>(condVal);
            if (deferredICmp && !deferredBranchICmps.contains(deferredICmp)) {
              deferredICmp = nullptr;
            }
            if (invertedBranches.contains(br)) {
              std::swap(trueBB, falseBB);
            }

            // When branching on a loop backedge (`trueBB`) vs forward exit
            // (`falseBB`), hoist backedge PHI copies that are dead on the exit
            // edge into `bb`. This removes edge code from the backedge so
            // Relooper can emit a single `br_if` instead of wrapping the
            // backedge in `(if ... (then <phis> (br)))`. When the condition is
            // a deferred single-use ICmp, emit it directly in the branch
            // condition so the VM can fuse compare+branch without a scratch
            // boolean. For call-free latch blocks we save any clobbered ICmp
            // operand into a temp so inclusive-range loops (`cmp old_i, n`)
            // still hoist; when `bb` contains a Wasm call we instead protect
            // the ICmp operands from hoisting so we do not add post-call
            // spills/speculative updates that hurt VM unrolling.
            size_t bbIdx = rpoIndex.at(bb);
            if (rpoIndex.at(trueBB) <= bbIdx && rpoIndex.at(falseBB) > bbIdx) {
              EdgePhiCopies hoisted;
              EdgePhiCopies remaining;
              Expression* condExpr = nullptr;
              if (deferredICmp) {
                std::unordered_set<Index> protectedLocs;
                if (blockHasWasmCall(bb)) {
                  for (unsigned opIdx = 0; opIdx < 2; ++opIdx) {
                    Index loc = getReadLocal(deferredICmp->getOperand(opIdx));
                    if (loc != kNoLocal) {
                      protectedLocs.insert(loc);
                    }
                  }
                }
                splitBackedgePhis(
                  bb, trueBB, falseBB, protectedLocs, hoisted, remaining);
                std::unordered_map<Index, Index> savedLocs;
                if (!hoisted.empty()) {
                  if (protectedLocs.empty()) {
                    std::unordered_set<Index> hoistedDsts;
                    for (const auto& c : hoisted.regCopies) {
                      hoistedDsts.insert(c.dst);
                    }
                    for (const auto& c : hoisted.constCopies) {
                      hoistedDsts.insert(c.dst);
                    }
                    for (const auto& c : hoisted.tupleConstCopies) {
                      hoistedDsts.insert(c.dst);
                    }
                    for (unsigned opIdx = 0; opIdx < 2; ++opIdx) {
                      Index loc = getReadLocal(deferredICmp->getOperand(opIdx));
                      if (loc != kNoLocal && hoistedDsts.contains(loc) &&
                          !savedLocs.contains(loc)) {
                        Type ty = getLocalType(loc);
                        Index saved = allocLocal(ty);
                        wasmBlk->list.push_back(builder.makeLocalSet(
                          saved, builder.makeLocalGet(loc, ty)));
                        savedLocs[loc] = saved;
                      }
                    }
                  }
                  if (Expression* hoistedBlock =
                        emitPhiCopies(std::move(hoisted))) {
                    wasmBlk->list.push_back(hoistedBlock);
                  }
                }
                condExpr = lowerICmp(deferredICmp, &savedLocs);
              } else {
                if (invertedBranches.contains(br)) {
                  if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(condVal)) {
                    condExpr =
                      builder.makeConst(Literal(int32_t(ci->isZero() ? 1 : 0)));
                  } else {
                    condExpr = builder.makeUnary(EqZInt32, getVal(condVal));
                  }
                } else {
                  condExpr = getVal(condVal);
                }
                std::unordered_set<Index> protectedLocs;
                if (auto* lg = condExpr->dynCast<LocalGet>()) {
                  protectedLocs.insert(lg->index);
                } else if (!condExpr->is<Const>()) {
                  Index condLoc = materialize(condExpr, Type::i32, wasmBlk);
                  condExpr = builder.makeLocalGet(condLoc, Type::i32);
                }
                splitBackedgePhis(
                  bb, trueBB, falseBB, protectedLocs, hoisted, remaining);
                if (Expression* hoistedBlock =
                      emitPhiCopies(std::move(hoisted))) {
                  wasmBlk->list.push_back(hoistedBlock);
                }
              }
              cfgBB->AddBranchTo(cfgBlocks.at(trueBB),
                                 condExpr,
                                 emitPhiCopies(std::move(remaining)));
              cfgBB->AddBranchTo(
                cfgBlocks.at(falseBB), nullptr, emitEdgePhis(bb, falseBB));
            } else {
              Expression* condExpr = getVal(condVal);
              if (!condExpr->is<LocalGet>() && !condExpr->is<Const>()) {
                Index condLoc = materialize(condExpr, Type::i32, wasmBlk);
                condExpr = builder.makeLocalGet(condLoc, Type::i32);
              }
              cfgBB->AddBranchTo(
                cfgBlocks.at(trueBB), condExpr, emitEdgePhis(bb, trueBB));
              cfgBB->AddBranchTo(
                cfgBlocks.at(falseBB), nullptr, emitEdgePhis(bb, falseBB));
            }
          }
        } else if (auto* sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
          unsigned width = sw->getCondition()->getType()->getIntegerBitWidth();
          Type condTy = width > 32 ? Type::i64 : Type::i32;
          Index condLoc = materialize(getVal(sw->getCondition()), condTy, wasmBlk);
          const auto* defaultBB = sw->getDefaultDest();
          std::vector<SwitchCase> cases;
          cases.reserve(sw->getNumCases());
          for (const auto& c : sw->cases()) {
            const auto* dest = c.getCaseSuccessor();
            if (dest != defaultBB) {
              cases.emplace_back(c.getCaseValue()->getZExtValue(), dest);
            }
          }
          std::sort(cases.begin(), cases.end(),
                    [](const SwitchCase& a, const SwitchCase& b) {
                      return a.first < b.first;
                    });
          wasmBlk->finalize();
          emitSwitchSubtree(
            relooper, cfgBB, bb, condLoc, width, defaultBB, cases, 0, cases.size());
        } else {
          return false;
        }
      }
      wasmBlk->finalize();
    }

    CFG::Block* entryCfg = cfgBlocks.at(&state.llvmFunc->getEntryBlock());
    relooper.Calculate(entryCfg);

    Index labelHelper = allocLocal(Type::i32);
    CFG::RelooperBuilder relooperBuilder(*state.wasmModule, labelHelper);
    Expression* newBody = relooper.Render(relooperBuilder);

    if (state.region) {
      // Prefix Relooper/switch internal labels so they cannot collide with
      // outer labels or sibling regions in the same function.
      std::unordered_set<Name> reservedNames;
      reservedNames.insert(state.region->exitLabel);
      for (const auto& ol : state.region->outerLabels) {
        reservedNames.insert(ol.name);
      }
      struct LabelPrefixer
        : public PostWalker<LabelPrefixer,
                            UnifiedExpressionVisitor<LabelPrefixer>> {
        const std::string& prefix;
        const std::unordered_set<Name>& reserved;
        bool collided = false;
        LabelPrefixer(const std::string& prefix,
                      const std::unordered_set<Name>& reserved)
          : prefix(prefix), reserved(reserved) {}
        void visitExpression(Expression* curr) {
          BranchUtils::operateOnScopeNameDefs(curr, [&](Name& name) {
            if (!name.is()) {
              return;
            }
            if (reserved.contains(name)) {
              collided = true;
              return;
            }
            name = Name(prefix + name.toString());
          });
          BranchUtils::operateOnScopeNameUses(curr, [&](Name& name) {
            if (name.is() && !reserved.contains(name)) {
              name = Name(prefix + name.toString());
            }
          });
        }
      } prefixer(state.region->labelPrefix, reservedNames);
      prefixer.walk(newBody);
      if (prefixer.collided) {
        return false;
      }

      Type regRes = state.region->resultType;
      if (usedRegionExitLabel) {
        if (regRes.isConcrete() && newBody->type == Type::none) {
          newBody = relooperBuilder.makeSequence(
            newBody, relooperBuilder.makeUnreachable());
        }
        newBody = builder.makeBlock(
          state.region->exitLabel,
          {newBody},
          regRes.isConcrete() ? regRes : Type::none);
      } else if (regRes != Type::none && newBody->type == Type::none) {
        newBody = relooperBuilder.makeSequence(
          newBody, relooperBuilder.makeUnreachable());
      }

      auto* func = state.wasmFunc;
      func->vars.insert(func->vars.end(), newVars.begin(), newVars.end());
      state.region->liftedExpr = newBody;
      return true;
    }

    if (state.wasmFunc->getResults() != Type::none &&
        newBody->type == Type::none) {
      newBody =
        relooperBuilder.makeSequence(newBody, relooperBuilder.makeUnreachable());
    }

    auto* func = state.wasmFunc;
    func->vars = std::move(newVars);
    func->body = newBody;

    std::unordered_map<Index, Name> keptNames;
    std::unordered_map<Name, Index> keptIndices;
    for (Index i = 0; i < localBase; ++i) {
      if (auto it = func->localNames.find(i); it != func->localNames.end()) {
        keptNames[i] = it->second;
        keptIndices[it->second] = i;
      }
    }
    func->localNames = std::move(keptNames);
    func->localIndices = std::move(keptIndices);
    func->debugLocations.clear();
    func->codeAnnotations.clear();

    TypeUpdating::handleNonDefaultableLocals(func, *state.wasmModule);
    ReFinalize().walkFunctionInModule(func, state.wasmModule);
    return true;
  }
};

} // namespace

bool liftLLVMToBinaryen(LLVMState& state) {
  Lifter lifter(state);
  return lifter.run();
}

} // namespace wasm::LLVMBridge
