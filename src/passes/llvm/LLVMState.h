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

#include <bit>
#include <string>
#include <unordered_map>
#include <vector>

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ModRef.h"

#include "ir/effects.h"
#include "pass.h"
#include "wasm.h"

namespace wasm::LLVMBridge {

// Address space allocation:
//   0:      LLVM stack allocas
//   1..8:   Wasm linear memories (index 0..7)
//   9:      Wasm globals
//   10..14: Unshared Wasm reference hierarchies (Phase 3)
//   20..24: Shared Wasm reference hierarchies (Phase 3)
constexpr unsigned kFirstMemAddrSpace = 1;
constexpr unsigned kMaxLinearMemories = 8;
constexpr unsigned kGlobalAddrSpace = 9;

inline bool isLinearMemAddrSpace(unsigned as) {
  return as >= kFirstMemAddrSpace && as < kFirstMemAddrSpace + kMaxLinearMemories;
}

inline unsigned linearMemIndex(unsigned as) {
  assert(isLinearMemAddrSpace(as));
  return as - kFirstMemAddrSpace;
}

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
  CheckMem,
  MemorySize,
  MemoryGrow,
  MemoryCopy,
  MemoryFill,
  MemoryInit,
  DataDrop,
  Call,
  ReturnCall,
  CallIndirect,
  ReturnCallIndirect,
};

struct OpaqueOpInfo {
  OpaqueOpKind kind;
  Type resultType = Type::none;
  UnaryOp unaryOp = InvalidUnary;
  Name name;          // target function, memory, table, or segment
  Name secondaryName; // source memory (MemoryCopy) or segment (MemoryInit)
  HeapType heapType;  // signature for CallIndirect
  unsigned memIdx = 0;
  bool is64 = false;
};

struct TBAABuilder {
  llvm::LLVMContext& ctx;
  llvm::MDBuilder mdb;
  llvm::MDNode* root = nullptr;
  std::unordered_map<std::string, llvm::MDNode*> accessTags;

  explicit TBAABuilder(llvm::LLVMContext& ctx) : ctx(ctx), mdb(ctx) {
    root = mdb.createTBAARoot("wasm_tbaa_root");
  }

  llvm::MDNode* getAccessTag(const std::string& key) {
    if (auto it = accessTags.find(key); it != accessTags.end()) {
      return it->second;
    }
    llvm::MDNode* scalar = mdb.createTBAAScalarTypeNode(key, root);
    llvm::MDNode* tag = mdb.createTBAAStructTagNode(scalar, scalar, 0);
    accessTags[key] = tag;
    return tag;
  }

  llvm::MDNode* getMemoryTag(Name memName) {
    return getAccessTag("linear_mem:" + memName.toString());
  }

  llvm::MDNode* getGlobalTag(Name globalName) {
    return getAccessTag("global:" + globalName.toString());
  }
};

struct LLVMState {
  Module* wasmModule;
  Function* wasmFunc;
  const PassOptions& options;
  llvm::LLVMContext& ctx;
  llvm::Module& llvmMod;
  llvm::Function* llvmFunc = nullptr;
  TBAABuilder tbaa;

  // Linear memories indexed 0..N-1 -> addrspace(1 + idx).
  std::vector<Memory*> memories;
  std::unordered_map<Name, unsigned> memoryIndices;
  std::vector<llvm::GlobalVariable*> memoryGlobals;
  llvm::DenseMap<const llvm::GlobalVariable*, unsigned> memGlobalToIdx;

  // Wasm globals -> LLVM GlobalVariable in addrspace(9).
  std::unordered_map<Name, llvm::GlobalVariable*> globalVars;
  llvm::DenseMap<const llvm::GlobalVariable*, Name> globalVarToName;

  // Opaque function side-table.
  llvm::DenseMap<const llvm::Function*, OpaqueOpInfo> opaqueOps;
  llvm::DenseMap<int, llvm::Function*> simpleOpaqueFuncs;
  std::unordered_map<std::string, llvm::Function*> namedOpaqueFuncs;

  LLVMState(Module* wasmModule,
            Function* wasmFunc,
            const PassOptions& options,
            llvm::LLVMContext& ctx,
            llvm::Module& llvmMod)
    : wasmModule(wasmModule), wasmFunc(wasmFunc), options(options), ctx(ctx),
      llvmMod(llvmMod), tbaa(ctx) {
    for (size_t i = 0; i < wasmModule->memories.size(); ++i) {
      Memory* mem = wasmModule->memories[i].get();
      memories.push_back(mem);
      memoryIndices[mem->name] = static_cast<unsigned>(i);
    }
  }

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

  llvm::Constant* makeLLVMConst(const Literal& lit) const {
    if (lit.type == Type::i32) {
      return llvm::ConstantInt::get(
        llvm::Type::getInt32Ty(ctx), static_cast<uint32_t>(lit.geti32()));
    }
    if (lit.type == Type::i64) {
      return llvm::ConstantInt::get(
        llvm::Type::getInt64Ty(ctx), static_cast<uint64_t>(lit.geti64()));
    }
    if (lit.type == Type::f32) {
      uint32_t bits = std::bit_cast<uint32_t>(lit.getf32());
      return llvm::ConstantFP::get(
        ctx, llvm::APFloat(llvm::APFloat::IEEEsingle(), llvm::APInt(32, bits)));
    }
    if (lit.type == Type::f64) {
      uint64_t bits = std::bit_cast<uint64_t>(lit.getf64());
      return llvm::ConstantFP::get(
        ctx, llvm::APFloat(llvm::APFloat::IEEEdouble(), llvm::APInt(64, bits)));
    }
    return nullptr;
  }

  std::string buildDataLayout() const {
    std::string dl = "e-m:e-p:32:32";
    for (size_t i = 0; i < memories.size() && i < kMaxLinearMemories; ++i) {
      unsigned as = kFirstMemAddrSpace + static_cast<unsigned>(i);
      if (memories[i]->is64()) {
        dl += "-p" + std::to_string(as) + ":64:64";
      } else {
        dl += "-p" + std::to_string(as) + ":32:32";
      }
    }
    dl += "-p" + std::to_string(kGlobalAddrSpace) + ":32:32";
    dl += "-i64:64-n32:64-S128";
    return dl;
  }

  llvm::GlobalVariable* getOrCreateMemoryGlobal(unsigned memIdx) {
    assert(memIdx < memories.size() && memIdx < kMaxLinearMemories);
    if (memoryGlobals.size() <= memIdx) {
      memoryGlobals.resize(memIdx + 1, nullptr);
    }
    if (memoryGlobals[memIdx]) {
      return memoryGlobals[memIdx];
    }
    auto* arrTy = llvm::ArrayType::get(llvm::Type::getInt8Ty(ctx), 0);
    unsigned as = kFirstMemAddrSpace + memIdx;
    auto* gv = new llvm::GlobalVariable(llvmMod,
                                        arrTy,
                                        /*isConstant=*/false,
                                        llvm::GlobalValue::ExternalLinkage,
                                        /*Initializer=*/nullptr,
                                        "__byn.mem." + std::to_string(memIdx),
                                        /*InsertBefore=*/nullptr,
                                        llvm::GlobalValue::NotThreadLocal,
                                        as);
    memoryGlobals[memIdx] = gv;
    memGlobalToIdx[gv] = memIdx;
    return gv;
  }

  llvm::GlobalVariable* getOrCreateGlobalVar(Name globalName) {
    if (auto it = globalVars.find(globalName); it != globalVars.end()) {
      return it->second;
    }
    Global* g = wasmModule->getGlobal(globalName);
    llvm::Type* ty = toLLVMType(g->type);
    assert(ty);
    llvm::Constant* init = nullptr;
    auto linkage = llvm::GlobalValue::ExternalLinkage;
    if (!g->mutable_ && !g->imported() && g->init && g->init->is<Const>()) {
      init = makeLLVMConst(g->init->cast<Const>()->value);
      linkage = llvm::GlobalValue::InternalLinkage;
    }
    auto* gv = new llvm::GlobalVariable(llvmMod,
                                        ty,
                                        /*isConstant=*/!g->mutable_,
                                        linkage,
                                        init,
                                        "__byn.global." + globalName.toString(),
                                        /*InsertBefore=*/nullptr,
                                        llvm::GlobalValue::NotThreadLocal,
                                        kGlobalAddrSpace);
    globalVars[globalName] = gv;
    globalVarToName[gv] = globalName;
    return gv;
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
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::Trap;
    info.resultType = Type::unreachable;
    opaqueOps[fn] = info;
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
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    simpleOpaqueFuncs[key] = fn;
    OpaqueOpInfo info;
    info.kind = kind;
    info.resultType = dstWasmTy;
    info.unaryOp = op;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateCheckMemFunc(unsigned memIdx) {
    std::string key = "check_mem:" + std::to_string(memIdx);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* mem = memories[memIdx];
    llvm::Type* idxTy = mem->is64() ? llvm::Type::getInt64Ty(ctx)
                                    : llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {idxTy, llvm::Type::getInt64Ty(ctx), llvm::Type::getInt32Ty(ctx)},
      false);
    auto* fn = llvm::Function::Create(fnTy,
                                      llvm::Function::ExternalLinkage,
                                      "__byn.check_mem." + std::to_string(memIdx),
                                      &llvmMod);
    // Reads inaccessiblemem (memory size) and omits willreturn so traps are
    // preserved and cannot be reordered past side effects, while never aliasing
    // linear memory (ArgMem/Other) so GVN/forwarding still work across it!
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::CheckMem;
    info.name = mem->name;
    info.memIdx = memIdx;
    info.is64 = mem->is64();
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateMemorySizeFunc(unsigned memIdx) {
    std::string key = "mem_size:" + std::to_string(memIdx);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* mem = memories[memIdx];
    Type retWasmTy = mem->is64() ? Type::i64 : Type::i32;
    auto* fnTy = llvm::FunctionType::get(toLLVMType(retWasmTy), false);
    auto* fn = llvm::Function::Create(fnTy,
                                      llvm::Function::ExternalLinkage,
                                      "__byn.memory_size." + std::to_string(memIdx),
                                      &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::MemorySize;
    info.resultType = retWasmTy;
    info.name = mem->name;
    info.memIdx = memIdx;
    info.is64 = mem->is64();
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateMemoryGrowFunc(unsigned memIdx) {
    std::string key = "mem_grow:" + std::to_string(memIdx);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* mem = memories[memIdx];
    Type ty = mem->is64() ? Type::i64 : Type::i32;
    auto* llvmTy = toLLVMType(ty);
    auto* fnTy = llvm::FunctionType::get(llvmTy, {llvmTy}, false);
    auto* fn = llvm::Function::Create(fnTy,
                                      llvm::Function::ExternalLinkage,
                                      "__byn.memory_grow." + std::to_string(memIdx),
                                      &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    // Acts as a barrier for memory.size, bounds checks, and linear memory.
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::MemoryGrow;
    info.resultType = ty;
    info.name = mem->name;
    info.memIdx = memIdx;
    info.is64 = mem->is64();
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateMemoryCopyFunc(Name destMem, Name srcMem) {
    std::string key = "mem_copy:" + destMem.toString() + ":" + srcMem.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* dm = wasmModule->getMemory(destMem);
    Memory* sm = wasmModule->getMemory(srcMem);
    llvm::Type* dTy = toLLVMType(dm->addressType);
    llvm::Type* sTy = toLLVMType(sm->addressType);
    llvm::Type* nTy =
      (dm->is64() && sm->is64()) ? llvm::Type::getInt64Ty(ctx)
                                 : llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx), {dTy, sTy, nTy}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.memory_copy", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    // Omit willreturn in non-TNH mode because even size == 0 can trap OOB.
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::MemoryCopy;
    info.name = destMem;
    info.secondaryName = srcMem;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateMemoryFillFunc(Name memName) {
    std::string key = "mem_fill:" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    llvm::Type* idxTy = toLLVMType(m->addressType);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {idxTy, llvm::Type::getInt32Ty(ctx), idxTy},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.memory_fill", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::MemoryFill;
    info.name = memName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateMemoryInitFunc(Name memName, Name segName) {
    std::string key =
      "mem_init:" + memName.toString() + ":" + segName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    llvm::Type* dstTy = toLLVMType(m->addressType);
    llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx), {dstTy, i32Ty, i32Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.memory_init", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::MemoryInit;
    info.name = memName;
    info.secondaryName = segName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateDataDropFunc(Name segName) {
    std::string key = "data_drop:" + segName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.data_drop", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::DataDrop;
    info.name = segName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  void applyCallEffects(llvm::Function* fn,
                        const EffectAnalyzer* eff,
                        bool canImplicitTrap,
                        bool isReturnCall) {
    bool hasEH = wasmModule->features.hasExceptionHandling();
    if (isReturnCall) {
      fn->addFnAttr(llvm::Attribute::NoReturn);
    }
    if (!eff || eff->suspends) {
      if (!hasEH) {
        fn->addFnAttr(llvm::Attribute::NoUnwind);
      }
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
      return;
    }

    bool mayThrow = hasEH && eff->throws_;
    if (!mayThrow) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
    }
    bool mayTrap = eff->trap || canImplicitTrap;
    if (!isReturnCall && !eff->mayNotReturn &&
        (!mayTrap || options.trapsNeverHappen) && !mayThrow) {
      fn->addFnAttr(llvm::Attribute::WillReturn);
    }
    if (!eff->hasSynchronization() && !eff->accessesSharedGlobalState()) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }

    if (!eff->writesGlobalState() && !eff->readsMutableGlobalState() &&
        !eff->hasSynchronization()) {
      fn->setMemoryEffects(llvm::MemoryEffects::none());
    } else if (!eff->writesGlobalState() && !eff->hasSynchronization()) {
      fn->setMemoryEffects(llvm::MemoryEffects::readOnly());
    } else {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    }
  }

  llvm::Function* getOrCreateCallFunc(Name target, bool isReturn) {
    std::string key =
      (isReturn ? "retcall:" : "call:") + target.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Function* targetFunc = wasmModule->getFunction(target);
    Signature sig = targetFunc->getSig();
    std::vector<llvm::Type*> paramTys;
    for (Type p : sig.params) {
      paramTys.push_back(toLLVMType(p));
    }
    llvm::Type* retTy =
      isReturn ? llvm::Type::getVoidTy(ctx) : toLLVMType(sig.results);
    auto* fnTy = llvm::FunctionType::get(retTy, paramTys, false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      (isReturn ? "__byn.retcall." : "__byn.call.") + target.toString(),
      &llvmMod);
    applyCallEffects(fn,
                     targetFunc->effects ? targetFunc->effects.get() : nullptr,
                     /*canImplicitTrap=*/false,
                     isReturn);
    OpaqueOpInfo info;
    info.kind = isReturn ? OpaqueOpKind::ReturnCall : OpaqueOpKind::Call;
    info.name = target;
    info.resultType = sig.results;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateCallIndirectFunc(Name tableName,
                                              HeapType heapType,
                                              bool isReturn) {
    std::string key = (isReturn ? "retcall_ind:" : "call_ind:") +
                      tableName.toString() + ":" +
                      std::to_string(heapType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Signature sig = heapType.getSignature();
    Table* table = wasmModule->getTable(tableName);
    std::vector<llvm::Type*> paramTys;
    for (Type p : sig.params) {
      paramTys.push_back(toLLVMType(p));
    }
    // Last argument is the table index (evaluated after operands in Wasm).
    paramTys.push_back(toLLVMType(table->addressType));
    llvm::Type* retTy =
      isReturn ? llvm::Type::getVoidTy(ctx) : toLLVMType(sig.results);
    auto* fnTy = llvm::FunctionType::get(retTy, paramTys, false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      isReturn ? "__byn.retcall_indirect" : "__byn.call_indirect",
      &llvmMod);
    const EffectAnalyzer* eff = nullptr;
    if (auto it = wasmModule->indirectCallEffects.find(heapType);
        it != wasmModule->indirectCallEffects.end()) {
      eff = it->second.get();
    }
    applyCallEffects(fn, eff, /*canImplicitTrap=*/true, isReturn);
    OpaqueOpInfo info;
    info.kind =
      isReturn ? OpaqueOpKind::ReturnCallIndirect : OpaqueOpKind::CallIndirect;
    info.name = tableName;
    info.heapType = heapType;
    info.resultType = sig.results;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }
};

// Stage 1: Lower Binaryen IR for a function into LLVM IR.
bool lowerBinaryenToLLVM(LLVMState& state);

// Stage 2: Run mem2reg and LLVM 22's optimization pipeline on state.llvmFunc.
bool optimizeLLVMFunction(LLVMState& state);

// Stage 3: Lift the optimized LLVM IR back to Binaryen IR via Relooper.
bool liftLLVMToBinaryen(LLVMState& state);

} // namespace wasm::LLVMBridge

#endif // wasm_passes_llvm_state_h
