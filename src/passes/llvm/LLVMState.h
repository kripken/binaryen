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
// Shared internal state for Binaryen <-> LLVM 22 conversion and optimization.
// Included only inside src/passes/llvm/.
//

#ifndef wasm_passes_llvm_state_h
#define wasm_passes_llvm_state_h

#include <string>
#include <unordered_map>

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ModRef.h"

#include "pass.h"
#include "wasm.h"

namespace wasm::LLVMBridge {

enum class OpaqueOpKind {
  Trap,
  TruncS32F32,
  TruncU32F32,
  TruncS32F64,
  TruncU32F64,
  TruncS64F32,
  TruncU64F32,
  TruncS64F64,
  TruncU64F64,
};

struct OpaqueOpInfo {
  OpaqueOpKind kind;
  Type resultType = Type::none;
  UnaryOp unaryOp = InvalidUnary;
};

struct LLVMState {
  Module* wasmModule;
  Function* wasmFunc;
  const PassOptions& options;
  llvm::LLVMContext& ctx;
  llvm::Module& llvmMod;
  llvm::Function* llvmFunc = nullptr;

  llvm::DenseMap<const llvm::Function*, OpaqueOpInfo> opaqueOps;
  llvm::DenseMap<int, llvm::Function*> simpleOpaqueFuncs;

  LLVMState(Module* wasmModule,
            Function* wasmFunc,
            const PassOptions& options,
            llvm::LLVMContext& ctx,
            llvm::Module& llvmMod)
    : wasmModule(wasmModule), wasmFunc(wasmFunc), options(options), ctx(ctx),
      llvmMod(llvmMod) {}

  llvm::Type* toLLVMType(Type type) const {
    if (type == Type::none) {
      return llvm::Type::getVoidTy(ctx);
    }
    if (type == Type::i32) {
      return llvm::Type::getInt32Ty(ctx);
    }
    if (type == Type::i64) {
      return llvm::Type::getInt64Ty(ctx);
    }
    if (type == Type::f32) {
      return llvm::Type::getFloatTy(ctx);
    }
    if (type == Type::f64) {
      return llvm::Type::getDoubleTy(ctx);
    }
    return nullptr;
  }

  llvm::Function* getOrCreateTrapFunc() {
    auto key = static_cast<int>(OpaqueOpKind::Trap);
    if (auto it = simpleOpaqueFuncs.find(key); it != simpleOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.trap", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoReturn);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    simpleOpaqueFuncs[key] = fn;
    opaqueOps[fn] = OpaqueOpInfo{OpaqueOpKind::Trap, Type::unreachable};
    return fn;
  }

  llvm::Function* getOrCreateTruncFunc(UnaryOp op) {
    OpaqueOpKind kind;
    Type srcWasmTy;
    Type dstWasmTy;
    const char* name;
    switch (op) {
      case TruncSFloat32ToInt32:
        kind = OpaqueOpKind::TruncS32F32;
        srcWasmTy = Type::f32;
        dstWasmTy = Type::i32;
        name = "__byn.trunc_s_i32_f32";
        break;
      case TruncUFloat32ToInt32:
        kind = OpaqueOpKind::TruncU32F32;
        srcWasmTy = Type::f32;
        dstWasmTy = Type::i32;
        name = "__byn.trunc_u_i32_f32";
        break;
      case TruncSFloat64ToInt32:
        kind = OpaqueOpKind::TruncS32F64;
        srcWasmTy = Type::f64;
        dstWasmTy = Type::i32;
        name = "__byn.trunc_s_i32_f64";
        break;
      case TruncUFloat64ToInt32:
        kind = OpaqueOpKind::TruncU32F64;
        srcWasmTy = Type::f64;
        dstWasmTy = Type::i32;
        name = "__byn.trunc_u_i32_f64";
        break;
      case TruncSFloat32ToInt64:
        kind = OpaqueOpKind::TruncS64F32;
        srcWasmTy = Type::f32;
        dstWasmTy = Type::i64;
        name = "__byn.trunc_s_i64_f32";
        break;
      case TruncUFloat32ToInt64:
        kind = OpaqueOpKind::TruncU64F32;
        srcWasmTy = Type::f32;
        dstWasmTy = Type::i64;
        name = "__byn.trunc_u_i64_f32";
        break;
      case TruncSFloat64ToInt64:
        kind = OpaqueOpKind::TruncS64F64;
        srcWasmTy = Type::f64;
        dstWasmTy = Type::i64;
        name = "__byn.trunc_s_i64_f64";
        break;
      case TruncUFloat64ToInt64:
        kind = OpaqueOpKind::TruncU64F64;
        srcWasmTy = Type::f64;
        dstWasmTy = Type::i64;
        name = "__byn.trunc_u_i64_f64";
        break;
      default:
        WASM_UNREACHABLE("unexpected trunc op");
    }

    auto key = static_cast<int>(kind);
    if (auto it = simpleOpaqueFuncs.find(key); it != simpleOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(dstWasmTy), {toLLVMType(srcWasmTy)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, name, &llvmMod);
    // Trapping readnone call: omit willreturn/speculatable so DCE cannot drop
    // traps while GVN can still CSE dominated duplicates.
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    simpleOpaqueFuncs[key] = fn;
    opaqueOps[fn] = OpaqueOpInfo{kind, dstWasmTy, op};
    return fn;
  }
};

// Stage 1: Lower Binaryen IR for a function into LLVM IR.
// Returns false if the function contains constructs not yet supported.
bool lowerBinaryenToLLVM(LLVMState& state);

// Stage 2: Run mem2reg and LLVM 22's optimization pipeline on state.llvmFunc.
// Returns true if optimization changed the function (false = unchanged fast
// path).
bool optimizeLLVMFunction(LLVMState& state);

// Stage 3: Lift the optimized LLVM IR back to Binaryen IR via Relooper.
// Returns false if the optimized IR contains unlowerable constructs (leaving
// state.wasmFunc untouched).
bool liftLLVMToBinaryen(LLVMState& state);

} // namespace wasm::LLVMBridge

#endif // wasm_passes_llvm_state_h
