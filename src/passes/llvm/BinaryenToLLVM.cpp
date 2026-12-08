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
// Direct recursive lowering from Binaryen IR to LLVM 22 IR.
// Uses entry-block allocas for Wasm locals and value-producing control-flow
// slots; LLVM's PromotePass (mem2reg) constructs minimal pruned SSA form.
//

#include "passes/llvm/LLVMState.h"

#include <bit>
#include <limits>
#include <unordered_map>
#include <vector>

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

#include "wasm-traversal.h"

namespace wasm::LLVMBridge {

namespace {

bool isSupportedType(Type t) {
  if (t == Type::none || t == Type::unreachable || t == Type::i32 ||
      t == Type::i64 || t == Type::f32 || t == Type::f64 || t == Type::v128 ||
      t.isRef()) {
    return true;
  }
  if (t.isTuple()) {
    for (Type elem : t) {
      if (elem.isTuple() || !isSupportedType(elem)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

struct SupportScanner
  : public PostWalker<SupportScanner, UnifiedExpressionVisitor<SupportScanner>> {
  const LLVMState& state;
  bool supported = true;

  explicit SupportScanner(const LLVMState& state) : state(state) {}

  bool checkMemorySupported(Name memName) {
    auto it = state.memoryIndices.find(memName);
    return it != state.memoryIndices.end() && it->second < kMaxLinearMemories;
  }

  bool checkSigSupported(Signature sig) {
    if (!isSupportedType(sig.results)) {
      return false;
    }
    for (Type p : sig.params) {
      if (!isSupportedType(p)) {
        return false;
      }
    }
    return true;
  }

  void visitExpression(Expression* curr) {
    if (!supported) {
      return;
    }
    if (!isSupportedType(curr->type)) {
      supported = false;
      return;
    }
    switch (curr->_id) {
      case Expression::NopId:
      case Expression::BlockId:
      case Expression::IfId:
      case Expression::LoopId:
      case Expression::BreakId:
      case Expression::SwitchId:
      case Expression::LocalGetId:
      case Expression::LocalSetId:
      case Expression::ConstId:
      case Expression::UnaryId:
      case Expression::BinaryId:
      case Expression::SelectId:
      case Expression::DropId:
      case Expression::ReturnId:
      case Expression::UnreachableId:
      case Expression::DataDropId:
      case Expression::TupleMakeId:
      case Expression::TupleExtractId:
      case Expression::RefNullId:
      case Expression::RefIsNullId:
      case Expression::RefFuncId:
      case Expression::RefEqId:
      case Expression::RefAsId:
      case Expression::RefI31Id:
      case Expression::I31GetId:
      case Expression::RefTestId:
      case Expression::RefCastId:
      case Expression::RefGetDescId:
      case Expression::BrOnId:
      case Expression::ArrayLenId:
      case Expression::ArrayCopyId:
      case Expression::ArrayFillId:
      case Expression::ArrayInitDataId:
      case Expression::ArrayInitElemId:
      case Expression::TableGetId:
      case Expression::TableSetId:
      case Expression::TableSizeId:
      case Expression::TableGrowId:
      case Expression::TableFillId:
      case Expression::TableCopyId:
      case Expression::TableInitId:
      case Expression::ElemDropId:
      case Expression::ThrowRefId:
      case Expression::StringNewId:
      case Expression::StringConstId:
      case Expression::StringMeasureId:
      case Expression::StringEncodeId:
      case Expression::StringConcatId:
      case Expression::StringEqId:
      case Expression::StringTestId:
      case Expression::StringWTF16GetId:
      case Expression::StringSliceWTFId:
      case Expression::SIMDExtractId:
      case Expression::SIMDReplaceId:
      case Expression::SIMDShuffleId:
      case Expression::SIMDTernaryId:
      case Expression::SIMDShiftId:
      case Expression::AtomicFenceId:
      case Expression::PauseId:
      case Expression::StructRMWId:
      case Expression::StructCmpxchgId:
      case Expression::StructWaitId:
      case Expression::WaitqueueNewId:
      case Expression::WaitqueueNotifyId:
      case Expression::PublishId:
      case Expression::ArrayRMWId:
      case Expression::ArrayCmpxchgId:
      case Expression::WideIntAddSubId:
      case Expression::WideIntMulId:
        return;
      case Expression::GlobalGetId: {
        auto* g = state.wasmModule->getGlobal(curr->cast<GlobalGet>()->name);
        if (g->type.isTuple() || !isSupportedType(g->type)) {
          supported = false;
        }
        return;
      }
      case Expression::GlobalSetId: {
        auto* g = state.wasmModule->getGlobal(curr->cast<GlobalSet>()->name);
        if (g->type.isTuple() || !isSupportedType(g->type)) {
          supported = false;
        }
        return;
      }
      case Expression::LoadId: {
        auto* ld = curr->cast<Load>();
        if (!checkMemorySupported(ld->memory) ||
            (ld->bytes != 1 && ld->bytes != 2 && ld->bytes != 4 &&
             ld->bytes != 8 && ld->bytes != 16) ||
            (ld->type == Type::f32 && ld->bytes != 4) ||
            (ld->type == Type::f64 && ld->bytes != 8) ||
            (ld->type == Type::v128 && ld->bytes != 16)) {
          supported = false;
        }
        return;
      }
      case Expression::StoreId: {
        auto* st = curr->cast<Store>();
        if (!checkMemorySupported(st->memory) ||
            !isSupportedType(st->valueType) ||
            (st->bytes != 1 && st->bytes != 2 && st->bytes != 4 &&
             st->bytes != 8 && st->bytes != 16) ||
            (st->valueType == Type::f32 && st->bytes != 4) ||
            (st->valueType == Type::f64 && st->bytes != 8) ||
            (st->valueType == Type::v128 && st->bytes != 16)) {
          supported = false;
        }
        return;
      }
      case Expression::SIMDLoadId:
        if (!checkMemorySupported(curr->cast<SIMDLoad>()->memory)) {
          supported = false;
        }
        return;
      case Expression::SIMDLoadStoreLaneId:
        if (!checkMemorySupported(curr->cast<SIMDLoadStoreLane>()->memory)) {
          supported = false;
        }
        return;
      case Expression::AtomicRMWId:
        if (!checkMemorySupported(curr->cast<AtomicRMW>()->memory)) {
          supported = false;
        }
        return;
      case Expression::AtomicCmpxchgId:
        if (!checkMemorySupported(curr->cast<AtomicCmpxchg>()->memory)) {
          supported = false;
        }
        return;
      case Expression::AtomicWaitId:
        if (!checkMemorySupported(curr->cast<AtomicWait>()->memory)) {
          supported = false;
        }
        return;
      case Expression::AtomicNotifyId:
        if (!checkMemorySupported(curr->cast<AtomicNotify>()->memory)) {
          supported = false;
        }
        return;
      case Expression::MemorySizeId:
        if (!checkMemorySupported(curr->cast<MemorySize>()->memory)) {
          supported = false;
        }
        return;
      case Expression::MemoryGrowId:
        if (!checkMemorySupported(curr->cast<MemoryGrow>()->memory)) {
          supported = false;
        }
        return;
      case Expression::MemoryCopyId: {
        auto* mc = curr->cast<MemoryCopy>();
        if (!checkMemorySupported(mc->destMemory) ||
            !checkMemorySupported(mc->sourceMemory)) {
          supported = false;
        }
        return;
      }
      case Expression::MemoryFillId:
        if (!checkMemorySupported(curr->cast<MemoryFill>()->memory)) {
          supported = false;
        }
        return;
      case Expression::MemoryInitId:
        if (!checkMemorySupported(curr->cast<MemoryInit>()->memory)) {
          supported = false;
        }
        return;
      case Expression::CallId: {
        auto* call = curr->cast<Call>();
        auto* target = state.wasmModule->getFunctionOrNull(call->target);
        if (!target || !checkSigSupported(target->getSig())) {
          supported = false;
        }
        return;
      }
      case Expression::CallIndirectId: {
        auto* call = curr->cast<CallIndirect>();
        if (!checkSigSupported(call->heapType.getSignature())) {
          supported = false;
        }
        return;
      }
      case Expression::CallRefId: {
        auto* call = curr->cast<CallRef>();
        if (call->target->type.isRef() && !call->target->type.isBottomRef()) {
          if (!checkSigSupported(call->target->type.getHeapType().getSignature())) {
            supported = false;
          }
        }
        return;
      }
      case Expression::ThrowId: {
        auto* th = curr->cast<Throw>();
        auto* tag = state.wasmModule->getTagOrNull(th->tag);
        if (!tag) {
          supported = false;
          return;
        }
        for (Type p : tag->params()) {
          if (!isSupportedType(p)) {
            supported = false;
            return;
          }
        }
        return;
      }
      case Expression::StructNewId:
      case Expression::StructGetId:
      case Expression::StructSetId:
      case Expression::ArrayNewId:
      case Expression::ArrayNewDataId:
      case Expression::ArrayNewElemId:
      case Expression::ArrayNewFixedId:
      case Expression::ArrayGetId:
      case Expression::ArraySetId:
        return;
      case Expression::ArrayLoadId: {
        auto* al = curr->cast<ArrayLoad>();
        if (al->bytes != 1 && al->bytes != 2 && al->bytes != 4 &&
            al->bytes != 8 && al->bytes != 16) {
          supported = false;
        }
        return;
      }
      case Expression::ArrayStoreId: {
        auto* as = curr->cast<ArrayStore>();
        if (as->bytes != 1 && as->bytes != 2 && as->bytes != 4 &&
            as->bytes != 8 && as->bytes != 16) {
          supported = false;
        }
        return;
      }
      default:
        // Skips Try, TryTable, Rethrow, Pop, and stack-switching continuations.
        supported = false;
        return;
    }
  }
};

bool canLowerFunction(const LLVMState& state) {
  auto* func = state.wasmFunc;
  if (!func->body) {
    return false;
  }
  if (!isSupportedType(func->getResults())) {
    return false;
  }
  for (Index i = 0; i < func->getNumLocals(); ++i) {
    if (!isSupportedType(func->getLocalType(i))) {
      return false;
    }
  }
  SupportScanner scanner(state);
  scanner.walk(func->body);
  return scanner.supported;
}

struct Lowerer {
  using SlotList = llvm::SmallVector<llvm::AllocaInst*, 4>;

  LLVMState& state;
  llvm::IRBuilder<> builder;
  llvm::BasicBlock* entryBB = nullptr;
  std::vector<SlotList> localAllocas;
  std::vector<Type> localWasmTypes;

  struct LabelTarget {
    llvm::BasicBlock* destBB = nullptr;
    SlotList valueSlots;
    Type valueType = Type::none;
    bool isLoop = false;
  };
  std::unordered_map<Name, LabelTarget> labels;

  Lowerer(LLVMState& state) : state(state), builder(state.ctx) {}

  bool isTerminated() const {
    auto* bb = builder.GetInsertBlock();
    return !bb || bb->getTerminator() != nullptr;
  }

  llvm::AllocaInst* createEntryAlloca(llvm::Type* ty,
                                      const llvm::Twine& name = "") {
    llvm::IRBuilder<> entryBuilder(entryBB, entryBB->getFirstInsertionPt());
    return entryBuilder.CreateAlloca(ty, nullptr, name);
  }

  SlotList createSlots(Type wasmTy, const std::string& prefix = "") {
    SlotList slots;
    if (!wasmTy.isConcrete()) {
      return slots;
    }
    if (wasmTy.isTuple()) {
      for (Index i = 0; i < wasmTy.size(); ++i) {
        slots.push_back(createEntryAlloca(
          state.toLLVMType(wasmTy[i]),
          prefix.empty() ? "" : prefix + "." + std::to_string(i)));
      }
    } else {
      slots.push_back(createEntryAlloca(state.toLLVMType(wasmTy), prefix));
    }
    return slots;
  }

  void storeSlots(llvm::IRBuilder<>& b,
                  const SlotList& slots,
                  llvm::Value* val) {
    if (slots.empty()) {
      return;
    }
    assert(val);
    if (slots.size() == 1) {
      b.CreateStore(val, slots[0]);
      return;
    }
    for (unsigned i = 0; i < slots.size(); ++i) {
      b.CreateStore(b.CreateExtractValue(val, i), slots[i]);
    }
  }

  llvm::Value* loadSlots(const SlotList& slots, Type wasmTy) {
    if (slots.empty()) {
      return nullptr;
    }
    if (slots.size() == 1) {
      return builder.CreateLoad(state.toLLVMType(wasmTy), slots[0]);
    }
    llvm::Value* agg = llvm::PoisonValue::get(state.toLLVMType(wasmTy));
    for (unsigned i = 0; i < slots.size(); ++i) {
      llvm::Value* elem =
        builder.CreateLoad(state.toLLVMType(wasmTy[i]), slots[i]);
      agg = builder.CreateInsertValue(agg, elem, i);
    }
    return agg;
  }

  // Under --traps-never-happen, mark a dereferenced nullable reference argument
  // as `nonnull noundef` on the call site. In LLVM IR this means UB if the call
  // is reached with null (without making the call speculatable above guards),
  // enabling GVN/InstCombine/CVP to eliminate dominated null checks.
  void markArgNonNullIfTNH(llvm::CallInst* call, unsigned argIdx) {
    if (state.options.trapsNeverHappen) {
      call->addParamAttr(argIdx, llvm::Attribute::NonNull);
      call->addParamAttr(argIdx, llvm::Attribute::NoUndef);
    }
  }

  // Statically non-nullable, memory-none GC reads cannot trap (even without
  // --traps-never-happen) and can be marked speculatable on their declaration
  // so LICM can hoist them out of conditional loop bodies. Skip when shrinking
  // to avoid extra preheader locals.
  bool canSpeculateNonNull(Type refType) const {
    return state.options.shrinkLevel == 0 && refType.isNonNullableRef();
  }

  void emitTrap() {
    if (state.options.trapsNeverHappen) {
      builder.CreateUnreachable();
    } else {
      builder.CreateCall(state.getOrCreateTrapFunc());
      builder.CreateUnreachable();
    }
  }

  void emitTrapIf(llvm::Value* cond) {
    auto* trapBB = llvm::BasicBlock::Create(state.ctx, "trap", state.llvmFunc);
    auto* contBB = llvm::BasicBlock::Create(state.ctx, "cont", state.llvmFunc);
    builder.CreateCondBr(cond, trapBB, contBB);
    builder.SetInsertPoint(trapBB);
    emitTrap();
    builder.SetInsertPoint(contBB);
  }

  llvm::Value* makeMemPtr(unsigned memIdx,
                          llvm::Value* baseIdx,
                          uint64_t offset) {
    auto* memGV = state.getOrCreateMemoryGlobal(memIdx);
    Memory* mem = state.memories[memIdx];
    auto* i8Ty = builder.getInt8Ty();
    auto nw = llvm::GEPNoWrapFlags::noUnsignedWrap();
    llvm::Value* ptr = builder.CreateGEP(i8Ty, memGV, baseIdx, "", nw);
    if (offset != 0) {
      llvm::Value* offVal =
        mem->is64() ? builder.getInt64(offset)
                    : builder.getInt32(static_cast<uint32_t>(offset));
      ptr = builder.CreateGEP(i8Ty, ptr, offVal, "", nw);
    }
    return ptr;
  }

  bool isStaticMemOverflow(Memory* mem, uint64_t offset, uint32_t bytes) const {
    if (!mem->is64()) {
      return offset > 0x100000000ULL - uint64_t(bytes);
    }
    return bytes > 0 &&
           offset > std::numeric_limits<uint64_t>::max() - (bytes - 1);
  }

  llvm::Value* emit(Expression* curr) {
    if (!curr || isTerminated()) {
      return nullptr;
    }
    switch (curr->_id) {
      case Expression::NopId:
        return nullptr;
      case Expression::BlockId:
        return emitBlock(curr->cast<Block>());
      case Expression::IfId:
        return emitIf(curr->cast<If>());
      case Expression::LoopId:
        return emitLoop(curr->cast<Loop>());
      case Expression::BreakId:
        return emitBreak(curr->cast<Break>());
      case Expression::SwitchId:
        return emitSwitch(curr->cast<Switch>());
      case Expression::LocalGetId:
        return emitLocalGet(curr->cast<LocalGet>());
      case Expression::LocalSetId:
        return emitLocalSet(curr->cast<LocalSet>());
      case Expression::GlobalGetId:
        return emitGlobalGet(curr->cast<GlobalGet>());
      case Expression::GlobalSetId:
        return emitGlobalSet(curr->cast<GlobalSet>());
      case Expression::LoadId:
        return emitLoad(curr->cast<Load>());
      case Expression::StoreId:
        return emitStore(curr->cast<Store>());
      case Expression::MemorySizeId:
        return emitMemorySize(curr->cast<MemorySize>());
      case Expression::MemoryGrowId:
        return emitMemoryGrow(curr->cast<MemoryGrow>());
      case Expression::MemoryCopyId:
        return emitMemoryCopy(curr->cast<MemoryCopy>());
      case Expression::MemoryFillId:
        return emitMemoryFill(curr->cast<MemoryFill>());
      case Expression::MemoryInitId:
        return emitMemoryInit(curr->cast<MemoryInit>());
      case Expression::DataDropId:
        return emitDataDrop(curr->cast<DataDrop>());
      case Expression::CallId:
        return emitCall(curr->cast<Call>());
      case Expression::CallIndirectId:
        return emitCallIndirect(curr->cast<CallIndirect>());
      case Expression::CallRefId:
        return emitCallRef(curr->cast<CallRef>());
      case Expression::ThrowId:
        return emitThrow(curr->cast<Throw>());
      case Expression::ThrowRefId:
        return emitThrowRef(curr->cast<ThrowRef>());
      case Expression::TupleMakeId:
        return emitTupleMake(curr->cast<TupleMake>());
      case Expression::TupleExtractId:
        return emitTupleExtract(curr->cast<TupleExtract>());
      case Expression::RefNullId:
        return emitRefNull(curr->cast<RefNull>());
      case Expression::RefIsNullId:
        return emitRefIsNull(curr->cast<RefIsNull>());
      case Expression::RefFuncId:
        return emitRefFunc(curr->cast<RefFunc>());
      case Expression::RefEqId:
        return emitRefEq(curr->cast<RefEq>());
      case Expression::RefAsId:
        return emitRefAs(curr->cast<RefAs>());
      case Expression::RefI31Id:
        return emitRefI31(curr->cast<RefI31>());
      case Expression::I31GetId:
        return emitI31Get(curr->cast<I31Get>());
      case Expression::RefTestId:
        return emitRefTest(curr->cast<RefTest>());
      case Expression::RefCastId:
        return emitRefCast(curr->cast<RefCast>());
      case Expression::RefGetDescId:
        return emitRefGetDesc(curr->cast<RefGetDesc>());
      case Expression::BrOnId:
        return emitBrOn(curr->cast<BrOn>());
      case Expression::StructNewId:
        return emitStructNew(curr->cast<StructNew>());
      case Expression::StructGetId:
        return emitStructGet(curr->cast<StructGet>());
      case Expression::StructSetId:
        return emitStructSet(curr->cast<StructSet>());
      case Expression::ArrayNewId:
        return emitArrayNew(curr->cast<ArrayNew>());
      case Expression::ArrayNewDataId:
        return emitArrayNewData(curr->cast<ArrayNewData>());
      case Expression::ArrayNewElemId:
        return emitArrayNewElem(curr->cast<ArrayNewElem>());
      case Expression::ArrayNewFixedId:
        return emitArrayNewFixed(curr->cast<ArrayNewFixed>());
      case Expression::ArrayGetId:
        return emitArrayGet(curr->cast<ArrayGet>());
      case Expression::ArraySetId:
        return emitArraySet(curr->cast<ArraySet>());
      case Expression::ArrayLoadId:
        return emitArrayLoad(curr->cast<ArrayLoad>());
      case Expression::ArrayStoreId:
        return emitArrayStore(curr->cast<ArrayStore>());
      case Expression::ArrayLenId:
        return emitArrayLen(curr->cast<ArrayLen>());
      case Expression::ArrayCopyId:
        return emitArrayCopy(curr->cast<ArrayCopy>());
      case Expression::ArrayFillId:
        return emitArrayFill(curr->cast<ArrayFill>());
      case Expression::ArrayInitDataId:
        return emitArrayInitData(curr->cast<ArrayInitData>());
      case Expression::ArrayInitElemId:
        return emitArrayInitElem(curr->cast<ArrayInitElem>());
      case Expression::TableGetId:
        return emitTableGet(curr->cast<TableGet>());
      case Expression::TableSetId:
        return emitTableSet(curr->cast<TableSet>());
      case Expression::TableSizeId:
        return emitTableSize(curr->cast<TableSize>());
      case Expression::TableGrowId:
        return emitTableGrow(curr->cast<TableGrow>());
      case Expression::TableFillId:
        return emitTableFill(curr->cast<TableFill>());
      case Expression::TableCopyId:
        return emitTableCopy(curr->cast<TableCopy>());
      case Expression::TableInitId:
        return emitTableInit(curr->cast<TableInit>());
      case Expression::ElemDropId:
        return emitElemDrop(curr->cast<ElemDrop>());
      case Expression::StringNewId:
        return emitStringNew(curr->cast<StringNew>());
      case Expression::StringConstId:
        return emitStringConst(curr->cast<StringConst>());
      case Expression::StringMeasureId:
        return emitStringMeasure(curr->cast<StringMeasure>());
      case Expression::StringEncodeId:
        return emitStringEncode(curr->cast<StringEncode>());
      case Expression::StringConcatId:
        return emitStringConcat(curr->cast<StringConcat>());
      case Expression::StringEqId:
        return emitStringEq(curr->cast<StringEq>());
      case Expression::StringTestId:
        return emitStringTest(curr->cast<StringTest>());
      case Expression::StringWTF16GetId:
        return emitStringWTF16Get(curr->cast<StringWTF16Get>());
      case Expression::StringSliceWTFId:
        return emitStringSliceWTF(curr->cast<StringSliceWTF>());
      case Expression::SIMDExtractId:
        return emitSIMDExtract(curr->cast<SIMDExtract>());
      case Expression::SIMDReplaceId:
        return emitSIMDReplace(curr->cast<SIMDReplace>());
      case Expression::SIMDShuffleId:
        return emitSIMDShuffle(curr->cast<SIMDShuffle>());
      case Expression::SIMDTernaryId:
        return emitSIMDTernary(curr->cast<SIMDTernary>());
      case Expression::SIMDShiftId:
        return emitSIMDShift(curr->cast<SIMDShift>());
      case Expression::SIMDLoadId:
        return emitSIMDLoad(curr->cast<SIMDLoad>());
      case Expression::SIMDLoadStoreLaneId:
        return emitSIMDLoadStoreLane(curr->cast<SIMDLoadStoreLane>());
      case Expression::AtomicRMWId:
        return emitAtomicRMW(curr->cast<AtomicRMW>());
      case Expression::AtomicCmpxchgId:
        return emitAtomicCmpxchg(curr->cast<AtomicCmpxchg>());
      case Expression::AtomicWaitId:
        return emitAtomicWait(curr->cast<AtomicWait>());
      case Expression::AtomicNotifyId:
        return emitAtomicNotify(curr->cast<AtomicNotify>());
      case Expression::AtomicFenceId:
        return emitAtomicFence(curr->cast<AtomicFence>());
      case Expression::PauseId:
        return emitPause(curr->cast<Pause>());
      case Expression::StructRMWId:
        return emitStructRMW(curr->cast<StructRMW>());
      case Expression::StructCmpxchgId:
        return emitStructCmpxchg(curr->cast<StructCmpxchg>());
      case Expression::StructWaitId:
        return emitStructWait(curr->cast<StructWait>());
      case Expression::WaitqueueNewId:
        return emitWaitqueueNew(curr->cast<WaitqueueNew>());
      case Expression::WaitqueueNotifyId:
        return emitWaitqueueNotify(curr->cast<WaitqueueNotify>());
      case Expression::PublishId:
        return emitPublish(curr->cast<Publish>());
      case Expression::ArrayRMWId:
        return emitArrayRMW(curr->cast<ArrayRMW>());
      case Expression::ArrayCmpxchgId:
        return emitArrayCmpxchg(curr->cast<ArrayCmpxchg>());
      case Expression::WideIntAddSubId:
        return emitWideIntAddSub(curr->cast<WideIntAddSub>());
      case Expression::WideIntMulId:
        return emitWideIntMul(curr->cast<WideIntMul>());
      case Expression::ConstId:
        return emitConst(curr->cast<Const>());
      case Expression::UnaryId:
        return emitUnary(curr->cast<Unary>());
      case Expression::BinaryId:
        return emitBinary(curr->cast<Binary>());
      case Expression::SelectId:
        return emitSelect(curr->cast<Select>());
      case Expression::DropId:
        emit(curr->cast<Drop>()->value);
        return nullptr;
      case Expression::ReturnId:
        return emitReturn(curr->cast<Return>());
      case Expression::UnreachableId:
        emitTrap();
        return nullptr;
      default:
        WASM_UNREACHABLE("unexpected expression in Phase 4 lowerer");
    }
  }

  llvm::Value* emitGlobalGet(GlobalGet* curr) {
    auto* gv = state.getOrCreateGlobalVar(curr->name);
    auto* ld = builder.CreateLoad(state.toLLVMType(curr->type), gv);
    ld->setMetadata(llvm::LLVMContext::MD_tbaa,
                    state.tbaa.getGlobalTag(curr->name));
    if (curr->type.isNonNullableRef()) {
      ld->setMetadata(llvm::LLVMContext::MD_nonnull,
                      llvm::MDNode::get(state.ctx, {}));
    }
    return ld;
  }

  llvm::Value* emitGlobalSet(GlobalSet* curr) {
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    auto* gv = state.getOrCreateGlobalVar(curr->name);
    auto* st = builder.CreateStore(val, gv);
    st->setMetadata(llvm::LLVMContext::MD_tbaa,
                    state.tbaa.getGlobalTag(curr->name));
    return nullptr;
  }

  llvm::Value* emitLoad(Load* curr) {
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    unsigned memIdx = state.memoryIndices.at(curr->memory);
    Memory* mem = state.memories[memIdx];
    if (curr->isAtomic() || mem->shared) {
      auto* call = builder.CreateCall(
        state.getOrCreateSharedMemLoadFunc(curr->bytes,
                                           curr->signed_,
                                           curr->offset,
                                           curr->align,
                                           curr->order,
                                           curr->type,
                                           curr->memory),
        {ptrIdx});
      if (state.options.trapsNeverHappen) {
        call->addFnAttr(llvm::Attribute::WillReturn);
        call->addFnAttr(llvm::Attribute::NoUnwind);
      }
      return call;
    }
    uint64_t offset = curr->offset.addr;
    if (isStaticMemOverflow(mem, offset, curr->bytes)) {
      emitTrap();
      return nullptr;
    }

    if (!state.options.trapsNeverHappen) {
      builder.CreateCall(
        state.getOrCreateCheckMemFunc(memIdx),
        {ptrIdx, builder.getInt64(offset), builder.getInt32(curr->bytes)});
    }

    llvm::Value* addr = makeMemPtr(memIdx, ptrIdx, offset);
    llvm::Type* loadTy = nullptr;
    if (curr->type == Type::v128) {
      loadTy = state.toLLVMType(Type::v128);
    } else if (curr->type == Type::f32) {
      loadTy = builder.getFloatTy();
    } else if (curr->type == Type::f64) {
      loadTy = builder.getDoubleTy();
    } else if (curr->bytes == 1) {
      loadTy = builder.getInt8Ty();
    } else if (curr->bytes == 2) {
      loadTy = builder.getInt16Ty();
    } else if (curr->bytes == 4) {
      loadTy = builder.getInt32Ty();
    } else {
      loadTy = builder.getInt64Ty();
    }

    // Wasm load alignment is a hint, not a UB requirement -> always align 1.
    auto* ld = builder.CreateAlignedLoad(loadTy, addr, llvm::Align(1));
    ld->setMetadata(llvm::LLVMContext::MD_tbaa,
                    state.tbaa.getMemoryTag(curr->memory));
    llvm::Value* res = ld;

    llvm::Type* targetTy = state.toLLVMType(curr->type);
    if (loadTy != targetTy) {
      res = curr->signed_ ? builder.CreateSExt(res, targetTy)
                          : builder.CreateZExt(res, targetTy);
    }
    return res;
  }

  llvm::Value* emitStore(Store* curr) {
    // Wasm evaluation order: ptr first, then value.
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }

    unsigned memIdx = state.memoryIndices.at(curr->memory);
    Memory* mem = state.memories[memIdx];
    if (curr->isAtomic() || mem->shared) {
      auto* call = builder.CreateCall(
        state.getOrCreateSharedMemStoreFunc(curr->bytes,
                                            curr->offset,
                                            curr->align,
                                            curr->order,
                                            curr->valueType,
                                            curr->memory),
        {ptrIdx, val});
      if (state.options.trapsNeverHappen) {
        call->addFnAttr(llvm::Attribute::WillReturn);
        call->addFnAttr(llvm::Attribute::NoUnwind);
      }
      return nullptr;
    }
    uint64_t offset = curr->offset.addr;
    if (isStaticMemOverflow(mem, offset, curr->bytes)) {
      emitTrap();
      return nullptr;
    }

    if (!state.options.trapsNeverHappen) {
      builder.CreateCall(
        state.getOrCreateCheckMemFunc(memIdx),
        {ptrIdx, builder.getInt64(offset), builder.getInt32(curr->bytes)});
    }

    llvm::Value* addr = makeMemPtr(memIdx, ptrIdx, offset);
    llvm::Value* storeVal = val;
    if (curr->valueType.isInteger()) {
      unsigned storeBits = curr->bytes * 8;
      if (storeVal->getType()->getIntegerBitWidth() > storeBits) {
        storeVal =
          builder.CreateTrunc(storeVal, builder.getIntNTy(storeBits));
      }
    }
    auto* st = builder.CreateAlignedStore(storeVal, addr, llvm::Align(1));
    st->setMetadata(llvm::LLVMContext::MD_tbaa,
                    state.tbaa.getMemoryTag(curr->memory));
    return nullptr;
  }

  llvm::Value* emitMemorySize(MemorySize* curr) {
    unsigned memIdx = state.memoryIndices.at(curr->memory);
    return builder.CreateCall(state.getOrCreateMemorySizeFunc(memIdx));
  }

  llvm::Value* emitMemoryGrow(MemoryGrow* curr) {
    llvm::Value* delta = emit(curr->delta);
    if (isTerminated()) {
      return nullptr;
    }
    unsigned memIdx = state.memoryIndices.at(curr->memory);
    return builder.CreateCall(state.getOrCreateMemoryGrowFunc(memIdx), {delta});
  }

  llvm::Value* emitMemoryCopy(MemoryCopy* curr) {
    llvm::Value* dest = emit(curr->dest);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* src = emit(curr->source);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* size = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    unsigned dstIdx = state.memoryIndices.at(curr->destMemory);
    unsigned srcIdx = state.memoryIndices.at(curr->sourceMemory);
    if (state.options.trapsNeverHappen && !state.memories[dstIdx]->shared &&
        !state.memories[srcIdx]->shared) {
      llvm::Value* dstPtr = makeMemPtr(dstIdx, dest, 0);
      llvm::Value* srcPtr = makeMemPtr(srcIdx, src, 0);
      // Wasm memory.copy permits overlapping regions -> memmove (NOT memcpy!).
      builder.CreateMemMove(dstPtr, llvm::Align(1), srcPtr, llvm::Align(1), size);
    } else {
      builder.CreateCall(
        state.getOrCreateMemoryCopyFunc(curr->destMemory, curr->sourceMemory),
        {dest, src, size});
    }
    return nullptr;
  }

  llvm::Value* emitMemoryFill(MemoryFill* curr) {
    llvm::Value* dest = emit(curr->dest);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* size = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    unsigned memIdx = state.memoryIndices.at(curr->memory);
    if (state.options.trapsNeverHappen && !state.memories[memIdx]->shared) {
      llvm::Value* dstPtr = makeMemPtr(memIdx, dest, 0);
      llvm::Value* byteVal = builder.CreateTrunc(val, builder.getInt8Ty());
      builder.CreateMemSet(dstPtr, byteVal, size, llvm::Align(1));
    } else {
      builder.CreateCall(state.getOrCreateMemoryFillFunc(curr->memory),
                         {dest, val, size});
    }
    return nullptr;
  }

  llvm::Value* emitMemoryInit(MemoryInit* curr) {
    llvm::Value* dest = emit(curr->dest);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* offset = emit(curr->offset);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* size = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    builder.CreateCall(
      state.getOrCreateMemoryInitFunc(curr->memory, curr->segment),
      {dest, offset, size});
    return nullptr;
  }

  llvm::Value* emitDataDrop(DataDrop* curr) {
    builder.CreateCall(state.getOrCreateDataDropFunc(curr->segment));
    return nullptr;
  }

  llvm::Value* emitCall(Call* curr) {
    std::vector<llvm::Value*> args;
    args.reserve(curr->operands.size());
    for (auto* op : curr->operands) {
      llvm::Value* v = emit(op);
      if (isTerminated()) {
        return nullptr;
      }
      args.push_back(v);
    }
    auto* callee = state.getOrCreateCallFunc(curr->target, curr->isReturn);
    auto* callInst = builder.CreateCall(callee, args);
    if (curr->isReturn) {
      builder.CreateUnreachable();
      return nullptr;
    }
    return curr->type == Type::none ? nullptr : static_cast<llvm::Value*>(callInst);
  }

  llvm::Value* emitCallIndirect(CallIndirect* curr) {
    // Wasm evaluation order: operands first, then table index target.
    std::vector<llvm::Value*> args;
    args.reserve(curr->operands.size() + 1);
    for (auto* op : curr->operands) {
      llvm::Value* v = emit(op);
      if (isTerminated()) {
        return nullptr;
      }
      args.push_back(v);
    }
    llvm::Value* targetIdx = emit(curr->target);
    if (isTerminated()) {
      return nullptr;
    }
    args.push_back(targetIdx);
    auto* callee = state.getOrCreateCallIndirectFunc(
      curr->table, curr->heapType, curr->isReturn);
    auto* callInst = builder.CreateCall(callee, args);
    if (curr->isReturn) {
      builder.CreateUnreachable();
      return nullptr;
    }
    return curr->type == Type::none ? nullptr : static_cast<llvm::Value*>(callInst);
  }

  llvm::Value* emitCallRef(CallRef* curr) {
    // Wasm evaluation order: operands first, then target function ref.
    std::vector<llvm::Value*> args;
    args.reserve(curr->operands.size() + 1);
    for (auto* op : curr->operands) {
      llvm::Value* v = emit(op);
      if (isTerminated()) {
        return nullptr;
      }
      args.push_back(v);
    }
    llvm::Value* targetVal = emit(curr->target);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->target->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    args.push_back(targetVal);
    HeapType ht = curr->target->type.getHeapType();
    auto* callee = state.getOrCreateCallRefFunc(
      ht, curr->isReturn, curr->target->type.isNonNullableRef());
    auto* callInst = builder.CreateCall(callee, args);
    markArgNonNullIfTNH(callInst, static_cast<unsigned>(args.size() - 1));
    if (!curr->isReturn && curr->target->type.isNonNullableRef()) {
      if (auto it = state.wasmModule->indirectCallEffects.find(ht);
          it != state.wasmModule->indirectCallEffects.end()) {
        const auto* eff = it->second.get();
        bool hasEH = state.wasmModule->features.hasExceptionHandling();
        bool mayThrow = hasEH && eff->throws();
        bool mayTailCallDiverge =
          state.wasmModule->features.hasTailCall() && eff->trap &&
          (!state.callInfo || state.callInfo->anyReturnCall);
        if (!eff->suspends && (!eff->trap || state.options.trapsNeverHappen) &&
            !mayThrow) {
          callInst->addFnAttr(llvm::Attribute::NoUnwind);
          if (!eff->mayNotReturn && !mayTailCallDiverge) {
            callInst->addFnAttr(llvm::Attribute::WillReturn);
          }
        }
      }
    }
    if (curr->isReturn) {
      builder.CreateUnreachable();
      return nullptr;
    }
    return curr->type == Type::none ? nullptr : static_cast<llvm::Value*>(callInst);
  }

  llvm::Value* emitThrow(Throw* curr) {
    std::vector<llvm::Value*> args;
    args.reserve(curr->operands.size());
    for (auto* op : curr->operands) {
      llvm::Value* v = emit(op);
      if (isTerminated()) {
        return nullptr;
      }
      args.push_back(v);
    }
    builder.CreateCall(state.getOrCreateThrowFunc(curr->tag), args);
    builder.CreateUnreachable();
    return nullptr;
  }

  llvm::Value* emitThrowRef(ThrowRef* curr) {
    llvm::Value* exn = emit(curr->exnref);
    if (isTerminated()) {
      return nullptr;
    }
    builder.CreateCall(state.getOrCreateThrowRefFunc(curr->exnref->type), {exn});
    builder.CreateUnreachable();
    return nullptr;
  }

  llvm::Value* emitTupleMake(TupleMake* curr) {
    std::vector<llvm::Value*> elems;
    elems.reserve(curr->operands.size());
    for (auto* op : curr->operands) {
      llvm::Value* v = emit(op);
      if (isTerminated()) {
        return nullptr;
      }
      elems.push_back(v);
    }
    llvm::Value* agg = llvm::PoisonValue::get(state.toLLVMType(curr->type));
    for (unsigned i = 0; i < elems.size(); ++i) {
      agg = builder.CreateInsertValue(agg, elems[i], i);
    }
    return agg;
  }

  llvm::Value* emitTupleExtract(TupleExtract* curr) {
    llvm::Value* tup = emit(curr->tuple);
    if (isTerminated()) {
      return nullptr;
    }
    if (!curr->tuple->type.isTuple()) {
      // 1-element tuples collapse to their single scalar type in Binaryen IR.
      return tup;
    }
    return builder.CreateExtractValue(tup, curr->index);
  }

  llvm::Value* emitRefNull(RefNull* curr) {
    auto* ptrTy = llvm::cast<llvm::PointerType>(state.toLLVMType(curr->type));
    return llvm::ConstantPointerNull::get(ptrTy);
  }

  llvm::Value* emitRefIsNull(RefIsNull* curr) {
    llvm::Value* v = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    auto* nullVal =
      llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(v->getType()));
    return builder.CreateZExt(builder.CreateICmpEQ(v, nullVal),
                              builder.getInt32Ty());
  }

  llvm::Value* emitRefFunc(RefFunc* curr) {
    return builder.CreateCall(state.getOrCreateRefFuncFunc(curr->func, curr->type));
  }

  llvm::Value* emitRefEq(RefEq* curr) {
    llvm::Value* l = emit(curr->left);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* r = emit(curr->right);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateZExt(builder.CreateICmpEQ(l, r), builder.getInt32Ty());
  }

  llvm::Value* emitRefAs(RefAs* curr) {
    llvm::Value* v = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->op == RefAsNonNull) {
      if (curr->value->type.isBottomRef()) {
        emitTrap();
        return nullptr;
      }
      if (curr->value->type.isNonNullableRef()) {
        return v;
      }
      auto* call = builder.CreateCall(
        state.getOrCreateRefAsFunc(RefAsNonNull, curr->value->type, curr->type),
        {v});
      if (state.options.trapsNeverHappen) {
        call->addFnAttr(llvm::Attribute::WillReturn);
        call->addFnAttr(llvm::Attribute::NoUnwind);
        markArgNonNullIfTNH(call, 0);
      }
      return call;
    }
    return builder.CreateCall(
      state.getOrCreateRefAsFunc(curr->op, curr->value->type, curr->type), {v});
  }

  llvm::Value* emitRefI31(RefI31* curr) {
    llvm::Value* v = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateCall(
      state.getOrCreateRefI31Func(curr->type.getHeapType().getShared()), {v});
  }

  llvm::Value* emitI31Get(I31Get* curr) {
    llvm::Value* v = emit(curr->i31);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->i31->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateI31GetFunc(curr->signed_,
                                  curr->i31->type.getHeapType().getShared(),
                                  canSpeculateNonNull(curr->i31->type)),
      {v});
    if (curr->i31->type.isNonNullableRef() || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  llvm::Value* emitRefTest(RefTest* curr) {
    llvm::Value* v = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateCall(state.getOrCreateRefTestFunc(curr->castType), {v});
  }

  llvm::Value* emitRefCast(RefCast* curr) {
    // Evaluation order: ref first, then desc (if present).
    llvm::Value* v = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* descVal = nullptr;
    if (curr->desc) {
      descVal = emit(curr->desc);
      if (isTerminated()) {
        return nullptr;
      }
      if (curr->desc->type.isBottomRef()) {
        emitTrap();
        return nullptr;
      }
    }
    if (!curr->desc && Type::isSubType(curr->ref->type, curr->type)) {
      return v;
    }
    std::optional<Type> descTy =
      curr->desc ? std::optional<Type>(curr->desc->type) : std::nullopt;
    std::vector<llvm::Value*> args = {v};
    if (descVal) {
      args.push_back(descVal);
    }
    auto* call =
      builder.CreateCall(state.getOrCreateRefCastFunc(curr->type, descTy), args);
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      if (curr->type.isNonNullableRef()) {
        markArgNonNullIfTNH(call, 0);
      }
      if (descVal) {
        markArgNonNullIfTNH(call, 1);
      }
    }
    return call;
  }

  llvm::Value* emitRefGetDesc(RefGetDesc* curr) {
    llvm::Value* v = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateRefGetDescFunc(curr->ref->type.getHeapType(),
                                      curr->type,
                                      canSpeculateNonNull(curr->ref->type)),
      {v});
    if (curr->ref->type.isNonNullableRef() || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  llvm::Value* emitBrOn(BrOn* curr) {
    // Evaluation order: ref first, then desc (if present).
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* d = nullptr;
    if (curr->desc) {
      d = emit(curr->desc);
      if (isTerminated()) {
        return nullptr;
      }
      if (curr->desc->type.isBottomRef()) {
        emitTrap();
        return nullptr;
      }
    }

    auto target = labels.at(curr->name);

    // Helper: emit non-speculatable refinement cast/as_non_null after a branch
    // check has already established the narrowed type.
    auto refineAfterCheck = [&](llvm::Value* val,
                                Type fromTy,
                                Type toTy,
                                bool isMatchBranch) -> llvm::Value* {
      if (Type::isSubType(fromTy, toTy)) {
        return val;
      }
      if (!isMatchBranch && toTy == fromTy.with(NonNullable)) {
        auto* c = builder.CreateCall(
          state.getOrCreateRefAsFunc(RefAsNonNull, fromTy, toTy), {val});
        c->addFnAttr(llvm::Attribute::WillReturn);
        c->addFnAttr(llvm::Attribute::NoUnwind);
        return c;
      }
      std::optional<Type> descTy =
        (isMatchBranch && curr->desc) ? std::optional<Type>(curr->desc->type)
                                      : std::nullopt;
      std::vector<llvm::Value*> args = {val};
      if (descTy) {
        args.push_back(d);
      }
      auto* c =
        builder.CreateCall(state.getOrCreateRefCastFunc(toTy, descTy), args);
      c->addFnAttr(llvm::Attribute::WillReturn);
      c->addFnAttr(llvm::Attribute::NoUnwind);
      return c;
    };

    if (curr->op == BrOnNull) {
      if (curr->ref->type.isBottomRef()) {
        builder.CreateBr(target.destBB);
        return nullptr;
      }
      auto* nullVal =
        llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(r->getType()));
      llvm::Value* isNull = builder.CreateICmpEQ(r, nullVal);
      auto* fallBB =
        llvm::BasicBlock::Create(state.ctx, "bron.cont", state.llvmFunc);
      builder.CreateCondBr(isNull, target.destBB, fallBB);
      fallBB->moveAfter(&state.llvmFunc->back());
      builder.SetInsertPoint(fallBB);
      if (curr->ref->type.isNullableRef() && curr->type.isNonNullableRef()) {
        auto* c = builder.CreateCall(
          state.getOrCreateRefAsFunc(RefAsNonNull, curr->ref->type, curr->type),
          {r});
        c->addFnAttr(llvm::Attribute::WillReturn);
        c->addFnAttr(llvm::Attribute::NoUnwind);
        return c;
      }
      return r;
    }

    if (curr->op == BrOnNonNull) {
      if (curr->ref->type.isBottomRef()) {
        return nullptr;
      }
      auto* nullVal =
        llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(r->getType()));
      llvm::Value* isNonNull = builder.CreateICmpNE(r, nullVal);
      auto* takenBB =
        llvm::BasicBlock::Create(state.ctx, "bron.taken", state.llvmFunc);
      auto* fallBB =
        llvm::BasicBlock::Create(state.ctx, "bron.cont", state.llvmFunc);
      builder.CreateCondBr(isNonNull, takenBB, fallBB);

      builder.SetInsertPoint(takenBB);
      llvm::Value* sentVal = r;
      Type sentTy = curr->getSentType();
      if (curr->ref->type.isNullableRef() && sentTy.isNonNullableRef()) {
        auto* c = builder.CreateCall(
          state.getOrCreateRefAsFunc(RefAsNonNull, curr->ref->type, sentTy),
          {r});
        c->addFnAttr(llvm::Attribute::WillReturn);
        c->addFnAttr(llvm::Attribute::NoUnwind);
        sentVal = c;
      }
      storeSlots(builder, target.valueSlots, sentVal);
      builder.CreateBr(target.destBB);

      fallBB->moveAfter(&state.llvmFunc->back());
      builder.SetInsertPoint(fallBB);
      return nullptr;
    }

    // BrOnCast / BrOnCastFail / BrOnCastDescEq / BrOnCastDescEqFail
    llvm::CallInst* testCall = nullptr;
    if (curr->desc) {
      testCall = builder.CreateCall(
        state.getOrCreateRefTestDescEqFunc(curr->castType, curr->desc->type),
        {r, d});
      if (curr->desc->type.isNonNullableRef() || state.options.trapsNeverHappen) {
        testCall->addFnAttr(llvm::Attribute::WillReturn);
        testCall->addFnAttr(llvm::Attribute::NoUnwind);
      }
      markArgNonNullIfTNH(testCall, 1);
    } else {
      testCall =
        builder.CreateCall(state.getOrCreateRefTestFunc(curr->castType), {r});
    }

    bool branchOnMatch =
      (curr->op == BrOnCast || curr->op == BrOnCastDescEq);
    llvm::Value* cond = branchOnMatch
                          ? builder.CreateICmpNE(testCall, builder.getInt32(0))
                          : builder.CreateICmpEQ(testCall, builder.getInt32(0));

    auto* takenBB =
      llvm::BasicBlock::Create(state.ctx, "bron.taken", state.llvmFunc);
    auto* fallBB =
      llvm::BasicBlock::Create(state.ctx, "bron.cont", state.llvmFunc);
    builder.CreateCondBr(cond, takenBB, fallBB);

    builder.SetInsertPoint(takenBB);
    Type sentTy = curr->getSentType();
    llvm::Value* sentVal =
      refineAfterCheck(r, curr->ref->type, sentTy, branchOnMatch);
    storeSlots(builder, target.valueSlots, sentVal);
    builder.CreateBr(target.destBB);

    fallBB->moveAfter(&state.llvmFunc->back());
    builder.SetInsertPoint(fallBB);
    return refineAfterCheck(r, curr->ref->type, curr->type, !branchOnMatch);
  }

  // ---- GC Structs ----

  llvm::Value* emitStructNew(StructNew* curr) {
    // Evaluation order: operands first, then descriptor (if any).
    std::vector<llvm::Value*> args;
    args.reserve(curr->operands.size() + (curr->desc ? 1 : 0));
    for (auto* op : curr->operands) {
      llvm::Value* v = emit(op);
      if (isTerminated()) {
        return nullptr;
      }
      args.push_back(v);
    }
    if (curr->desc) {
      llvm::Value* descVal = emit(curr->desc);
      if (isTerminated()) {
        return nullptr;
      }
      if (curr->desc->type.isBottomRef()) {
        emitTrap();
        return nullptr;
      }
      args.push_back(descVal);
    }
    HeapType ht = curr->type.getHeapType();
    auto* fn = state.getOrCreateStructNewFunc(
      ht, curr->isWithDefault(), curr->desc != nullptr);
    auto* call = builder.CreateCall(fn, args);
    if (curr->desc &&
        (curr->desc->type.isNonNullableRef() || state.options.trapsNeverHappen)) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    if (curr->desc) {
      markArgNonNullIfTNH(call, static_cast<unsigned>(args.size() - 1));
    }
    return call;
  }

  llvm::Value* emitStructGet(StructGet* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    const Field& field = ht.getStruct().fields[curr->index];
    auto* fn = state.getOrCreateStructGetFunc(
      ht,
      curr->index,
      curr->signed_,
      curr->order,
      canSpeculateNonNull(curr->ref->type));
    auto* call = builder.CreateCall(fn, {r});
    bool nonTrapping =
      curr->ref->type.isNonNullableRef() || state.options.trapsNeverHappen;
    bool isAtomicOrShared = curr->isAtomic() || ht.isShared();
    if (nonTrapping) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    if (!isAtomicOrShared && field.mutable_ == Mutable) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getStructFieldTag(ht, curr->index));
    }
    return call;
  }

  llvm::Value* emitStructSet(StructSet* curr) {
    // Evaluation order: ref first, then value.
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* v = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* fn = state.getOrCreateStructSetFunc(ht, curr->index, curr->order);
    auto* call = builder.CreateCall(fn, {r, v});
    if (curr->ref->type.isNonNullableRef() || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    if (!curr->isAtomic() && !ht.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getStructFieldTag(ht, curr->index));
    }
    return nullptr;
  }

  // ---- GC Arrays ----

  llvm::Value* emitArrayNew(ArrayNew* curr) {
    // Evaluation order: init (if present), then size.
    std::vector<llvm::Value*> args;
    if (curr->init) {
      llvm::Value* initVal = emit(curr->init);
      if (isTerminated()) {
        return nullptr;
      }
      args.push_back(initVal);
    }
    llvm::Value* sizeVal = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    args.push_back(sizeVal);
    HeapType ht = curr->type.getHeapType();
    return builder.CreateCall(
      state.getOrCreateArrayNewFunc(ht, curr->isWithDefault()), args);
  }

  llvm::Value* emitArrayNewData(ArrayNewData* curr) {
    // Evaluation order: offset, then size.
    llvm::Value* off = emit(curr->offset);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* size = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateArrayNewSegFunc(
        OpaqueOpKind::ArrayNewData, curr->type.getHeapType(), curr->segment),
      {off, size});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    return call;
  }

  llvm::Value* emitArrayNewElem(ArrayNewElem* curr) {
    llvm::Value* off = emit(curr->offset);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* size = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateArrayNewSegFunc(
        OpaqueOpKind::ArrayNewElem, curr->type.getHeapType(), curr->segment),
      {off, size});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    return call;
  }

  llvm::Value* emitArrayNewFixed(ArrayNewFixed* curr) {
    std::vector<llvm::Value*> args;
    args.reserve(curr->values.size());
    for (auto* v : curr->values) {
      llvm::Value* lv = emit(v);
      if (isTerminated()) {
        return nullptr;
      }
      args.push_back(lv);
    }
    return builder.CreateCall(
      state.getOrCreateArrayNewFixedFunc(
        curr->type.getHeapType(), static_cast<Index>(curr->values.size())),
      args);
  }

  llvm::Value* emitArrayGet(ArrayGet* curr) {
    // Evaluation order: ref, then index.
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    const Field& elem = ht.getArray().element;
    auto* call = builder.CreateCall(
      state.getOrCreateArrayGetFunc(ht, curr->signed_, curr->order), {r, idx});
    bool isAtomicOrShared = curr->isAtomic() || ht.isShared();
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!isAtomicOrShared && elem.mutable_ == Mutable) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(ht));
    }
    return call;
  }

  llvm::Value* emitArraySet(ArraySet* curr) {
    // Evaluation order: ref, index, value.
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArraySetFunc(ht, curr->order), {r, idx, val});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!curr->isAtomic() && !ht.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(ht));
    }
    return nullptr;
  }

  llvm::Value* emitArrayLoad(ArrayLoad* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArrayLoadFunc(
        ht, curr->bytes, curr->signed_, curr->offset, curr->align, curr->type),
      {r, idx});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!ht.isShared() && ht.getArray().element.mutable_ == Mutable) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(ht));
    }
    return call;
  }

  llvm::Value* emitArrayStore(ArrayStore* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArrayStoreFunc(
        ht, curr->bytes, curr->offset, curr->align, curr->value->type),
      {r, idx, val});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!ht.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(ht));
    }
    return nullptr;
  }

  llvm::Value* emitArrayLen(ArrayLen* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateArrayLenFunc(curr->ref->type.getHeapType().getShared(),
                                    canSpeculateNonNull(curr->ref->type)),
      {r});
    if (curr->ref->type.isNonNullableRef() || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  llvm::Value* emitArrayCopy(ArrayCopy* curr) {
    // Evaluation order: destRef, destIndex, srcRef, srcIndex, length.
    llvm::Value* dst = emit(curr->destRef);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* dstIdx = emit(curr->destIndex);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* src = emit(curr->srcRef);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* srcIdx = emit(curr->srcIndex);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* len = emit(curr->length);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->destRef->type.isBottomRef() || curr->srcRef->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType dstHT = curr->destRef->type.getHeapType();
    HeapType srcHT = curr->srcRef->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArrayCopyFunc(dstHT, srcHT),
      {dst, dstIdx, src, srcIdx, len});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
      markArgNonNullIfTNH(call, 2);
    }
    if (!dstHT.isShared() && !srcHT.isShared() && dstHT == srcHT) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(dstHT));
    }
    return nullptr;
  }

  llvm::Value* emitArrayFill(ArrayFill* curr) {
    // Evaluation order: ref, index, value, size.
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* sz = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call =
      builder.CreateCall(state.getOrCreateArrayFillFunc(ht), {r, idx, val, sz});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!ht.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(ht));
    }
    return nullptr;
  }

  llvm::Value* emitArrayInitData(ArrayInitData* curr) {
    // Evaluation order: ref, index, offset, size.
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* off = emit(curr->offset);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* sz = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArrayInitSegFunc(
        OpaqueOpKind::ArrayInitData, ht, curr->segment),
      {r, idx, off, sz});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!ht.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(ht));
    }
    return nullptr;
  }

  llvm::Value* emitArrayInitElem(ArrayInitElem* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* off = emit(curr->offset);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* sz = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArrayInitSegFunc(
        OpaqueOpKind::ArrayInitElem, ht, curr->segment),
      {r, idx, off, sz});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!ht.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa, state.tbaa.getArrayTag(ht));
    }
    return nullptr;
  }

  // ---- Tables ----

  llvm::Value* emitTableGet(TableGet* curr) {
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call =
      builder.CreateCall(state.getOrCreateTableGetFunc(curr->table), {idx});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    call->setMetadata(llvm::LLVMContext::MD_tbaa,
                      state.tbaa.getTableTag(curr->table));
    return call;
  }

  llvm::Value* emitTableSet(TableSet* curr) {
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(state.getOrCreateTableSetFunc(curr->table),
                                    {idx, val});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    call->setMetadata(llvm::LLVMContext::MD_tbaa,
                      state.tbaa.getTableTag(curr->table));
    return nullptr;
  }

  llvm::Value* emitTableSize(TableSize* curr) {
    return builder.CreateCall(state.getOrCreateTableSizeFunc(curr->table));
  }

  llvm::Value* emitTableGrow(TableGrow* curr) {
    // Evaluation order: value, then delta.
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* delta = emit(curr->delta);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateCall(state.getOrCreateTableGrowFunc(curr->table),
                              {val, delta});
  }

  llvm::Value* emitTableFill(TableFill* curr) {
    // Evaluation order: dest, value, size.
    llvm::Value* dest = emit(curr->dest);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* sz = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(state.getOrCreateTableFillFunc(curr->table),
                                    {dest, val, sz});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    call->setMetadata(llvm::LLVMContext::MD_tbaa,
                      state.tbaa.getTableTag(curr->table));
    return nullptr;
  }

  llvm::Value* emitTableCopy(TableCopy* curr) {
    // Evaluation order: dest, source, size.
    llvm::Value* dest = emit(curr->dest);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* src = emit(curr->source);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* sz = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateTableCopyFunc(curr->destTable, curr->sourceTable),
      {dest, src, sz});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    if (curr->destTable == curr->sourceTable) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getTableTag(curr->destTable));
    }
    return nullptr;
  }

  llvm::Value* emitTableInit(TableInit* curr) {
    // Evaluation order: dest, offset, size.
    llvm::Value* dest = emit(curr->dest);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* off = emit(curr->offset);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* sz = emit(curr->size);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateTableInitFunc(curr->table, curr->segment),
      {dest, off, sz});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    call->setMetadata(llvm::LLVMContext::MD_tbaa,
                      state.tbaa.getTableTag(curr->table));
    return nullptr;
  }

  llvm::Value* emitElemDrop(ElemDrop* curr) {
    builder.CreateCall(state.getOrCreateElemDropFunc(curr->segment));
    return nullptr;
  }

  // ---- Strings ----

  llvm::Value* emitStringNew(StringNew* curr) {
    // Evaluation order: ref, then start (if any), then end (if any).
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->op == StringNewFromCodePoint) {
      auto* call = builder.CreateCall(
        state.getOrCreateStringNewFunc(curr->op, std::nullopt), {r});
      if (state.options.trapsNeverHappen) {
        call->addFnAttr(llvm::Attribute::WillReturn);
        call->addFnAttr(llvm::Attribute::NoUnwind);
      }
      return call;
    }
    llvm::Value* start = emit(curr->start);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* end = emit(curr->end);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType arrHT = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateStringNewFunc(curr->op, arrHT), {r, start, end});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    if (!arrHT.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getArrayTag(arrHT));
    }
    return call;
  }

  llvm::Value* emitStringConst(StringConst* curr) {
    return builder.CreateCall(state.getOrCreateStringConstFunc(curr->string));
  }

  llvm::Value* emitStringMeasure(StringMeasure* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    Shareability share = curr->ref->type.getHeapType().getShared();
    // JS string builtins trap on non-string externrefs even if non-null; only
    // values statically typed as non-null `string` are known non-trapping.
    bool knownNonNullString =
      curr->ref->type.isNonNullableRef() && curr->ref->type.isString();
    auto* call = builder.CreateCall(
      state.getOrCreateStringMeasureFunc(
        curr->op, share, state.options.shrinkLevel == 0 && knownNonNullString),
      {r});
    if (knownNonNullString || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  llvm::Value* emitStringEncode(StringEncode* curr) {
    // Evaluation order: str, array, start.
    llvm::Value* s = emit(curr->str);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* arr = emit(curr->array);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* start = emit(curr->start);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->str->type.isBottomRef() || curr->array->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType arrHT = curr->array->type.getHeapType();
    Shareability strShare = curr->str->type.getHeapType().getShared();
    auto* call = builder.CreateCall(
      state.getOrCreateStringEncodeFunc(curr->op, arrHT, strShare),
      {s, arr, start});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
      markArgNonNullIfTNH(call, 1);
    }
    if (!arrHT.isShared()) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getArrayTag(arrHT));
    }
    return call;
  }

  llvm::Value* emitStringConcat(StringConcat* curr) {
    llvm::Value* l = emit(curr->left);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* r = emit(curr->right);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->left->type.isBottomRef() || curr->right->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    Shareability share = curr->left->type.getHeapType().getShared();
    auto* call =
      builder.CreateCall(state.getOrCreateStringConcatFunc(share), {l, r});
    bool knownNonNullStrings =
      curr->left->type.isNonNullableRef() && curr->left->type.isString() &&
      curr->right->type.isNonNullableRef() && curr->right->type.isString();
    if (knownNonNullStrings || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    markArgNonNullIfTNH(call, 1);
    return call;
  }

  llvm::Value* emitStringEq(StringEq* curr) {
    llvm::Value* l = emit(curr->left);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* r = emit(curr->right);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->op == StringEqCompare &&
        (curr->left->type.isBottomRef() || curr->right->type.isBottomRef())) {
      emitTrap();
      return nullptr;
    }
    Shareability share = curr->left->type.getHeapType().getShared();
    // string.eq allows null but traps on non-null non-string externrefs;
    // string.compare traps on null or non-string externrefs.
    bool nonTrapping =
      state.options.trapsNeverHappen ||
      (curr->op == StringEqEqual
         ? ((curr->left->type.isString() || curr->left->type.isBottomRef()) &&
            (curr->right->type.isString() || curr->right->type.isBottomRef()))
         : (curr->left->type.isNonNullableRef() &&
            curr->left->type.isString() &&
            curr->right->type.isNonNullableRef() &&
            curr->right->type.isString()));
    auto* call = builder.CreateCall(
      state.getOrCreateStringEqFunc(curr->op, share, nonTrapping), {l, r});
    if (curr->op == StringEqCompare) {
      markArgNonNullIfTNH(call, 0);
      markArgNonNullIfTNH(call, 1);
    }
    return call;
  }

  llvm::Value* emitStringTest(StringTest* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    Shareability share = curr->ref->type.getHeapType().getShared();
    return builder.CreateCall(state.getOrCreateStringTestFunc(share), {r});
  }

  llvm::Value* emitStringWTF16Get(StringWTF16Get* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* pos = emit(curr->pos);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    Shareability share = curr->ref->type.getHeapType().getShared();
    auto* call =
      builder.CreateCall(state.getOrCreateStringWTF16GetFunc(share), {r, pos});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    return call;
  }

  llvm::Value* emitStringSliceWTF(StringSliceWTF* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* start = emit(curr->start);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* end = emit(curr->end);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    Shareability share = curr->ref->type.getHeapType().getShared();
    auto* call = builder.CreateCall(state.getOrCreateStringSliceWTFFunc(share),
                                    {r, start, end});
    bool knownNonNullString =
      curr->ref->type.isNonNullableRef() && curr->ref->type.isString();
    if (knownNonNullString || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  // ---- SIMD, Atomics, Shared-Everything, and Wide Arithmetic ----

  llvm::Type* vecTy(llvm::Type* elemTy, unsigned lanes) {
    return llvm::FixedVectorType::get(elemTy, lanes);
  }

  llvm::Value* asVec(llvm::Value* v, llvm::Type* elemTy, unsigned lanes) {
    return builder.CreateBitCast(v, vecTy(elemTy, lanes));
  }

  llvm::Value* toV128(llvm::Value* v) {
    return builder.CreateBitCast(v, state.toLLVMType(Type::v128));
  }

  llvm::Value* emitSIMDExtract(SIMDExtract* curr) {
    llvm::Value* v = emit(curr->vec);
    if (isTerminated()) {
      return nullptr;
    }
    auto* idx = builder.getInt32(curr->index);
    switch (curr->op) {
      case ExtractLaneSVecI8x16:
        return builder.CreateSExt(
          builder.CreateExtractElement(asVec(v, builder.getInt8Ty(), 16), idx),
          builder.getInt32Ty());
      case ExtractLaneUVecI8x16:
        return builder.CreateZExt(
          builder.CreateExtractElement(asVec(v, builder.getInt8Ty(), 16), idx),
          builder.getInt32Ty());
      case ExtractLaneSVecI16x8:
        return builder.CreateSExt(
          builder.CreateExtractElement(asVec(v, builder.getInt16Ty(), 8), idx),
          builder.getInt32Ty());
      case ExtractLaneUVecI16x8:
        return builder.CreateZExt(
          builder.CreateExtractElement(asVec(v, builder.getInt16Ty(), 8), idx),
          builder.getInt32Ty());
      case ExtractLaneVecI32x4:
        return builder.CreateExtractElement(asVec(v, builder.getInt32Ty(), 4),
                                            idx);
      case ExtractLaneVecI64x2:
        return builder.CreateExtractElement(asVec(v, builder.getInt64Ty(), 2),
                                            idx);
      case ExtractLaneVecF32x4:
        return builder.CreateExtractElement(asVec(v, builder.getFloatTy(), 4),
                                            idx);
      case ExtractLaneVecF64x2:
        return builder.CreateExtractElement(asVec(v, builder.getDoubleTy(), 2),
                                            idx);
      default:
        return builder.CreateCall(
          state.getOrCreateSIMDExtractFunc(curr->op, curr->index, curr->type),
          {v});
    }
  }

  llvm::Value* emitSIMDReplace(SIMDReplace* curr) {
    // Evaluation order: vec, then value.
    llvm::Value* v = emit(curr->vec);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    auto* idx = builder.getInt32(curr->index);
    switch (curr->op) {
      case ReplaceLaneVecI8x16:
        return toV128(builder.CreateInsertElement(
          asVec(v, builder.getInt8Ty(), 16),
          builder.CreateTrunc(val, builder.getInt8Ty()),
          idx));
      case ReplaceLaneVecI16x8:
        return toV128(builder.CreateInsertElement(
          asVec(v, builder.getInt16Ty(), 8),
          builder.CreateTrunc(val, builder.getInt16Ty()),
          idx));
      case ReplaceLaneVecI32x4:
        return toV128(builder.CreateInsertElement(
          asVec(v, builder.getInt32Ty(), 4), val, idx));
      case ReplaceLaneVecI64x2:
        return toV128(builder.CreateInsertElement(
          asVec(v, builder.getInt64Ty(), 2), val, idx));
      case ReplaceLaneVecF32x4:
        return toV128(builder.CreateInsertElement(
          asVec(v, builder.getFloatTy(), 4), val, idx));
      case ReplaceLaneVecF64x2:
        return toV128(builder.CreateInsertElement(
          asVec(v, builder.getDoubleTy(), 2), val, idx));
      default:
        return builder.CreateCall(
          state.getOrCreateSIMDReplaceFunc(
            curr->op, curr->index, curr->value->type),
          {v, val});
    }
  }

  llvm::Value* emitSIMDShuffle(SIMDShuffle* curr) {
    llvm::Value* l = emit(curr->left);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* r = emit(curr->right);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::SmallVector<int, 16> mask;
    mask.reserve(16);
    for (uint8_t m : curr->mask) {
      mask.push_back(static_cast<int>(m));
    }
    return builder.CreateShuffleVector(l, r, mask);
  }

  llvm::Value* emitSIMDTernary(SIMDTernary* curr) {
    llvm::Value* a = emit(curr->a);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* b = emit(curr->b);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* c = emit(curr->c);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->op == Bitselect) {
      llvm::Value* allOnes = llvm::Constant::getAllOnesValue(a->getType());
      llvm::Value* notC = builder.CreateXor(c, allOnes);
      return builder.CreateOr(builder.CreateAnd(a, c),
                              builder.CreateAnd(b, notC));
    }
    return builder.CreateCall(state.getOrCreateSIMDTernaryFunc(curr->op),
                              {a, b, c});
  }

  llvm::Value* emitSIMDShift(SIMDShift* curr) {
    llvm::Value* v = emit(curr->vec);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* s = emit(curr->shift);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateCall(state.getOrCreateSIMDShiftFunc(curr->op), {v, s});
  }

  llvm::Value* emitSIMDLoad(SIMDLoad* curr) {
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateSIMDLoadFunc(
        curr->op, curr->offset, curr->align, curr->memory),
      {ptrIdx});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    if (!state.wasmModule->getMemory(curr->memory)->shared) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getMemoryTag(curr->memory));
    }
    return call;
  }

  llvm::Value* emitSIMDLoadStoreLane(SIMDLoadStoreLane* curr) {
    // Evaluation order: ptr, then vec.
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* vec = emit(curr->vec);
    if (isTerminated()) {
      return nullptr;
    }
    bool isStore = curr->isStore();
    auto* call = builder.CreateCall(
      state.getOrCreateSIMDLoadStoreLaneFunc(
        curr->op, curr->offset, curr->align, curr->index, curr->memory, isStore),
      {ptrIdx, vec});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    if (!state.wasmModule->getMemory(curr->memory)->shared) {
      call->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getMemoryTag(curr->memory));
    }
    return isStore ? nullptr : static_cast<llvm::Value*>(call);
  }

  llvm::Value* emitAtomicRMW(AtomicRMW* curr) {
    // Evaluation order: ptr, then value.
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateAtomicRMWFunc(curr->op,
                                     curr->bytes,
                                     curr->offset,
                                     curr->order,
                                     curr->type,
                                     curr->memory),
      {ptrIdx, val});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    return call;
  }

  llvm::Value* emitAtomicCmpxchg(AtomicCmpxchg* curr) {
    // Evaluation order: ptr, expected, replacement.
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* expected = emit(curr->expected);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* repl = emit(curr->replacement);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateAtomicCmpxchgFunc(
        curr->bytes, curr->offset, curr->order, curr->type, curr->memory),
      {ptrIdx, expected, repl});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    return call;
  }

  llvm::Value* emitAtomicWait(AtomicWait* curr) {
    // Evaluation order: ptr, expected, timeout.
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* expected = emit(curr->expected);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* timeout = emit(curr->timeout);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateAtomicWaitFunc(
        curr->offset, curr->expectedType, curr->memory),
      {ptrIdx, expected, timeout});
    if (state.options.trapsNeverHappen) {
      // Omit WillReturn: atomic.wait can block indefinitely waiting for a
      // notification (e.g. negative timeout) without trapping.
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    return call;
  }

  llvm::Value* emitAtomicNotify(AtomicNotify* curr) {
    // Evaluation order: ptr, notifyCount.
    llvm::Value* ptrIdx = emit(curr->ptr);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* count = emit(curr->notifyCount);
    if (isTerminated()) {
      return nullptr;
    }
    auto* call = builder.CreateCall(
      state.getOrCreateAtomicNotifyFunc(curr->offset, curr->memory),
      {ptrIdx, count});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    return call;
  }

  llvm::Value* emitAtomicFence(AtomicFence* curr) {
    builder.CreateCall(state.getOrCreateAtomicFenceFunc(curr->order));
    return nullptr;
  }

  llvm::Value* emitPause(Pause*) {
    builder.CreateCall(state.getOrCreatePauseFunc());
    return nullptr;
  }

  llvm::Value* emitStructRMW(StructRMW* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* v = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateStructRMWFunc(curr->op, ht, curr->index, curr->order),
      {r, v});
    if (curr->ref->type.isNonNullableRef() || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  llvm::Value* emitStructCmpxchg(StructCmpxchg* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* expected = emit(curr->expected);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* repl = emit(curr->replacement);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateStructCmpxchgFunc(ht, curr->index, curr->order),
      {r, expected, repl});
    if (curr->ref->type.isNonNullableRef() || state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  llvm::Value* emitStructWait(StructWait* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* wq = emit(curr->waitqueue);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* expected = emit(curr->expected);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* timeout = emit(curr->timeout);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef() || curr->waitqueue->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateStructWaitFunc(ht, curr->index),
      {r, wq, expected, timeout});
    if (state.options.trapsNeverHappen) {
      // Omit WillReturn: struct.wait can block indefinitely waiting for a
      // notification without trapping.
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
      markArgNonNullIfTNH(call, 1);
    }
    return call;
  }

  llvm::Value* emitWaitqueueNew(WaitqueueNew*) {
    return builder.CreateCall(state.getOrCreateWaitqueueNewFunc());
  }

  llvm::Value* emitWaitqueueNotify(WaitqueueNotify* curr) {
    llvm::Value* wq = emit(curr->waitqueue);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* count = emit(curr->count);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->waitqueue->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    auto* call = builder.CreateCall(state.getOrCreateWaitqueueNotifyFunc(),
                                    {wq, count});
    if (curr->waitqueue->type.isNonNullableRef() ||
        state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
    }
    markArgNonNullIfTNH(call, 0);
    return call;
  }

  llvm::Value* emitPublish(Publish* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateCall(state.getOrCreatePublishFunc(curr->type), {r});
  }

  llvm::Value* emitArrayRMW(ArrayRMW* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArrayRMWFunc(curr->op, ht, curr->order), {r, idx, val});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    return call;
  }

  llvm::Value* emitArrayCmpxchg(ArrayCmpxchg* curr) {
    llvm::Value* r = emit(curr->ref);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* idx = emit(curr->index);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* expected = emit(curr->expected);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* repl = emit(curr->replacement);
    if (isTerminated()) {
      return nullptr;
    }
    if (curr->ref->type.isBottomRef()) {
      emitTrap();
      return nullptr;
    }
    HeapType ht = curr->ref->type.getHeapType();
    auto* call = builder.CreateCall(
      state.getOrCreateArrayCmpxchgFunc(ht, curr->order),
      {r, idx, expected, repl});
    if (state.options.trapsNeverHappen) {
      call->addFnAttr(llvm::Attribute::WillReturn);
      call->addFnAttr(llvm::Attribute::NoUnwind);
      markArgNonNullIfTNH(call, 0);
    }
    return call;
  }

  llvm::Value* emitWideIntAddSub(WideIntAddSub* curr) {
    llvm::Value* ll = emit(curr->leftLow);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* lh = emit(curr->leftHigh);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* rl = emit(curr->rightLow);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* rh = emit(curr->rightHigh);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateCall(state.getOrCreateWideIntAddSubFunc(curr->op),
                              {ll, lh, rl, rh});
  }

  llvm::Value* emitWideIntMul(WideIntMul* curr) {
    llvm::Value* l = emit(curr->left);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* r = emit(curr->right);
    if (isTerminated()) {
      return nullptr;
    }
    return builder.CreateCall(state.getOrCreateWideIntMulFunc(curr->op), {l, r});
  }

  llvm::Value* emitBlock(Block* curr) {
    if (!curr->name.is()) {
      llvm::Value* lastVal = nullptr;
      for (auto* child : curr->list) {
        lastVal = emit(child);
        if (isTerminated()) {
          return nullptr;
        }
      }
      return curr->type.isConcrete() ? lastVal : nullptr;
    }

    auto* afterBB =
      llvm::BasicBlock::Create(state.ctx, curr->name.toString(), state.llvmFunc);
    SlotList slots = createSlots(curr->type);

    auto prevIt = labels.find(curr->name);
    bool hadPrev = prevIt != labels.end();
    LabelTarget prevTarget;
    if (hadPrev) {
      prevTarget = prevIt->second;
    }
    labels[curr->name] = LabelTarget{afterBB, slots, curr->type, false};

    llvm::Value* lastVal = nullptr;
    for (auto* child : curr->list) {
      lastVal = emit(child);
      if (isTerminated()) {
        break;
      }
    }

    if (!isTerminated()) {
      if (!slots.empty()) {
        storeSlots(builder, slots, lastVal);
      }
      builder.CreateBr(afterBB);
    }

    if (hadPrev) {
      labels[curr->name] = prevTarget;
    } else {
      labels.erase(curr->name);
    }

    if (afterBB->hasNPredecessors(0)) {
      afterBB->eraseFromParent();
      return nullptr;
    }

    afterBB->moveAfter(&state.llvmFunc->back());
    builder.SetInsertPoint(afterBB);
    return loadSlots(slots, curr->type);
  }

  llvm::Value* emitIf(If* curr) {
    llvm::Value* cond = emit(curr->condition);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* condBool = builder.CreateICmpNE(cond, builder.getInt32(0));

    auto* thenBB = llvm::BasicBlock::Create(state.ctx, "if.then", state.llvmFunc);
    auto* elseBB = curr->ifFalse
                     ? llvm::BasicBlock::Create(state.ctx, "if.else", state.llvmFunc)
                     : nullptr;
    auto* afterBB =
      llvm::BasicBlock::Create(state.ctx, "if.end", state.llvmFunc);

    SlotList slots = createSlots(curr->type);

    builder.CreateCondBr(condBool, thenBB, elseBB ? elseBB : afterBB);

    builder.SetInsertPoint(thenBB);
    llvm::Value* thenVal = emit(curr->ifTrue);
    if (!isTerminated()) {
      if (!slots.empty()) {
        storeSlots(builder, slots, thenVal);
      }
      builder.CreateBr(afterBB);
    }

    if (elseBB) {
      elseBB->moveAfter(&state.llvmFunc->back());
      builder.SetInsertPoint(elseBB);
      llvm::Value* elseVal = emit(curr->ifFalse);
      if (!isTerminated()) {
        if (!slots.empty()) {
          storeSlots(builder, slots, elseVal);
        }
        builder.CreateBr(afterBB);
      }
    }

    if (afterBB->hasNPredecessors(0)) {
      afterBB->eraseFromParent();
      return nullptr;
    }

    afterBB->moveAfter(&state.llvmFunc->back());
    builder.SetInsertPoint(afterBB);
    return loadSlots(slots, curr->type);
  }

  llvm::Value* emitLoop(Loop* curr) {
    auto* loopBB = llvm::BasicBlock::Create(
      state.ctx,
      curr->name.is() ? curr->name.toString() : "loop",
      state.llvmFunc);
    builder.CreateBr(loopBB);
    builder.SetInsertPoint(loopBB);

    bool hadPrev = false;
    LabelTarget prevTarget;
    if (curr->name.is()) {
      auto prevIt = labels.find(curr->name);
      hadPrev = prevIt != labels.end();
      if (hadPrev) {
        prevTarget = prevIt->second;
      }
      labels[curr->name] = LabelTarget{loopBB, {}, Type::none, true};
    }

    llvm::Value* val = emit(curr->body);

    if (curr->name.is()) {
      if (hadPrev) {
        labels[curr->name] = prevTarget;
      } else {
        labels.erase(curr->name);
      }
    }

    return isTerminated() ? nullptr : val;
  }

  llvm::Value* emitBreak(Break* curr) {
    llvm::Value* val = curr->value ? emit(curr->value) : nullptr;
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* cond = curr->condition ? emit(curr->condition) : nullptr;
    if (isTerminated()) {
      return nullptr;
    }

    auto target = labels.at(curr->name);

    if (!cond) {
      if (!target.valueSlots.empty() && val) {
        storeSlots(builder, target.valueSlots, val);
      }
      builder.CreateBr(target.destBB);
      return nullptr;
    }

    llvm::Value* condBool = builder.CreateICmpNE(cond, builder.getInt32(0));
    auto* fallthroughBB =
      llvm::BasicBlock::Create(state.ctx, "br.cont", state.llvmFunc);
    if (!target.valueSlots.empty() && val) {
      auto* takenBB =
        llvm::BasicBlock::Create(state.ctx, "br.taken", state.llvmFunc);
      builder.CreateCondBr(condBool, takenBB, fallthroughBB);
      builder.SetInsertPoint(takenBB);
      storeSlots(builder, target.valueSlots, val);
      builder.CreateBr(target.destBB);
    } else {
      builder.CreateCondBr(condBool, target.destBB, fallthroughBB);
    }
    fallthroughBB->moveAfter(&state.llvmFunc->back());
    builder.SetInsertPoint(fallthroughBB);
    return val;
  }

  llvm::Value* emitSwitch(Switch* curr) {
    llvm::Value* val = curr->value ? emit(curr->value) : nullptr;
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* cond = emit(curr->condition);
    if (isTerminated()) {
      return nullptr;
    }

    std::unordered_map<Name, llvm::BasicBlock*> targetBBs;
    auto getDest = [&](Name targetName) -> llvm::BasicBlock* {
      if (auto it = targetBBs.find(targetName); it != targetBBs.end()) {
        return it->second;
      }
      auto target = labels.at(targetName);
      llvm::BasicBlock* dest = target.destBB;
      if (!target.valueSlots.empty() && val) {
        auto* trampBB =
          llvm::BasicBlock::Create(state.ctx, "sw.tramp", state.llvmFunc);
        llvm::IRBuilder<> trampBuilder(trampBB);
        storeSlots(trampBuilder, target.valueSlots, val);
        trampBuilder.CreateBr(target.destBB);
        dest = trampBB;
      }
      targetBBs[targetName] = dest;
      return dest;
    };

    auto* sw = builder.CreateSwitch(
      cond, getDest(curr->default_), static_cast<unsigned>(curr->targets.size()));
    for (Index i = 0; i < curr->targets.size(); ++i) {
      sw->addCase(builder.getInt32(i), getDest(curr->targets[i]));
    }
    return nullptr;
  }

  llvm::Value* emitReturn(Return* curr) {
    llvm::Value* val = curr->value ? emit(curr->value) : nullptr;
    if (isTerminated()) {
      return nullptr;
    }
    if (state.region) {
      Type retTy = state.wasmFunc->getResults();
      std::vector<llvm::Value*> args;
      if (retTy.isTuple()) {
        assert(val);
        args.reserve(retTy.size());
        for (Index i = 0; i < retTy.size(); ++i) {
          args.push_back(builder.CreateExtractValue(val, i));
        }
      } else if (val) {
        args.push_back(val);
      }
      builder.CreateCall(state.getOrCreateRegionFuncReturnFunc(retTy), args);
      builder.CreateUnreachable();
      return nullptr;
    }
    if (val) {
      builder.CreateRet(val);
    } else {
      builder.CreateRetVoid();
    }
    return nullptr;
  }

  llvm::Value* emitLocalGet(LocalGet* curr) {
    if (state.region) {
      Index idx = curr->index;
      if (state.region->globalLocals.contains(idx)) {
        if (state.region->nonSpecGlobalLocals.contains(idx)) {
          return builder.CreateCall(state.getOrCreateRegionLocalGetFunc(idx));
        }
        Type lt = localWasmTypes[idx];
        auto* gv = state.getOrCreateRegionLocalGlobal(idx);
        auto* ld = builder.CreateLoad(state.toLLVMType(lt), gv);
        ld->setMetadata(llvm::LLVMContext::MD_tbaa,
                        state.tbaa.getRegionLocalTag(idx));
        if (lt.isNonNullableRef()) {
          ld->setMetadata(llvm::LLVMContext::MD_nonnull,
                          llvm::MDNode::get(state.ctx, {}));
        }
        return ld;
      }
      if (!state.region->privateLocals.contains(idx)) {
        return state.llvmFunc->getArg(state.region->localToArg.at(idx));
      }
    }
    return loadSlots(localAllocas[curr->index], localWasmTypes[curr->index]);
  }

  llvm::Value* emitLocalSet(LocalSet* curr) {
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    if (state.region && state.region->globalLocals.contains(curr->index)) {
      auto* gv = state.getOrCreateRegionLocalGlobal(curr->index);
      auto* st = builder.CreateStore(val, gv);
      st->setMetadata(llvm::LLVMContext::MD_tbaa,
                      state.tbaa.getRegionLocalTag(curr->index));
      return curr->isTee() ? val : nullptr;
    }
    storeSlots(builder, localAllocas[curr->index], val);
    return curr->isTee() ? val : nullptr;
  }

  llvm::Value* emitConst(Const* curr) {
    return state.makeLLVMConst(curr->value);
  }

  llvm::Value* emitSelect(Select* curr) {
    llvm::Value* t = emit(curr->ifTrue);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* f = emit(curr->ifFalse);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* c = emit(curr->condition);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* condBool = builder.CreateICmpNE(c, builder.getInt32(0));
    if (curr->type.isTuple()) {
      llvm::Value* agg = llvm::PoisonValue::get(state.toLLVMType(curr->type));
      for (unsigned i = 0; i < curr->type.size(); ++i) {
        llvm::Value* te = builder.CreateExtractValue(t, i);
        llvm::Value* fe = builder.CreateExtractValue(f, i);
        agg = builder.CreateInsertValue(
          agg, builder.CreateSelect(condBool, te, fe), i);
      }
      return agg;
    }
    return builder.CreateSelect(condBool, t, f);
  }

  void maybeApplyFastMath(llvm::Value* val) {
    if (state.options.fastMath) {
      if (auto* fpmo = llvm::dyn_cast<llvm::FPMathOperator>(val)) {
        if (auto* inst = llvm::dyn_cast<llvm::Instruction>(fpmo)) {
          inst->setFast(true);
        }
      }
    }
  }

  llvm::Value* emitUnary(Unary* curr) {
    llvm::Value* v = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    auto* i8Ty = builder.getInt8Ty();
    auto* i16Ty = builder.getInt16Ty();
    auto* i32Ty = builder.getInt32Ty();
    auto* i64Ty = builder.getInt64Ty();
    auto* f32Ty = builder.getFloatTy();
    auto* f64Ty = builder.getDoubleTy();

    switch (curr->op) {
      case ClzInt32:
      case ClzInt64:
        return builder.CreateIntrinsic(
          llvm::Intrinsic::ctlz, {v->getType()}, {v, builder.getFalse()});
      case CtzInt32:
      case CtzInt64:
        return builder.CreateIntrinsic(
          llvm::Intrinsic::cttz, {v->getType()}, {v, builder.getFalse()});
      case PopcntInt32:
      case PopcntInt64:
        return builder.CreateIntrinsic(llvm::Intrinsic::ctpop, {v->getType()}, {v});
      case EqZInt32:
        return builder.CreateZExt(
          builder.CreateICmpEQ(v, builder.getInt32(0)), i32Ty);
      case EqZInt64:
        return builder.CreateZExt(
          builder.CreateICmpEQ(v, builder.getInt64(0)), i32Ty);
      case ExtendSInt32:
        return builder.CreateSExt(v, i64Ty);
      case ExtendUInt32:
        return builder.CreateZExt(v, i64Ty);
      case WrapInt64:
        return builder.CreateTrunc(v, i32Ty);
      case ExtendS8Int32:
        return builder.CreateSExt(builder.CreateTrunc(v, i8Ty), i32Ty);
      case ExtendS16Int32:
        return builder.CreateSExt(builder.CreateTrunc(v, i16Ty), i32Ty);
      case ExtendS8Int64:
        return builder.CreateSExt(builder.CreateTrunc(v, i8Ty), i64Ty);
      case ExtendS16Int64:
        return builder.CreateSExt(builder.CreateTrunc(v, i16Ty), i64Ty);
      case ExtendS32Int64:
        return builder.CreateSExt(builder.CreateTrunc(v, i32Ty), i64Ty);
      case NegFloat32:
      case NegFloat64:
        return builder.CreateFNeg(v);
      case AbsFloat32:
      case AbsFloat64:
        return builder.CreateIntrinsic(llvm::Intrinsic::fabs, {v->getType()}, {v});
      case CeilFloat32:
      case CeilFloat64:
        return builder.CreateIntrinsic(llvm::Intrinsic::ceil, {v->getType()}, {v});
      case FloorFloat32:
      case FloorFloat64:
        return builder.CreateIntrinsic(llvm::Intrinsic::floor, {v->getType()}, {v});
      case TruncFloat32:
      case TruncFloat64:
        return builder.CreateIntrinsic(llvm::Intrinsic::trunc, {v->getType()}, {v});
      case NearestFloat32:
      case NearestFloat64:
        return builder.CreateIntrinsic(
          llvm::Intrinsic::roundeven, {v->getType()}, {v});
      case SqrtFloat32:
      case SqrtFloat64: {
        auto* res =
          builder.CreateIntrinsic(llvm::Intrinsic::sqrt, {v->getType()}, {v});
        maybeApplyFastMath(res);
        return res;
      }
      case PromoteFloat32:
        return builder.CreateFPExt(v, f64Ty);
      case DemoteFloat64:
        return builder.CreateFPTrunc(v, f32Ty);
      case ConvertSInt32ToFloat32:
      case ConvertSInt64ToFloat32:
        return builder.CreateSIToFP(v, f32Ty);
      case ConvertUInt32ToFloat32:
      case ConvertUInt64ToFloat32:
        return builder.CreateUIToFP(v, f32Ty);
      case ConvertSInt32ToFloat64:
      case ConvertSInt64ToFloat64:
        return builder.CreateSIToFP(v, f64Ty);
      case ConvertUInt32ToFloat64:
      case ConvertUInt64ToFloat64:
        return builder.CreateUIToFP(v, f64Ty);
      case ReinterpretFloat32:
        return builder.CreateBitCast(v, i32Ty);
      case ReinterpretFloat64:
        return builder.CreateBitCast(v, i64Ty);
      case ReinterpretInt32:
        return builder.CreateBitCast(v, f32Ty);
      case ReinterpretInt64:
        return builder.CreateBitCast(v, f64Ty);
      case TruncSatSFloat32ToInt32:
      case TruncSatSFloat64ToInt32:
        return builder.CreateIntrinsic(
          llvm::Intrinsic::fptosi_sat, {i32Ty, v->getType()}, {v});
      case TruncSatUFloat32ToInt32:
      case TruncSatUFloat64ToInt32:
        return builder.CreateIntrinsic(
          llvm::Intrinsic::fptoui_sat, {i32Ty, v->getType()}, {v});
      case TruncSatSFloat32ToInt64:
      case TruncSatSFloat64ToInt64:
        return builder.CreateIntrinsic(
          llvm::Intrinsic::fptosi_sat, {i64Ty, v->getType()}, {v});
      case TruncSatUFloat32ToInt64:
      case TruncSatUFloat64ToInt64:
        return builder.CreateIntrinsic(
          llvm::Intrinsic::fptoui_sat, {i64Ty, v->getType()}, {v});
      case TruncSFloat32ToInt32:
      case TruncSFloat64ToInt32:
        if (state.options.trapsNeverHappen &&
            state.wasmModule->features.hasTruncSat()) {
          return builder.CreateIntrinsic(
            llvm::Intrinsic::fptosi_sat, {i32Ty, v->getType()}, {v});
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      case TruncUFloat32ToInt32:
      case TruncUFloat64ToInt32:
        if (state.options.trapsNeverHappen &&
            state.wasmModule->features.hasTruncSat()) {
          return builder.CreateIntrinsic(
            llvm::Intrinsic::fptoui_sat, {i32Ty, v->getType()}, {v});
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      case TruncSFloat32ToInt64:
      case TruncSFloat64ToInt64:
        if (state.options.trapsNeverHappen &&
            state.wasmModule->features.hasTruncSat()) {
          return builder.CreateIntrinsic(
            llvm::Intrinsic::fptosi_sat, {i64Ty, v->getType()}, {v});
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      case TruncUFloat32ToInt64:
      case TruncUFloat64ToInt64:
        if (state.options.trapsNeverHappen &&
            state.wasmModule->features.hasTruncSat()) {
          return builder.CreateIntrinsic(
            llvm::Intrinsic::fptoui_sat, {i64Ty, v->getType()}, {v});
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      // Native SIMD unary ops.
      case NotVec128:
        return builder.CreateXor(v, llvm::Constant::getAllOnesValue(v->getType()));
      case SplatVecI8x16:
        return toV128(builder.CreateVectorSplat(16, builder.CreateTrunc(v, i8Ty)));
      case SplatVecI16x8:
        return toV128(builder.CreateVectorSplat(8, builder.CreateTrunc(v, i16Ty)));
      case SplatVecI32x4:
        return toV128(builder.CreateVectorSplat(4, v));
      case SplatVecI64x2:
        return toV128(builder.CreateVectorSplat(2, v));
      case SplatVecF32x4:
        return toV128(builder.CreateVectorSplat(4, v));
      case SplatVecF64x2:
        return toV128(builder.CreateVectorSplat(2, v));
      case NegVecI8x16: {
        auto* vt = vecTy(i8Ty, 16);
        return toV128(builder.CreateSub(llvm::Constant::getNullValue(vt),
                                        builder.CreateBitCast(v, vt)));
      }
      case NegVecI16x8: {
        auto* vt = vecTy(i16Ty, 8);
        return toV128(builder.CreateSub(llvm::Constant::getNullValue(vt),
                                        builder.CreateBitCast(v, vt)));
      }
      case NegVecI32x4: {
        auto* vt = vecTy(i32Ty, 4);
        return toV128(builder.CreateSub(llvm::Constant::getNullValue(vt),
                                        builder.CreateBitCast(v, vt)));
      }
      case NegVecI64x2: {
        auto* vt = vecTy(i64Ty, 2);
        return toV128(builder.CreateSub(llvm::Constant::getNullValue(vt),
                                        builder.CreateBitCast(v, vt)));
      }
      case NegVecF32x4:
        return toV128(builder.CreateFNeg(asVec(v, f32Ty, 4)));
      case NegVecF64x2:
        return toV128(builder.CreateFNeg(asVec(v, f64Ty, 2)));
      case AbsVecF32x4: {
        auto* vt = vecTy(f32Ty, 4);
        return toV128(builder.CreateIntrinsic(
          llvm::Intrinsic::fabs, {vt}, {builder.CreateBitCast(v, vt)}));
      }
      case AbsVecF64x2: {
        auto* vt = vecTy(f64Ty, 2);
        return toV128(builder.CreateIntrinsic(
          llvm::Intrinsic::fabs, {vt}, {builder.CreateBitCast(v, vt)}));
      }
      case SqrtVecF32x4: {
        auto* vt = vecTy(f32Ty, 4);
        auto* res = builder.CreateIntrinsic(
          llvm::Intrinsic::sqrt, {vt}, {builder.CreateBitCast(v, vt)});
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case SqrtVecF64x2: {
        auto* vt = vecTy(f64Ty, 2);
        auto* res = builder.CreateIntrinsic(
          llvm::Intrinsic::sqrt, {vt}, {builder.CreateBitCast(v, vt)});
        maybeApplyFastMath(res);
        return toV128(res);
      }
      default:
        return builder.CreateCall(
          state.getOrCreateSIMDUnaryFunc(curr->op, curr->value->type, curr->type),
          {v});
    }
  }

  llvm::Value* emitBinary(Binary* curr) {
    llvm::Value* l = emit(curr->left);
    if (isTerminated()) {
      return nullptr;
    }
    llvm::Value* r = emit(curr->right);
    if (isTerminated()) {
      return nullptr;
    }
    auto* ty = l->getType();
    auto* i32Ty = builder.getInt32Ty();

    auto emitIntShiftMask = [&](llvm::Value* amt) {
      unsigned bits = ty->getIntegerBitWidth();
      return builder.CreateAnd(amt, llvm::ConstantInt::get(ty, bits - 1));
    };

    auto emitCmp = [&](llvm::CmpInst::Predicate pred) {
      return builder.CreateZExt(builder.CreateICmp(pred, l, r), i32Ty);
    };

    auto emitFCmp = [&](llvm::CmpInst::Predicate pred) {
      llvm::Value* cmp = builder.CreateFCmp(pred, l, r);
      maybeApplyFastMath(cmp);
      return builder.CreateZExt(cmp, i32Ty);
    };

    switch (curr->op) {
      case AddInt32:
      case AddInt64:
        return builder.CreateAdd(l, r);
      case SubInt32:
      case SubInt64:
        return builder.CreateSub(l, r);
      case MulInt32:
      case MulInt64:
        return builder.CreateMul(l, r);
      case AndInt32:
      case AndInt64:
        return builder.CreateAnd(l, r);
      case OrInt32:
      case OrInt64:
        return builder.CreateOr(l, r);
      case XorInt32:
      case XorInt64:
        return builder.CreateXor(l, r);
      case ShlInt32:
      case ShlInt64:
        return builder.CreateShl(l, emitIntShiftMask(r));
      case ShrSInt32:
      case ShrSInt64:
        return builder.CreateAShr(l, emitIntShiftMask(r));
      case ShrUInt32:
      case ShrUInt64:
        return builder.CreateLShr(l, emitIntShiftMask(r));
      case RotLInt32:
      case RotLInt64:
        return builder.CreateIntrinsic(llvm::Intrinsic::fshl, {ty}, {l, l, r});
      case RotRInt32:
      case RotRInt64:
        return builder.CreateIntrinsic(llvm::Intrinsic::fshr, {ty}, {l, l, r});
      case DivUInt32:
      case DivUInt64:
        if (!state.options.trapsNeverHappen) {
          emitTrapIf(builder.CreateICmpEQ(r, llvm::ConstantInt::get(ty, 0)));
        }
        return builder.CreateUDiv(l, r);
      case RemUInt32:
      case RemUInt64:
        if (!state.options.trapsNeverHappen) {
          emitTrapIf(builder.CreateICmpEQ(r, llvm::ConstantInt::get(ty, 0)));
        }
        return builder.CreateURem(l, r);
      case DivSInt32:
      case DivSInt64:
        if (!state.options.trapsNeverHappen) {
          auto* zero = llvm::ConstantInt::get(ty, 0);
          auto* negOne = llvm::ConstantInt::getSigned(ty, -1);
          auto* intMin = llvm::ConstantInt::get(
            state.ctx, llvm::APInt::getSignedMinValue(ty->getIntegerBitWidth()));
          auto* isZero = builder.CreateICmpEQ(r, zero);
          auto* isOverflow = builder.CreateAnd(builder.CreateICmpEQ(l, intMin),
                                               builder.CreateICmpEQ(r, negOne));
          emitTrapIf(builder.CreateOr(isZero, isOverflow));
        }
        return builder.CreateSDiv(l, r);
      case RemSInt32:
      case RemSInt64: {
        auto* zero = llvm::ConstantInt::get(ty, 0);
        auto* one = llvm::ConstantInt::get(ty, 1);
        auto* negOne = llvm::ConstantInt::getSigned(ty, -1);
        if (!state.options.trapsNeverHappen) {
          emitTrapIf(builder.CreateICmpEQ(r, zero));
        }
        auto* safeR =
          builder.CreateSelect(builder.CreateICmpEQ(r, negOne), one, r);
        return builder.CreateSRem(l, safeR);
      }
      case EqInt32:
      case EqInt64:
        return emitCmp(llvm::ICmpInst::ICMP_EQ);
      case NeInt32:
      case NeInt64:
        return emitCmp(llvm::ICmpInst::ICMP_NE);
      case LtSInt32:
      case LtSInt64:
        return emitCmp(llvm::ICmpInst::ICMP_SLT);
      case LtUInt32:
      case LtUInt64:
        return emitCmp(llvm::ICmpInst::ICMP_ULT);
      case LeSInt32:
      case LeSInt64:
        return emitCmp(llvm::ICmpInst::ICMP_SLE);
      case LeUInt32:
      case LeUInt64:
        return emitCmp(llvm::ICmpInst::ICMP_ULE);
      case GtSInt32:
      case GtSInt64:
        return emitCmp(llvm::ICmpInst::ICMP_SGT);
      case GtUInt32:
      case GtUInt64:
        return emitCmp(llvm::ICmpInst::ICMP_UGT);
      case GeSInt32:
      case GeSInt64:
        return emitCmp(llvm::ICmpInst::ICMP_SGE);
      case GeUInt32:
      case GeUInt64:
        return emitCmp(llvm::ICmpInst::ICMP_UGE);
      case AddFloat32:
      case AddFloat64: {
        auto* res = builder.CreateFAdd(l, r);
        maybeApplyFastMath(res);
        return res;
      }
      case SubFloat32:
      case SubFloat64: {
        auto* res = builder.CreateFSub(l, r);
        maybeApplyFastMath(res);
        return res;
      }
      case MulFloat32:
      case MulFloat64: {
        auto* res = builder.CreateFMul(l, r);
        maybeApplyFastMath(res);
        return res;
      }
      case DivFloat32:
      case DivFloat64: {
        auto* res = builder.CreateFDiv(l, r);
        maybeApplyFastMath(res);
        return res;
      }
      case CopySignFloat32:
      case CopySignFloat64:
        return builder.CreateIntrinsic(llvm::Intrinsic::copysign, {ty}, {l, r});
      case MinFloat32:
      case MinFloat64: {
        auto* res =
          builder.CreateIntrinsic(llvm::Intrinsic::minimum, {ty}, {l, r});
        maybeApplyFastMath(res);
        return res;
      }
      case MaxFloat32:
      case MaxFloat64: {
        auto* res =
          builder.CreateIntrinsic(llvm::Intrinsic::maximum, {ty}, {l, r});
        maybeApplyFastMath(res);
        return res;
      }
      case EqFloat32:
      case EqFloat64:
        return emitFCmp(llvm::FCmpInst::FCMP_OEQ);
      case NeFloat32:
      case NeFloat64:
        return emitFCmp(llvm::FCmpInst::FCMP_UNE);
      case LtFloat32:
      case LtFloat64:
        return emitFCmp(llvm::FCmpInst::FCMP_OLT);
      case LeFloat32:
      case LeFloat64:
        return emitFCmp(llvm::FCmpInst::FCMP_OLE);
      case GtFloat32:
      case GtFloat64:
        return emitFCmp(llvm::FCmpInst::FCMP_OGT);
      case GeFloat32:
      case GeFloat64:
        return emitFCmp(llvm::FCmpInst::FCMP_OGE);
      // Native SIMD binary ops.
      case AndVec128:
        return builder.CreateAnd(l, r);
      case OrVec128:
        return builder.CreateOr(l, r);
      case XorVec128:
        return builder.CreateXor(l, r);
      case AndNotVec128:
        return builder.CreateAnd(
          l, builder.CreateXor(r, llvm::Constant::getAllOnesValue(r->getType())));
      case AddVecI8x16:
        return builder.CreateAdd(l, r);
      case SubVecI8x16:
        return builder.CreateSub(l, r);
      case AddVecI16x8:
        return toV128(builder.CreateAdd(asVec(l, builder.getInt16Ty(), 8),
                                        asVec(r, builder.getInt16Ty(), 8)));
      case SubVecI16x8:
        return toV128(builder.CreateSub(asVec(l, builder.getInt16Ty(), 8),
                                        asVec(r, builder.getInt16Ty(), 8)));
      case MulVecI16x8:
        return toV128(builder.CreateMul(asVec(l, builder.getInt16Ty(), 8),
                                        asVec(r, builder.getInt16Ty(), 8)));
      case AddVecI32x4:
        return toV128(builder.CreateAdd(asVec(l, builder.getInt32Ty(), 4),
                                        asVec(r, builder.getInt32Ty(), 4)));
      case SubVecI32x4:
        return toV128(builder.CreateSub(asVec(l, builder.getInt32Ty(), 4),
                                        asVec(r, builder.getInt32Ty(), 4)));
      case MulVecI32x4:
        return toV128(builder.CreateMul(asVec(l, builder.getInt32Ty(), 4),
                                        asVec(r, builder.getInt32Ty(), 4)));
      case AddVecI64x2:
        return toV128(builder.CreateAdd(asVec(l, builder.getInt64Ty(), 2),
                                        asVec(r, builder.getInt64Ty(), 2)));
      case SubVecI64x2:
        return toV128(builder.CreateSub(asVec(l, builder.getInt64Ty(), 2),
                                        asVec(r, builder.getInt64Ty(), 2)));
      case MulVecI64x2:
        return toV128(builder.CreateMul(asVec(l, builder.getInt64Ty(), 2),
                                        asVec(r, builder.getInt64Ty(), 2)));
      case AddVecF32x4: {
        auto* res = builder.CreateFAdd(asVec(l, builder.getFloatTy(), 4),
                                       asVec(r, builder.getFloatTy(), 4));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case SubVecF32x4: {
        auto* res = builder.CreateFSub(asVec(l, builder.getFloatTy(), 4),
                                       asVec(r, builder.getFloatTy(), 4));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case MulVecF32x4: {
        auto* res = builder.CreateFMul(asVec(l, builder.getFloatTy(), 4),
                                       asVec(r, builder.getFloatTy(), 4));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case DivVecF32x4: {
        auto* res = builder.CreateFDiv(asVec(l, builder.getFloatTy(), 4),
                                       asVec(r, builder.getFloatTy(), 4));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case AddVecF64x2: {
        auto* res = builder.CreateFAdd(asVec(l, builder.getDoubleTy(), 2),
                                       asVec(r, builder.getDoubleTy(), 2));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case SubVecF64x2: {
        auto* res = builder.CreateFSub(asVec(l, builder.getDoubleTy(), 2),
                                       asVec(r, builder.getDoubleTy(), 2));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case MulVecF64x2: {
        auto* res = builder.CreateFMul(asVec(l, builder.getDoubleTy(), 2),
                                       asVec(r, builder.getDoubleTy(), 2));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      case DivVecF64x2: {
        auto* res = builder.CreateFDiv(asVec(l, builder.getDoubleTy(), 2),
                                       asVec(r, builder.getDoubleTy(), 2));
        maybeApplyFastMath(res);
        return toV128(res);
      }
      default:
        return builder.CreateCall(
          state.getOrCreateSIMDBinaryFunc(
            curr->op, curr->left->type, curr->right->type, curr->type),
          {l, r});
    }
  }

  void run() {
    state.llvmMod.setTargetTriple(llvm::Triple("wasm32-unknown-unknown"));
    state.llvmMod.setDataLayout(state.buildDataLayout());

    auto* func = state.wasmFunc;
    auto* reg = state.region;
    Type retWasmTy = reg
                       ? (reg->resultType.isConcrete() ? reg->resultType
                                                       : Type::none)
                       : func->getResults();
    llvm::Type* retTy = state.toLLVMType(retWasmTy);

    std::vector<llvm::Type*> paramTys;
    if (reg) {
      paramTys.reserve(reg->argToLocal.size());
      for (Index locIdx : reg->argToLocal) {
        paramTys.push_back(state.toLLVMType(func->getLocalType(locIdx)));
      }
    } else {
      paramTys.reserve(func->getNumParams());
      for (Index i = 0; i < func->getNumParams(); ++i) {
        paramTys.push_back(state.toLLVMType(func->getLocalType(i)));
      }
    }

    std::string fnName =
      reg ? (func->name.toString() + "." + reg->labelPrefix)
          : func->name.toString();
    auto* fnTy = llvm::FunctionType::get(retTy, paramTys, false);
    state.llvmFunc = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, fnName, &state.llvmMod);
    // Do NOT add mustprogress: Wasm infinite loops are well-defined.
    state.llvmFunc->addFnAttr("no-builtins");
    state.llvmFunc->addFnAttr("instcombine-no-verify-fixpoint");
    if (!state.options.lowMemoryUnused) {
      state.llvmFunc->addFnAttr(llvm::Attribute::NullPointerIsValid);
    }
    if (retWasmTy.isNonNullableRef()) {
      state.llvmFunc->addRetAttr(llvm::Attribute::NonNull);
    }
    if (!retTy->isVoidTy()) {
      state.llvmFunc->addRetAttr(llvm::Attribute::NoUndef);
    }
    for (unsigned i = 0; i < paramTys.size(); ++i) {
      Index locIdx = reg ? reg->argToLocal[i] : i;
      state.llvmFunc->addParamAttr(i, llvm::Attribute::NoUndef);
      if (func->getLocalType(locIdx).isNonNullableRef()) {
        state.llvmFunc->addParamAttr(i, llvm::Attribute::NonNull);
      }
    }

    entryBB = llvm::BasicBlock::Create(state.ctx, "entry", state.llvmFunc);
    builder.SetInsertPoint(entryBB);

    Index numLocals = func->getNumLocals();
    localAllocas.resize(numLocals);
    localWasmTypes.resize(numLocals);
    for (Index i = 0; i < numLocals; ++i) {
      localWasmTypes[i] = func->getLocalType(i);
    }

    auto createLocalSlots = [&](Index i) {
      Type lt = localWasmTypes[i];
      if (lt.isTuple()) {
        for (Index j = 0; j < lt.size(); ++j) {
          localAllocas[i].push_back(builder.CreateAlloca(
            state.toLLVMType(lt[j]),
            nullptr,
            "loc" + std::to_string(i) + "." + std::to_string(j)));
        }
      } else {
        localAllocas[i].push_back(builder.CreateAlloca(
          state.toLLVMType(lt), nullptr, "loc" + std::to_string(i)));
      }
    };
    auto initDefaultLocal = [&](Index i) {
      Type lt = localWasmTypes[i];
      if (lt.isTuple()) {
        for (Index j = 0; j < lt.size(); ++j) {
          if (lt[j].isDefaultable()) {
            builder.CreateStore(
              llvm::Constant::getNullValue(state.toLLVMType(lt[j])),
              localAllocas[i][j]);
          }
        }
      } else if (lt.isDefaultable()) {
        builder.CreateStore(llvm::Constant::getNullValue(state.toLLVMType(lt)),
                            localAllocas[i][0]);
      }
    };

    if (reg) {
      for (Index i : reg->privateLocals) {
        createLocalSlots(i);
      }
      for (Index i : reg->privateLocals) {
        if (auto it = reg->localToArg.find(i); it != reg->localToArg.end()) {
          storeSlots(builder, localAllocas[i], state.llvmFunc->getArg(it->second));
        } else {
          initDefaultLocal(i);
        }
      }
    } else {
      for (Index i = 0; i < numLocals; ++i) {
        createLocalSlots(i);
      }
      for (Index i = 0; i < numLocals; ++i) {
        if (func->isParam(i)) {
          storeSlots(builder, localAllocas[i], state.llvmFunc->getArg(i));
        } else {
          initDefaultLocal(i);
        }
      }
    }

    struct OuterExit {
      Name name;
      llvm::BasicBlock* exitBB;
      SlotList slots;
      Type branchType;
    };
    std::vector<OuterExit> outerExits;
    if (reg) {
      outerExits.reserve(reg->outerLabels.size());
      for (const auto& ol : reg->outerLabels) {
        auto* exitBB = llvm::BasicBlock::Create(
          state.ctx, "outer." + ol.name.toString(), state.llvmFunc);
        SlotList slots = createSlots(ol.branchType);
        labels[ol.name] = LabelTarget{exitBB, slots, ol.branchType, false};
        outerExits.push_back(OuterExit{ol.name, exitBB, slots, ol.branchType});
      }
    }

    llvm::Value* bodyVal = emit(reg ? reg->root : func->body);
    if (!isTerminated()) {
      if (reg && reg->resultType == Type::unreachable) {
        emitTrap();
      } else if (retWasmTy == Type::none) {
        builder.CreateRetVoid();
      } else {
        assert(bodyVal);
        builder.CreateRet(bodyVal);
      }
    }

    for (const auto& oe : outerExits) {
      if (oe.exitBB->hasNPredecessors(0)) {
        oe.exitBB->eraseFromParent();
        continue;
      }
      oe.exitBB->moveAfter(&state.llvmFunc->back());
      builder.SetInsertPoint(oe.exitBB);
      std::vector<llvm::Value*> args;
      if (oe.branchType.isTuple()) {
        args.reserve(oe.branchType.size());
        for (Index j = 0; j < oe.branchType.size(); ++j) {
          args.push_back(builder.CreateLoad(
            state.toLLVMType(oe.branchType[j]), oe.slots[j]));
        }
      } else if (oe.branchType.isConcrete()) {
        args.push_back(
          builder.CreateLoad(state.toLLVMType(oe.branchType), oe.slots[0]));
      }
      builder.CreateCall(state.getOrCreateRegionBrFunc(oe.name, oe.branchType),
                         args);
      builder.CreateUnreachable();
    }

#ifndef NDEBUG
    if (llvm::verifyFunction(*state.llvmFunc, &llvm::errs())) {
      state.llvmFunc->print(llvm::errs());
      WASM_UNREACHABLE("BinaryenToLLVM produced invalid LLVM IR");
    }
#endif
  }
};

} // namespace

bool canLowerExpression(const LLVMState& state, Expression* expr) {
  if (!expr) {
    return false;
  }
  SupportScanner scanner(state);
  scanner.walk(expr);
  return scanner.supported;
}

bool lowerBinaryenToLLVM(LLVMState& state) {
  if (state.region) {
    if (!canLowerExpression(state, state.region->root)) {
      return false;
    }
    Lowerer lowerer(state);
    lowerer.run();
    return true;
  }
  if (!canLowerFunction(state)) {
    return false;
  }
  Lowerer lowerer(state);
  lowerer.run();
  return true;
}

} // namespace wasm::LLVMBridge
