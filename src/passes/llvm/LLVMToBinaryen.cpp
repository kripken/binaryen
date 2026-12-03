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
#include <map>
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
#include "ir/type-updating.h"
#include "ir/utils.h"
#include "wasm-builder.h"

namespace wasm::LLVMBridge {

namespace {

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

struct Lifter {
  LLVMState& state;
  Builder builder;
  const llvm::DataLayout& dl;
  std::vector<Type> newVars;
  Index numParams;

  // Reachable blocks in RPO order.
  std::vector<const llvm::BasicBlock*> rpoBlocks;
  std::unordered_map<const llvm::BasicBlock*, CFG::Block*> cfgBlocks;

  // Mapping from LLVM SSA value -> Wasm local index.
  std::unordered_map<const llvm::Value*, Index> valueLocals;
  // Mapping from {iN, i1} overflow struct instruction -> (valLocal, flagLocal).
  std::unordered_map<const llvm::Value*, std::pair<Index, Index>> structLocals;
  // Single-use intra-block instructions that are inlined directly into their
  // sole user instead of being spilled to a local.
  std::unordered_set<const llvm::Instruction*> inlinedInsts;
  std::unordered_map<const llvm::Instruction*, Expression*> inlinedExprs;
  // @__byn.check_mem calls covered by a matching Load/Store in the same block.
  std::unordered_set<const llvm::CallInst*> elidedCheckMems;

  Lifter(LLVMState& state)
    : state(state), builder(*state.wasmModule),
      dl(state.llvmMod.getDataLayout()),
      numParams(state.wasmFunc->getNumParams()) {}

  Index allocLocal(Type ty) {
    Index idx = numParams + static_cast<Index>(newVars.size());
    newVars.push_back(ty);
    return idx;
  }

  bool isSupportedLinearMemPtr(const llvm::Type* ty) const {
    auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(ty);
    if (!ptrTy) {
      return false;
    }
    unsigned as = ptrTy->getAddressSpace();
    return isLinearMemAddrSpace(as) && linearMemIndex(as) < state.memories.size();
  }

  bool isSupportedValueType(const llvm::Type* ty) const {
    return isSupportedScalarType(ty) || isSupportedLinearMemPtr(ty);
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
    WASM_UNREACHABLE("unsupported LLVM type");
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
    switch (id) {
      case llvm::Intrinsic::abs:
      case llvm::Intrinsic::smin:
      case llvm::Intrinsic::smax:
      case llvm::Intrinsic::umin:
      case llvm::Intrinsic::umax:
      case llvm::Intrinsic::fshl:
      case llvm::Intrinsic::fshr:
      case llvm::Intrinsic::ctlz:
      case llvm::Intrinsic::cttz:
      case llvm::Intrinsic::ctpop:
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
      case llvm::Intrinsic::minimum:
      case llvm::Intrinsic::maximum:
      case llvm::Intrinsic::minnum:
      case llvm::Intrinsic::maxnum:
      case llvm::Intrinsic::minimumnum:
      case llvm::Intrinsic::maximumnum:
      case llvm::Intrinsic::fabs:
      case llvm::Intrinsic::copysign:
      case llvm::Intrinsic::ceil:
      case llvm::Intrinsic::floor:
      case llvm::Intrinsic::trunc:
      case llvm::Intrinsic::roundeven:
      case llvm::Intrinsic::sqrt:
      case llvm::Intrinsic::fptosi_sat:
      case llvm::Intrinsic::fptoui_sat:
      case llvm::Intrinsic::fmuladd:
        return isSupportedScalarType(call->getType());
      case llvm::Intrinsic::uadd_with_overflow:
      case llvm::Intrinsic::sadd_with_overflow:
      case llvm::Intrinsic::usub_with_overflow:
      case llvm::Intrinsic::ssub_with_overflow:
      case llvm::Intrinsic::umul_with_overflow:
      case llvm::Intrinsic::smul_with_overflow:
        return isSupportedOverflowStruct(call->getType());
      case llvm::Intrinsic::memcpy:
      case llvm::Intrinsic::memmove: {
        if (!state.wasmModule->features.hasBulkMemory()) {
          return false;
        }
        auto* mi = llvm::cast<llvm::MemTransferInst>(call);
        return !mi->isVolatile() &&
               isSupportedLinearMemPtr(mi->getRawDest()->getType()) &&
               isSupportedLinearMemPtr(mi->getRawSource()->getType()) &&
               isSupportedScalarType(mi->getLength()->getType());
      }
      case llvm::Intrinsic::memset: {
        if (!state.wasmModule->features.hasBulkMemory()) {
          return false;
        }
        auto* ms = llvm::cast<llvm::MemSetInst>(call);
        return !ms->isVolatile() &&
               isSupportedLinearMemPtr(ms->getRawDest()->getType()) &&
               isSupportedScalarType(ms->getLength()->getType());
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
      return isSupportedValueType(v->getType()) ||
             isSupportedOverflowStruct(v->getType());
    }
    if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(v)) {
      return state.memGlobalToIdx.contains(gv) ||
             state.globalVarToName.contains(gv);
    }
    if (auto* cpn = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      return isSupportedLinearMemPtr(cpn->getType());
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
      if (ce->getOpcode() == llvm::Instruction::BitCast ||
          ce->getOpcode() == llvm::Instruction::PtrToInt ||
          ce->getOpcode() == llvm::Instruction::IntToPtr) {
        return isSupportedValueType(ce->getType()) &&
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
      rpoBlocks.push_back(bb);
    }

    for (const auto* bb : rpoBlocks) {
      for (const auto& inst : *bb) {
        if (!isSupportedValueType(inst.getType())) {
          if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
            if (!isSupportedOverflowStruct(call->getType())) {
              return false;
            }
          } else {
            return false;
          }
        }

        switch (inst.getOpcode()) {
          case llvm::Instruction::Ret:
          case llvm::Instruction::Br:
          case llvm::Instruction::Switch:
          case llvm::Instruction::Unreachable:
          case llvm::Instruction::Add:
          case llvm::Instruction::Sub:
          case llvm::Instruction::Mul:
          case llvm::Instruction::UDiv:
          case llvm::Instruction::SDiv:
          case llvm::Instruction::URem:
          case llvm::Instruction::SRem:
          case llvm::Instruction::Shl:
          case llvm::Instruction::LShr:
          case llvm::Instruction::AShr:
          case llvm::Instruction::And:
          case llvm::Instruction::Or:
          case llvm::Instruction::Xor:
          case llvm::Instruction::FNeg:
          case llvm::Instruction::FAdd:
          case llvm::Instruction::FSub:
          case llvm::Instruction::FMul:
          case llvm::Instruction::FDiv:
          case llvm::Instruction::Trunc:
          case llvm::Instruction::ZExt:
          case llvm::Instruction::SExt:
          case llvm::Instruction::FPToUI:
          case llvm::Instruction::FPToSI:
          case llvm::Instruction::UIToFP:
          case llvm::Instruction::SIToFP:
          case llvm::Instruction::FPTrunc:
          case llvm::Instruction::FPExt:
          case llvm::Instruction::BitCast:
          case llvm::Instruction::ICmp:
          case llvm::Instruction::FCmp:
          case llvm::Instruction::PHI:
          case llvm::Instruction::Select:
          case llvm::Instruction::Freeze:
            break;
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
              if (!gv || !state.globalVarToName.contains(gv)) {
                return false;
              }
              auto* g = state.wasmModule->getGlobal(state.globalVarToName.at(gv));
              if (ld->getType() != state.toLLVMType(g->type)) {
                return false;
              }
            } else if (isSupportedLinearMemPtr(ptr->getType())) {
              if (!isSupportedMemLoadStoreType(ld->getType())) {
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
              if (!gv || !state.globalVarToName.contains(gv)) {
                return false;
              }
              auto* g = state.wasmModule->getGlobal(state.globalVarToName.at(gv));
              if (st->getValueOperand()->getType() != state.toLLVMType(g->type)) {
                return false;
              }
            } else if (isSupportedLinearMemPtr(ptr->getType())) {
              if (!isSupportedMemLoadStoreType(st->getValueOperand()->getType())) {
                return false;
              }
            } else {
              return false;
            }
            break;
          }
          case llvm::Instruction::ExtractValue: {
            auto* ev = llvm::cast<llvm::ExtractValueInst>(&inst);
            if (!isSupportedOverflowStruct(ev->getAggregateOperand()->getType()) ||
                ev->getNumIndices() != 1 || ev->getIndices()[0] > 1) {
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
      if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(gep->getPointerOperand());
          gv && state.memGlobalToIdx.contains(gv) &&
          gep->getNumIndices() == 1 &&
          gep->getSourceElementType()->isIntegerTy(8)) {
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
      Type wt = llvmValToWasmType(v->getType());
      return builder.makeConst(Literal::makeZero(wt));
    }
    if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(v)) {
      unsigned memIdx = state.memGlobalToIdx.at(gv);
      return makeIntConst(state.memories[memIdx]->is64() ? 64 : 32, 0);
    }
    if (auto* cpn = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      unsigned memIdx = linearMemIndex(cpn->getType()->getAddressSpace());
      return makeIntConst(state.memories[memIdx]->is64() ? 64 : 32, 0);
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
            (isSupportedLinearMemPtr(srcTy) && isSupportedLinearMemPtr(dstTy))) {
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
      Index idx = arg->getArgNo();
      return builder.makeLocalGet(idx, state.wasmFunc->getLocalType(idx));
    }
    if (auto* inst = llvm::dyn_cast<llvm::Instruction>(v)) {
      if (auto it = inlinedExprs.find(inst); it != inlinedExprs.end()) {
        Expression* expr = it->second;
        inlinedExprs.erase(it);
        return expr;
      }
    }
    Index loc = valueLocals.at(v);
    return builder.makeLocalGet(loc, llvmValToWasmType(v->getType()));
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
          Expression* isMinNeg1 = builder.makeBinary(
            AndInt32,
            builder.makeBinary(
              EqInt64,
              builder.makeLocalGet(saLoc, Type::i64),
              builder.makeConst(Literal(std::numeric_limits<int64_t>::min()))),
            builder.makeBinary(EqInt64,
                               builder.makeLocalGet(sbLoc, Type::i64),
                               builder.makeConst(Literal(int64_t(-1)))));
          Expression* unsafeDiv = builder.makeBinary(
            OrInt32,
            builder.makeUnary(EqZInt64, builder.makeLocalGet(sbLoc, Type::i64)),
            isMinNeg1);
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
          Expression* ov = builder.makeBinary(OrInt32, isMinNeg1, divMismatch);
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

  Expression* lowerFCmp(llvm::CmpInst::Predicate pred,
                        Expression* l,
                        Expression* r,
                        bool is64,
                        Block* outBlock) {
    auto mk = [&](BinaryOp f32op, BinaryOp f64op, Expression* a, Expression* b) {
      return builder.makeBinary(is64 ? f64op : f32op, a, b);
    };
    Type ft = is64 ? Type::f64 : Type::f32;
    switch (pred) {
      case llvm::CmpInst::FCMP_FALSE:
        return builder.makeConst(Literal(int32_t(0)));
      case llvm::CmpInst::FCMP_TRUE:
        return builder.makeConst(Literal(int32_t(1)));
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
      case llvm::CmpInst::FCMP_ORD: {
        Index ll = materialize(l, ft, outBlock);
        Index rl = materialize(r, ft, outBlock);
        return builder.makeBinary(
          AndInt32,
          mk(EqFloat32, EqFloat64, builder.makeLocalGet(ll, ft), builder.makeLocalGet(ll, ft)),
          mk(EqFloat32, EqFloat64, builder.makeLocalGet(rl, ft), builder.makeLocalGet(rl, ft)));
      }
      case llvm::CmpInst::FCMP_UNO: {
        Index ll = materialize(l, ft, outBlock);
        Index rl = materialize(r, ft, outBlock);
        return builder.makeBinary(
          OrInt32,
          mk(NeFloat32, NeFloat64, builder.makeLocalGet(ll, ft), builder.makeLocalGet(ll, ft)),
          mk(NeFloat32, NeFloat64, builder.makeLocalGet(rl, ft), builder.makeLocalGet(rl, ft)));
      }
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
        bool is64 = call->getType()->getIntegerBitWidth() > 32;
        return builder.makeUnary(
          is64 ? PopcntInt64 : PopcntInt32, getVal(call->getArgOperand(0)));
      }
      case llvm::Intrinsic::abs: {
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
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? AbsFloat64 : AbsFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::ceil:
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? CeilFloat64 : CeilFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::floor:
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? FloorFloat64 : FloorFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::trunc:
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? TruncFloat64 : TruncFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::roundeven:
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? NearestFloat64 : NearestFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::sqrt:
        return builder.makeUnary(
          call->getType()->isDoubleTy() ? SqrtFloat64 : SqrtFloat32,
          getVal(call->getArgOperand(0)));
      case llvm::Intrinsic::copysign:
        return builder.makeBinary(
          call->getType()->isDoubleTy() ? CopySignFloat64 : CopySignFloat32,
          getVal(call->getArgOperand(0)),
          getVal(call->getArgOperand(1)));
      case llvm::Intrinsic::minimum:
        return builder.makeBinary(
          call->getType()->isDoubleTy() ? MinFloat64 : MinFloat32,
          getVal(call->getArgOperand(0)),
          getVal(call->getArgOperand(1)));
      case llvm::Intrinsic::maximum:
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
        return builder.makeUnary(
          inst.getType()->isDoubleTy() ? NegFloat64 : NegFloat32,
          getVal(inst.getOperand(0)));
      case llvm::Instruction::FAdd:
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? AddFloat64 : AddFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
      case llvm::Instruction::FSub:
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? SubFloat64 : SubFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
      case llvm::Instruction::FMul:
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? MulFloat64 : MulFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
      case llvm::Instruction::FDiv:
        return builder.makeBinary(
          inst.getType()->isDoubleTy() ? DivFloat64 : DivFloat32,
          getVal(inst.getOperand(0)),
          getVal(inst.getOperand(1)));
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
          op = dst64 ? (src64 ? TruncSFloat64ToInt64 : TruncSFloat32ToInt64)
                     : (src64 ? TruncSFloat64ToInt32 : TruncSFloat32ToInt32);
        } else {
          op = dst64 ? (src64 ? TruncUFloat64ToInt64 : TruncUFloat32ToInt64)
                     : (src64 ? TruncUFloat64ToInt32 : TruncUFloat32ToInt32);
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
            (isSupportedLinearMemPtr(srcTy) && isSupportedLinearMemPtr(dstTy))) {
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
        auto* icmp = llvm::cast<llvm::ICmpInst>(&inst);
        unsigned width = llvmIntOrPtrWidth(icmp->getOperand(0)->getType());
        bool is64 = width > 32;
        Expression* l = getVal(icmp->getOperand(0));
        Expression* r = getVal(icmp->getOperand(1));
        if (icmp->isSigned()) {
          l = signExtendFromWidth(l, width);
          r = signExtendFromWidth(r, width);
        }
        BinaryOp op;
        switch (icmp->getPredicate()) {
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
      case llvm::Instruction::FCmp: {
        auto* fcmp = llvm::cast<llvm::FCmpInst>(&inst);
        bool is64 = fcmp->getOperand(0)->getType()->isDoubleTy();
        return lowerFCmp(fcmp->getPredicate(),
                         getVal(fcmp->getOperand(0)),
                         getVal(fcmp->getOperand(1)),
                         is64,
                         outBlock);
      }
      case llvm::Instruction::Select: {
        Expression* t = getVal(inst.getOperand(1));
        Expression* f = getVal(inst.getOperand(2));
        Expression* c = getVal(inst.getOperand(0));
        return builder.makeSelect(c, t, f);
      }
      case llvm::Instruction::Freeze:
        return getVal(inst.getOperand(0));
      case llvm::Instruction::ExtractValue: {
        auto* ev = llvm::cast<llvm::ExtractValueInst>(&inst);
        auto [valLoc, flagLoc] = structLocals.at(ev->getAggregateOperand());
        unsigned idx = ev->getIndices()[0];
        Index loc = (idx == 0) ? valLoc : flagLoc;
        return builder.makeLocalGet(loc, llvmValToWasmType(ev->getType()));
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
        return false;
      default:
        return true;
    }
  }

  void computeInlinedInsts(const llvm::BasicBlock* bb) {
    for (const auto& inst : *bb) {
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
           llvm::isa<llvm::ConstantExpr>(v);
  }

  Expression* emitEdgePhis(const llvm::BasicBlock* pred,
                           const llvm::BasicBlock* succ) {
    struct RegCopy {
      Index dst;
      Index src;
      Type type;
    };
    struct ConstCopy {
      Index dst;
      const llvm::Value* srcVal;
      Type type;
    };

    std::vector<RegCopy> regCopies;
    std::vector<ConstCopy> constCopies;

    for (const auto& phi : succ->phis()) {
      const llvm::Value* incoming = phi.getIncomingValueForBlock(pred);
      if (llvm::isa<llvm::UndefValue>(incoming)) {
        continue;
      }
      Index dstLoc = valueLocals.at(&phi);
      Type ty = llvmValToWasmType(phi.getType());

      if (isConstantLike(incoming)) {
        constCopies.push_back(ConstCopy{dstLoc, incoming, ty});
      } else {
        Index srcLoc;
        if (auto* arg = llvm::dyn_cast<llvm::Argument>(incoming)) {
          srcLoc = arg->getArgNo();
        } else {
          srcLoc = valueLocals.at(incoming);
        }
        if (srcLoc != dstLoc) {
          regCopies.push_back(RegCopy{dstLoc, srcLoc, ty});
        }
      }
    }

    if (regCopies.empty() && constCopies.empty()) {
      return nullptr;
    }

    auto* block = builder.makeBlock();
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
        block->list.push_back(
          builder.makeLocalSet(c.dst, builder.makeLocalGet(c.src, c.type)));
      } else {
        auto c = regCopies.back();
        Index tmp = allocLocal(c.type);
        block->list.push_back(
          builder.makeLocalSet(tmp, builder.makeLocalGet(c.dst, c.type)));
        for (auto& other : regCopies) {
          if (other.src == c.dst) {
            other.src = tmp;
          }
        }
      }
    }

    for (const auto& c : constCopies) {
      block->list.push_back(builder.makeLocalSet(c.dst, getVal(c.srcVal)));
    }

    block->finalize();
    return block;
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
      std::map<const llvm::BasicBlock*, std::vector<uint64_t>> byTarget;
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

      std::map<const llvm::BasicBlock*, std::vector<Index>> byTarget;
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

    for (const auto* bb : rpoBlocks) {
      computeInlinedInsts(bb);
      computeElidedCheckMems(bb);
    }
    for (const auto* bb : rpoBlocks) {
      for (const auto& inst : *bb) {
        if (inst.getType()->isVoidTy() || inlinedInsts.contains(&inst)) {
          continue;
        }
        if (isSupportedOverflowStruct(inst.getType())) {
          auto* st = llvm::cast<llvm::StructType>(inst.getType());
          Index vLoc = allocLocal(llvmValToWasmType(st->getElementType(0)));
          Index fLoc = allocLocal(Type::i32);
          structLocals[&inst] = {vLoc, fLoc};
        } else {
          valueLocals[&inst] = allocLocal(llvmValToWasmType(inst.getType()));
        }
      }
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

      for (const auto& inst : *bb) {
        if (llvm::isa<llvm::PHINode>(&inst) || inst.isTerminator()) {
          continue;
        }

        if (isSupportedOverflowStruct(inst.getType())) {
          auto* call = llvm::cast<llvm::CallInst>(&inst);
          auto [vLoc, fLoc] = structLocals.at(&inst);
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
                                vLoc,
                                fLoc);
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
          Expression* retVal =
            ret->getReturnValue() ? getVal(ret->getReturnValue()) : nullptr;
          wasmBlk->list.push_back(builder.makeReturn(retVal));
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
            Expression* condExpr = getVal(br->getCondition());
            if (!condExpr->is<LocalGet>() && !condExpr->is<Const>()) {
              Index condLoc = materialize(condExpr, Type::i32, wasmBlk);
              condExpr = builder.makeLocalGet(condLoc, Type::i32);
            }
            cfgBB->AddBranchTo(
              cfgBlocks.at(trueBB), condExpr, emitEdgePhis(bb, trueBB));
            cfgBB->AddBranchTo(
              cfgBlocks.at(falseBB), nullptr, emitEdgePhis(bb, falseBB));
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
    for (Index i = 0; i < numParams; ++i) {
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
