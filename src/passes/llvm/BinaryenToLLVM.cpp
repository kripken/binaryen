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

bool isPhase2Type(Type t) {
  return t == Type::none || t == Type::unreachable || t == Type::i32 ||
         t == Type::i64 || t == Type::f32 || t == Type::f64;
}

bool isPhase2UnaryOp(UnaryOp op) {
  switch (op) {
    case ClzInt32:
    case ClzInt64:
    case CtzInt32:
    case CtzInt64:
    case PopcntInt32:
    case PopcntInt64:
    case NegFloat32:
    case NegFloat64:
    case AbsFloat32:
    case AbsFloat64:
    case CeilFloat32:
    case CeilFloat64:
    case FloorFloat32:
    case FloorFloat64:
    case TruncFloat32:
    case TruncFloat64:
    case NearestFloat32:
    case NearestFloat64:
    case SqrtFloat32:
    case SqrtFloat64:
    case EqZInt32:
    case EqZInt64:
    case ExtendSInt32:
    case ExtendUInt32:
    case WrapInt64:
    case TruncSFloat32ToInt32:
    case TruncSFloat32ToInt64:
    case TruncUFloat32ToInt32:
    case TruncUFloat32ToInt64:
    case TruncSFloat64ToInt32:
    case TruncSFloat64ToInt64:
    case TruncUFloat64ToInt32:
    case TruncUFloat64ToInt64:
    case ReinterpretFloat32:
    case ReinterpretFloat64:
    case ConvertSInt32ToFloat32:
    case ConvertSInt32ToFloat64:
    case ConvertUInt32ToFloat32:
    case ConvertUInt32ToFloat64:
    case ConvertSInt64ToFloat32:
    case ConvertSInt64ToFloat64:
    case ConvertUInt64ToFloat32:
    case ConvertUInt64ToFloat64:
    case PromoteFloat32:
    case DemoteFloat64:
    case ReinterpretInt32:
    case ReinterpretInt64:
    case ExtendS8Int32:
    case ExtendS16Int32:
    case ExtendS8Int64:
    case ExtendS16Int64:
    case ExtendS32Int64:
    case TruncSatSFloat32ToInt32:
    case TruncSatUFloat32ToInt32:
    case TruncSatSFloat64ToInt32:
    case TruncSatUFloat64ToInt32:
    case TruncSatSFloat32ToInt64:
    case TruncSatUFloat32ToInt64:
    case TruncSatSFloat64ToInt64:
    case TruncSatUFloat64ToInt64:
      return true;
    default:
      return false;
  }
}

bool isPhase2BinaryOp(BinaryOp op) {
  switch (op) {
    case AddInt32:
    case SubInt32:
    case MulInt32:
    case DivSInt32:
    case DivUInt32:
    case RemSInt32:
    case RemUInt32:
    case AndInt32:
    case OrInt32:
    case XorInt32:
    case ShlInt32:
    case ShrSInt32:
    case ShrUInt32:
    case RotLInt32:
    case RotRInt32:
    case EqInt32:
    case NeInt32:
    case LtSInt32:
    case LtUInt32:
    case LeSInt32:
    case LeUInt32:
    case GtSInt32:
    case GtUInt32:
    case GeSInt32:
    case GeUInt32:
    case AddInt64:
    case SubInt64:
    case MulInt64:
    case DivSInt64:
    case DivUInt64:
    case RemSInt64:
    case RemUInt64:
    case AndInt64:
    case OrInt64:
    case XorInt64:
    case ShlInt64:
    case ShrSInt64:
    case ShrUInt64:
    case RotLInt64:
    case RotRInt64:
    case EqInt64:
    case NeInt64:
    case LtSInt64:
    case LtUInt64:
    case LeSInt64:
    case LeUInt64:
    case GtSInt64:
    case GtUInt64:
    case GeSInt64:
    case GeUInt64:
    case AddFloat32:
    case SubFloat32:
    case MulFloat32:
    case DivFloat32:
    case CopySignFloat32:
    case MinFloat32:
    case MaxFloat32:
    case EqFloat32:
    case NeFloat32:
    case LtFloat32:
    case LeFloat32:
    case GtFloat32:
    case GeFloat32:
    case AddFloat64:
    case SubFloat64:
    case MulFloat64:
    case DivFloat64:
    case CopySignFloat64:
    case MinFloat64:
    case MaxFloat64:
    case EqFloat64:
    case NeFloat64:
    case LtFloat64:
    case LeFloat64:
    case GtFloat64:
    case GeFloat64:
      return true;
    default:
      return false;
  }
}

struct SupportScanner
  : public PostWalker<SupportScanner, UnifiedExpressionVisitor<SupportScanner>> {
  const LLVMState& state;
  bool supported = true;

  explicit SupportScanner(const LLVMState& state) : state(state) {}

  bool checkMemorySupported(Name memName, bool requireUnshared = false) {
    auto it = state.memoryIndices.find(memName);
    if (it == state.memoryIndices.end() || it->second >= kMaxLinearMemories) {
      return false;
    }
    if (requireUnshared && state.memories[it->second]->shared) {
      return false;
    }
    return true;
  }

  bool checkSigSupported(Signature sig) {
    if (!isPhase2Type(sig.results)) {
      return false;
    }
    for (Type p : sig.params) {
      if (!isPhase2Type(p)) {
        return false;
      }
    }
    return true;
  }

  void visitExpression(Expression* curr) {
    if (!supported) {
      return;
    }
    if (!isPhase2Type(curr->type)) {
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
      case Expression::SelectId:
      case Expression::DropId:
      case Expression::ReturnId:
      case Expression::UnreachableId:
      case Expression::DataDropId:
        return;
      case Expression::UnaryId:
        if (!isPhase2UnaryOp(curr->cast<Unary>()->op)) {
          supported = false;
        }
        return;
      case Expression::BinaryId:
        if (!isPhase2BinaryOp(curr->cast<Binary>()->op)) {
          supported = false;
        }
        return;
      case Expression::GlobalGetId: {
        auto* g = state.wasmModule->getGlobal(curr->cast<GlobalGet>()->name);
        if (!isPhase2Type(g->type)) {
          supported = false;
        }
        return;
      }
      case Expression::GlobalSetId: {
        auto* g = state.wasmModule->getGlobal(curr->cast<GlobalSet>()->name);
        if (!isPhase2Type(g->type)) {
          supported = false;
        }
        return;
      }
      case Expression::LoadId: {
        auto* ld = curr->cast<Load>();
        if (ld->isAtomic() ||
            !checkMemorySupported(ld->memory, /*requireUnshared=*/true) ||
            (ld->bytes != 1 && ld->bytes != 2 && ld->bytes != 4 &&
             ld->bytes != 8)) {
          supported = false;
        }
        return;
      }
      case Expression::StoreId: {
        auto* st = curr->cast<Store>();
        if (st->isAtomic() ||
            !checkMemorySupported(st->memory, /*requireUnshared=*/true) ||
            !isPhase2Type(st->valueType) ||
            (st->bytes != 1 && st->bytes != 2 && st->bytes != 4 &&
             st->bytes != 8)) {
          supported = false;
        }
        return;
      }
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
        if (!checkMemorySupported(mc->destMemory, /*requireUnshared=*/true) ||
            !checkMemorySupported(mc->sourceMemory, /*requireUnshared=*/true)) {
          supported = false;
        }
        return;
      }
      case Expression::MemoryFillId:
        if (!checkMemorySupported(curr->cast<MemoryFill>()->memory,
                                  /*requireUnshared=*/true)) {
          supported = false;
        }
        return;
      case Expression::MemoryInitId:
        if (!checkMemorySupported(curr->cast<MemoryInit>()->memory,
                                  /*requireUnshared=*/true)) {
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
      default:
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
  if (!isPhase2Type(func->getResults())) {
    return false;
  }
  for (Index i = 0; i < func->getNumLocals(); ++i) {
    if (!isPhase2Type(func->getLocalType(i))) {
      return false;
    }
  }
  SupportScanner scanner(state);
  scanner.walk(func->body);
  return scanner.supported;
}

struct Lowerer {
  LLVMState& state;
  llvm::IRBuilder<> builder;
  llvm::BasicBlock* entryBB = nullptr;
  std::vector<llvm::AllocaInst*> localAllocas;
  std::vector<llvm::Type*> localTypes;

  struct LabelTarget {
    llvm::BasicBlock* destBB = nullptr;
    llvm::AllocaInst* valueSlot = nullptr;
    llvm::Type* valueType = nullptr;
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
      return offset + uint64_t(bytes) > 0x100000000ULL;
    }
    return offset > std::numeric_limits<uint64_t>::max() - (bytes - 1);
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
        WASM_UNREACHABLE("unexpected expression in Phase 2 lowerer");
    }
  }

  llvm::Value* emitGlobalGet(GlobalGet* curr) {
    auto* gv = state.getOrCreateGlobalVar(curr->name);
    auto* ld = builder.CreateLoad(state.toLLVMType(curr->type), gv);
    ld->setMetadata(llvm::LLVMContext::MD_tbaa,
                    state.tbaa.getGlobalTag(curr->name));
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
    if (curr->type == Type::f32) {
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
    if (state.options.trapsNeverHappen) {
      unsigned dstIdx = state.memoryIndices.at(curr->destMemory);
      unsigned srcIdx = state.memoryIndices.at(curr->sourceMemory);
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
    if (state.options.trapsNeverHappen) {
      unsigned memIdx = state.memoryIndices.at(curr->memory);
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
    llvm::Type* valTy =
      curr->type.isConcrete() ? state.toLLVMType(curr->type) : nullptr;
    llvm::AllocaInst* slot = valTy ? createEntryAlloca(valTy) : nullptr;

    auto prevIt = labels.find(curr->name);
    bool hadPrev = prevIt != labels.end();
    LabelTarget prevTarget;
    if (hadPrev) {
      prevTarget = prevIt->second;
    }
    labels[curr->name] = LabelTarget{afterBB, slot, valTy, false};

    llvm::Value* lastVal = nullptr;
    for (auto* child : curr->list) {
      lastVal = emit(child);
      if (isTerminated()) {
        break;
      }
    }

    if (!isTerminated()) {
      if (slot) {
        assert(lastVal);
        builder.CreateStore(lastVal, slot);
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
    return slot ? builder.CreateLoad(valTy, slot) : nullptr;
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

    llvm::Type* valTy =
      curr->type.isConcrete() ? state.toLLVMType(curr->type) : nullptr;
    llvm::AllocaInst* slot = valTy ? createEntryAlloca(valTy) : nullptr;

    builder.CreateCondBr(condBool, thenBB, elseBB ? elseBB : afterBB);

    builder.SetInsertPoint(thenBB);
    llvm::Value* thenVal = emit(curr->ifTrue);
    if (!isTerminated()) {
      if (slot) {
        assert(thenVal);
        builder.CreateStore(thenVal, slot);
      }
      builder.CreateBr(afterBB);
    }

    if (elseBB) {
      elseBB->moveAfter(&state.llvmFunc->back());
      builder.SetInsertPoint(elseBB);
      llvm::Value* elseVal = emit(curr->ifFalse);
      if (!isTerminated()) {
        if (slot) {
          assert(elseVal);
          builder.CreateStore(elseVal, slot);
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
    return slot ? builder.CreateLoad(valTy, slot) : nullptr;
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
      labels[curr->name] = LabelTarget{loopBB, nullptr, nullptr, true};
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
      if (target.valueSlot && val) {
        builder.CreateStore(val, target.valueSlot);
      }
      builder.CreateBr(target.destBB);
      return nullptr;
    }

    llvm::Value* condBool = builder.CreateICmpNE(cond, builder.getInt32(0));
    auto* fallthroughBB =
      llvm::BasicBlock::Create(state.ctx, "br.cont", state.llvmFunc);
    if (target.valueSlot && val) {
      auto* takenBB =
        llvm::BasicBlock::Create(state.ctx, "br.taken", state.llvmFunc);
      builder.CreateCondBr(condBool, takenBB, fallthroughBB);
      builder.SetInsertPoint(takenBB);
      builder.CreateStore(val, target.valueSlot);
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
      if (target.valueSlot && val) {
        auto* trampBB =
          llvm::BasicBlock::Create(state.ctx, "sw.tramp", state.llvmFunc);
        llvm::IRBuilder<> trampBuilder(trampBB);
        trampBuilder.CreateStore(val, target.valueSlot);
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
    if (val) {
      builder.CreateRet(val);
    } else {
      builder.CreateRetVoid();
    }
    return nullptr;
  }

  llvm::Value* emitLocalGet(LocalGet* curr) {
    return builder.CreateLoad(localTypes[curr->index], localAllocas[curr->index]);
  }

  llvm::Value* emitLocalSet(LocalSet* curr) {
    llvm::Value* val = emit(curr->value);
    if (isTerminated()) {
      return nullptr;
    }
    builder.CreateStore(val, localAllocas[curr->index]);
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
        if (state.options.trapsNeverHappen) {
          return builder.CreateFPToSI(v, i32Ty);
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      case TruncUFloat32ToInt32:
      case TruncUFloat64ToInt32:
        if (state.options.trapsNeverHappen) {
          return builder.CreateFPToUI(v, i32Ty);
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      case TruncSFloat32ToInt64:
      case TruncSFloat64ToInt64:
        if (state.options.trapsNeverHappen) {
          return builder.CreateFPToSI(v, i64Ty);
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      case TruncUFloat32ToInt64:
      case TruncUFloat64ToInt64:
        if (state.options.trapsNeverHappen) {
          return builder.CreateFPToUI(v, i64Ty);
        }
        return builder.CreateCall(state.getOrCreateTruncFunc(curr->op), {v});
      default:
        WASM_UNREACHABLE("unexpected unary op in Phase 2");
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
      default:
        WASM_UNREACHABLE("unexpected binary op in Phase 2");
    }
  }

  void run() {
    state.llvmMod.setTargetTriple(llvm::Triple("wasm32-unknown-unknown"));
    state.llvmMod.setDataLayout(state.buildDataLayout());

    auto* func = state.wasmFunc;
    llvm::Type* retTy = state.toLLVMType(func->getResults());
    std::vector<llvm::Type*> paramTys;
    paramTys.reserve(func->getNumParams());
    for (Index i = 0; i < func->getNumParams(); ++i) {
      paramTys.push_back(state.toLLVMType(func->getLocalType(i)));
    }
    auto* fnTy = llvm::FunctionType::get(retTy, paramTys, false);
    state.llvmFunc = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, func->name.toString(), &state.llvmMod);
    // Do NOT add mustprogress: Wasm infinite loops are well-defined.
    state.llvmFunc->addFnAttr("no-builtins");
    if (!state.options.lowMemoryUnused) {
      state.llvmFunc->addFnAttr(llvm::Attribute::NullPointerIsValid);
    }

    entryBB = llvm::BasicBlock::Create(state.ctx, "entry", state.llvmFunc);
    builder.SetInsertPoint(entryBB);

    Index numLocals = func->getNumLocals();
    localAllocas.resize(numLocals);
    localTypes.resize(numLocals);
    for (Index i = 0; i < numLocals; ++i) {
      llvm::Type* ty = state.toLLVMType(func->getLocalType(i));
      localTypes[i] = ty;
      localAllocas[i] =
        builder.CreateAlloca(ty, nullptr, "loc" + std::to_string(i));
      if (func->isParam(i)) {
        builder.CreateStore(state.llvmFunc->getArg(i), localAllocas[i]);
      } else {
        builder.CreateStore(llvm::Constant::getNullValue(ty), localAllocas[i]);
      }
    }

    llvm::Value* bodyVal = emit(func->body);
    if (!isTerminated()) {
      if (func->getResults() == Type::none) {
        builder.CreateRetVoid();
      } else {
        assert(bodyVal);
        builder.CreateRet(bodyVal);
      }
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

bool lowerBinaryenToLLVM(LLVMState& state) {
  if (!canLowerFunction(state)) {
    return false;
  }
  Lowerer lowerer(state);
  lowerer.run();
  return true;
}

} // namespace wasm::LLVMBridge
