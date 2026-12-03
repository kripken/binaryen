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

bool isPhase1Type(Type t) {
  return t == Type::none || t == Type::unreachable || t == Type::i32 ||
         t == Type::i64 || t == Type::f32 || t == Type::f64;
}

bool isPhase1UnaryOp(UnaryOp op) {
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

bool isPhase1BinaryOp(BinaryOp op) {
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
  bool supported = true;

  void visitExpression(Expression* curr) {
    if (!supported) {
      return;
    }
    if (!isPhase1Type(curr->type)) {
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
        return;
      case Expression::UnaryId:
        if (!isPhase1UnaryOp(curr->cast<Unary>()->op)) {
          supported = false;
        }
        return;
      case Expression::BinaryId:
        if (!isPhase1BinaryOp(curr->cast<Binary>()->op)) {
          supported = false;
        }
        return;
      default:
        supported = false;
        return;
    }
  }
};

bool canLowerFunction(Function* func) {
  if (!func->body) {
    return false;
  }
  if (!isPhase1Type(func->getResults())) {
    return false;
  }
  for (Index i = 0; i < func->getNumLocals(); ++i) {
    if (!isPhase1Type(func->getLocalType(i))) {
      return false;
    }
  }
  SupportScanner scanner;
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
        WASM_UNREACHABLE("unexpected expression in Phase 1 lowerer");
    }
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
    // Wasm evaluation order: value first, then condition.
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
    // Wasm evaluation order: value first, then condition.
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
    const Literal& lit = curr->value;
    if (lit.type == Type::i32) {
      return builder.getInt32(static_cast<uint32_t>(lit.geti32()));
    }
    if (lit.type == Type::i64) {
      return builder.getInt64(static_cast<uint64_t>(lit.geti64()));
    }
    if (lit.type == Type::f32) {
      uint32_t bits = std::bit_cast<uint32_t>(lit.getf32());
      return llvm::ConstantFP::get(
        state.ctx,
        llvm::APFloat(llvm::APFloat::IEEEsingle(), llvm::APInt(32, bits)));
    }
    if (lit.type == Type::f64) {
      uint64_t bits = std::bit_cast<uint64_t>(lit.getf64());
      return llvm::ConstantFP::get(
        state.ctx,
        llvm::APFloat(llvm::APFloat::IEEEdouble(), llvm::APInt(64, bits)));
    }
    WASM_UNREACHABLE("unexpected const type");
  }

  llvm::Value* emitSelect(Select* curr) {
    // Wasm evaluation order: ifTrue, ifFalse, condition.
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
        WASM_UNREACHABLE("unexpected unary op in Phase 1");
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
      case DivUInt64: {
        if (!state.options.trapsNeverHappen) {
          emitTrapIf(builder.CreateICmpEQ(r, llvm::ConstantInt::get(ty, 0)));
        }
        return builder.CreateUDiv(l, r);
      }
      case RemUInt32:
      case RemUInt64: {
        if (!state.options.trapsNeverHappen) {
          emitTrapIf(builder.CreateICmpEQ(r, llvm::ConstantInt::get(ty, 0)));
        }
        return builder.CreateURem(l, r);
      }
      case DivSInt32:
      case DivSInt64: {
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
      }
      case RemSInt32:
      case RemSInt64: {
        auto* zero = llvm::ConstantInt::get(ty, 0);
        auto* one = llvm::ConstantInt::get(ty, 1);
        auto* negOne = llvm::ConstantInt::getSigned(ty, -1);
        if (!state.options.trapsNeverHappen) {
          emitTrapIf(builder.CreateICmpEQ(r, zero));
        }
        // In Wasm, INT_MIN % -1 == 0 (never traps), whereas LLVM srem has UB.
        // Replacing rhs == -1 with 1 makes l % 1 == 0 for all l, even under TNH.
        auto* safeR = builder.CreateSelect(builder.CreateICmpEQ(r, negOne), one, r);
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
        WASM_UNREACHABLE("unexpected binary op in Phase 1");
    }
  }

  void run() {
    state.llvmMod.setTargetTriple(llvm::Triple("wasm32-unknown-unknown"));
    state.llvmMod.setDataLayout("e-m:e-p:32:32-i64:64-n32:64-S128");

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
  if (!canLowerFunction(state.wasmFunc)) {
    return false;
  }
  Lowerer lowerer(state);
  lowerer.run();
  return true;
}

} // namespace wasm::LLVMBridge
