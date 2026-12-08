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
#include <unordered_set>
#include <vector>

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/ConstantRange.h"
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
#include "passes/llvm/LLVMBridge.h"
#include "wasm.h"

namespace wasm::LLVMBridge {

// Address space allocation:
//   0:      LLVM stack allocas
//   1..8:   Wasm linear memories (index 0..7)
//   9:      Wasm globals
//   10..15: Unshared Wasm reference hierarchies:
//           10 = any, 11 = func, 12 = ext, 13 = exn, 14 = cont, 15 = waitqueue
//   20..25: Shared Wasm reference hierarchies (same order + 10)
constexpr unsigned kFirstMemAddrSpace = 1;
constexpr unsigned kMaxLinearMemories = 8;
constexpr unsigned kGlobalAddrSpace = 9;

constexpr unsigned kRefAnyAS = 10;
constexpr unsigned kRefFuncAS = 11;
constexpr unsigned kRefExtAS = 12;
constexpr unsigned kRefExnAS = 13;
constexpr unsigned kRefContAS = 14;
constexpr unsigned kRefWaitqueueAS = 15;
constexpr unsigned kSharedRefOffset = 10;

inline bool isLinearMemAddrSpace(unsigned as) {
  return as >= kFirstMemAddrSpace && as < kFirstMemAddrSpace + kMaxLinearMemories;
}

inline unsigned linearMemIndex(unsigned as) {
  assert(isLinearMemAddrSpace(as));
  return as - kFirstMemAddrSpace;
}

inline bool isRefAddrSpace(unsigned as) {
  return (as >= kRefAnyAS && as <= kRefWaitqueueAS) ||
         (as >= kRefAnyAS + kSharedRefOffset &&
          as <= kRefWaitqueueAS + kSharedRefOffset);
}

inline bool isSharedRefAddrSpace(unsigned as) {
  assert(isRefAddrSpace(as));
  return as >= kRefAnyAS + kSharedRefOffset;
}

inline unsigned refAddrSpaceForHeapType(HeapType ht) {
  unsigned base = 0;
  switch (ht.getUnsharedTop()) {
    case HeapType::any:
      base = kRefAnyAS;
      break;
    case HeapType::func:
      base = kRefFuncAS;
      break;
    case HeapType::ext:
      base = kRefExtAS;
      break;
    case HeapType::exn:
      base = kRefExnAS;
      break;
    case HeapType::cont:
      base = kRefContAS;
      break;
    case HeapType::waitqueue:
      base = kRefWaitqueueAS;
      break;
    default:
      WASM_UNREACHABLE("unexpected top heap type");
  }
  return ht.isShared() ? base + kSharedRefOffset : base;
}

inline HeapType::BasicHeapType bottomHeapTypeForRefAddrSpace(unsigned as) {
  assert(isRefAddrSpace(as));
  bool shared = isSharedRefAddrSpace(as);
  unsigned base = shared ? as - kSharedRefOffset : as;
  HeapType::BasicHeapType unshared = HeapType::none;
  switch (base) {
    case kRefAnyAS:
      unshared = HeapType::none;
      break;
    case kRefFuncAS:
      unshared = HeapType::nofunc;
      break;
    case kRefExtAS:
      unshared = HeapType::noext;
      break;
    case kRefExnAS:
      unshared = HeapType::noexn;
      break;
    case kRefContAS:
      unshared = HeapType::nocont;
      break;
    case kRefWaitqueueAS:
      unshared = HeapType::nowaitqueue;
      break;
    default:
      WASM_UNREACHABLE("unexpected ref address space");
  }
  return HeapType(unshared).getBasic(shared ? Shared : Unshared);
}

inline HeapType::BasicHeapType topHeapTypeForRefAddrSpace(unsigned as) {
  assert(isRefAddrSpace(as));
  bool shared = isSharedRefAddrSpace(as);
  unsigned base = shared ? as - kSharedRefOffset : as;
  HeapType::BasicHeapType unshared = HeapType::any;
  switch (base) {
    case kRefAnyAS:
      unshared = HeapType::any;
      break;
    case kRefFuncAS:
      unshared = HeapType::func;
      break;
    case kRefExtAS:
      unshared = HeapType::ext;
      break;
    case kRefExnAS:
      unshared = HeapType::exn;
      break;
    case kRefContAS:
      unshared = HeapType::cont;
      break;
    case kRefWaitqueueAS:
      unshared = HeapType::waitqueue;
      break;
    default:
      WASM_UNREACHABLE("unexpected ref address space");
  }
  return HeapType(unshared).getBasic(shared ? Shared : Unshared);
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
  CallRef,
  ReturnCallRef,
  Throw,
  ThrowRef,
  RefFunc,
  RefAs,
  RefI31,
  I31Get,
  RefTest,
  RefTestDescEq,
  RefCast,
  RefGetDesc,
  StructNew,
  StructGet,
  StructSet,
  ArrayNew,
  ArrayNewData,
  ArrayNewElem,
  ArrayNewFixed,
  ArrayGet,
  ArraySet,
  ArrayLoad,
  ArrayStore,
  ArrayLen,
  ArrayCopy,
  ArrayFill,
  ArrayInitData,
  ArrayInitElem,
  TableGet,
  TableSet,
  TableSize,
  TableGrow,
  TableFill,
  TableCopy,
  TableInit,
  ElemDrop,
  StringNew,
  StringConst,
  StringMeasure,
  StringEncode,
  StringConcat,
  StringEq,
  StringTest,
  StringWTF16Get,
  StringSliceWTF,
  SIMDUnary,
  SIMDBinary,
  SIMDTernary,
  SIMDShift,
  SIMDExtract,
  SIMDReplace,
  SIMDLoad,
  SIMDLoadStoreLane,
  SharedMemLoad,
  SharedMemStore,
  AtomicRMW,
  AtomicCmpxchg,
  AtomicWait,
  AtomicNotify,
  AtomicFence,
  Pause,
  StructRMW,
  StructCmpxchg,
  StructWait,
  WaitqueueNew,
  WaitqueueNotify,
  Publish,
  ArrayRMW,
  ArrayCmpxchg,
  WideIntAddSub,
  WideIntMul,
  RegionBr,
  RegionFuncReturn,
  RegionLocalGet,
};

struct OpaqueOpInfo {
  OpaqueOpKind kind = OpaqueOpKind::Trap;
  Type resultType = Type::none;
  Type targetType = Type::none; // castType, expectedType, or store valueType
  UnaryOp unaryOp = InvalidUnary;
  BinaryOp binaryOp = InvalidBinary;
  SIMDExtractOp simdExtractOp = ExtractLaneSVecI8x16;
  SIMDReplaceOp simdReplaceOp = ReplaceLaneVecI8x16;
  SIMDTernaryOp simdTernaryOp = Bitselect;
  SIMDShiftOp simdShiftOp = ShlVecI8x16;
  SIMDLoadOp simdLoadOp = Load8SplatVec128;
  SIMDLoadStoreLaneOp simdLoadStoreLaneOp = Load8LaneVec128;
  AtomicRMWOp atomicRMWOp = RMWAdd;
  WideIntAddSubOp wideIntAddSubOp = AddInt128;
  WideIntMulOp wideIntMulOp = MulWideSInt64;
  RefAsOp refAsOp = RefAsNonNull;
  StringNewOp stringNewOp = StringNewFromCodePoint;
  StringMeasureOp stringMeasureOp = StringMeasureUTF8;
  StringEncodeOp stringEncodeOp = StringEncodeLossyUTF8Array;
  StringEqOp stringEqOp = StringEqEqual;
  Name name;          // target function, memory, table, segment, tag, string
  Name secondaryName; // source memory/table or segment
  HeapType heapType;          // sig, struct, array, described type
  HeapType secondaryHeapType; // src array for ArrayCopy
  Index fieldIdx = 0;         // StructGet/Set/RMW/Cmpxchg/Wait field or count
  unsigned memIdx = 0;
  uint8_t bytes = 0;
  uint8_t laneIdx = 0;
  Address offset = 0;
  Address align = 0;
  MemoryOrder order = MemoryOrder::Unordered;
  Shareability share = Unshared;
  bool is64 = false;
  bool signed_ = false;
  bool isWithDefault = false;
  bool hasDesc = false;
};

struct TBAABuilder {
  llvm::LLVMContext& ctx;
  llvm::MDBuilder mdb;
  llvm::MDNode* root = nullptr;
  std::unordered_map<std::string, llvm::MDNode*> scalarNodes;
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

  llvm::MDNode* getRegionLocalTag(Index localIdx) {
    return getAccessTag("region_local:" + std::to_string(localIdx));
  }

  llvm::MDNode* getTableTag(Name tableName) {
    return getAccessTag("table:" + tableName.toString());
  }

  llvm::MDNode* getStructFieldScalarNode(HeapType ht, Index fieldIdx) {
    std::string key =
      "gc_struct:" + std::to_string(ht.getID()) + ":f" + std::to_string(fieldIdx);
    if (auto it = scalarNodes.find(key); it != scalarNodes.end()) {
      return it->second;
    }
    llvm::MDNode* parent = root;
    if (auto super = ht.getDeclaredSuperType()) {
      if (super->isStruct() && fieldIdx < super->getStruct().fields.size()) {
        parent = getStructFieldScalarNode(*super, fieldIdx);
      }
    }
    llvm::MDNode* node = mdb.createTBAAScalarTypeNode(key, parent);
    scalarNodes[key] = node;
    return node;
  }

  llvm::MDNode* getStructFieldTag(HeapType ht, Index fieldIdx) {
    std::string key = "gc_struct_tag:" + std::to_string(ht.getID()) + ":f" +
                      std::to_string(fieldIdx);
    if (auto it = accessTags.find(key); it != accessTags.end()) {
      return it->second;
    }
    llvm::MDNode* scalar = getStructFieldScalarNode(ht, fieldIdx);
    llvm::MDNode* tag = mdb.createTBAAStructTagNode(scalar, scalar, 0);
    accessTags[key] = tag;
    return tag;
  }

  llvm::MDNode* getArrayScalarNode(HeapType ht) {
    std::string key = "gc_array:" + std::to_string(ht.getID());
    if (auto it = scalarNodes.find(key); it != scalarNodes.end()) {
      return it->second;
    }
    llvm::MDNode* parent = root;
    if (auto super = ht.getDeclaredSuperType()) {
      if (super->isArray()) {
        parent = getArrayScalarNode(*super);
      }
    }
    llvm::MDNode* node = mdb.createTBAAScalarTypeNode(key, parent);
    scalarNodes[key] = node;
    return node;
  }

  llvm::MDNode* getArrayTag(HeapType ht) {
    std::string key = "gc_array_tag:" + std::to_string(ht.getID());
    if (auto it = accessTags.find(key); it != accessTags.end()) {
      return it->second;
    }
    llvm::MDNode* scalar = getArrayScalarNode(ht);
    llvm::MDNode* tag = mdb.createTBAAStructTagNode(scalar, scalar, 0);
    accessTags[key] = tag;
    return tag;
  }
};

struct RegionOuterLabel {
  Name name;
  Type branchType = Type::none; // Type::none or concrete
};

// Describes a single-entry TryTable-free sub-region being optimized inside a
// larger Wasm function (used when the whole function cannot be lowered directly
// because it contains TryTable).
struct RegionInfo {
  Expression* root = nullptr;
  Type resultType = Type::none; // Type::none, Type::unreachable, or concrete
  // Wasm local indices passed as immutable LLVM function arguments (read-only
  // in the region, or private live-in locals). Disjoint from globalLocals.
  std::vector<Index> argToLocal;
  std::unordered_map<Index, unsigned> localToArg;
  // Locals written in the region that may be observed outside (normal exit,
  // outer branch, enclosing loop re-entry, or enclosing TryTable catch handler).
  // Modeled as external GlobalVariables so LLVM preserves stores before
  // potentially-throwing calls and region exits.
  std::unordered_set<Index> globalLocals;
  // Subset of globalLocals that are non-defaultable and NOT structurally
  // assigned before the region; reads use a non-speculatable opaque call so
  // LLVM cannot hoist a local.get above its initializing local.set.
  std::unordered_set<Index> nonSpecGlobalLocals;
  // Locals written strictly inside the region (not in globalLocals) that need
  // private entry allocas.
  std::unordered_set<Index> privateLocals;
  // Enclosing named Block/Loop labels reachable from inside the region.
  std::vector<RegionOuterLabel> outerLabels;
  // Unique block label for normal fallthrough exits of the lifted region.
  Name exitLabel;
  // Unique prefix applied to internal Relooper labels inside the lifted region.
  std::string labelPrefix;
  // Output produced by liftLLVMToBinaryen on success.
  Expression* liftedExpr = nullptr;
};

struct LLVMState {
  Module* wasmModule;
  Function* wasmFunc;
  const PassOptions& options;
  llvm::LLVMContext& ctx;
  llvm::Module& llvmMod;
  llvm::Function* llvmFunc = nullptr;
  TBAABuilder tbaa;
  RegionInfo* region = nullptr;

  // Linear memories indexed 0..N-1 -> addrspace(1 + idx).
  std::vector<Memory*> memories;
  std::unordered_map<Name, unsigned> memoryIndices;
  std::vector<llvm::GlobalVariable*> memoryGlobals;
  llvm::DenseMap<const llvm::GlobalVariable*, unsigned> memGlobalToIdx;

  // Wasm globals -> LLVM GlobalVariable in addrspace(9).
  std::unordered_map<Name, llvm::GlobalVariable*> globalVars;
  llvm::DenseMap<const llvm::GlobalVariable*, Name> globalVarToName;

  // Region live-out / catch-live Wasm locals -> LLVM GlobalVariable in
  // addrspace(9) (distinct from Wasm globals via regionLocalGlobals map).
  std::unordered_map<Index, llvm::GlobalVariable*> localToRegionGlobal;
  llvm::DenseMap<const llvm::GlobalVariable*, Index> regionLocalGlobals;

  // Opaque function side-table.
  llvm::DenseMap<const llvm::Function*, OpaqueOpInfo> opaqueOps;
  llvm::DenseMap<int, llvm::Function*> simpleOpaqueFuncs;
  std::unordered_map<std::string, llvm::Function*> namedOpaqueFuncs;
  // Optional module-wide call properties computed once before parallel
  // optimization. When null, callers are treated conservatively.
  const ModuleCallInfo* callInfo = nullptr;

  LLVMState(Module* wasmModule,
            Function* wasmFunc,
            const PassOptions& options,
            llvm::LLVMContext& ctx,
            llvm::Module& llvmMod,
            const ModuleCallInfo* callInfo = nullptr)
    : wasmModule(wasmModule), wasmFunc(wasmFunc), options(options), ctx(ctx),
      llvmMod(llvmMod), tbaa(ctx), callInfo(callInfo) {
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
    if (type == Type::v128) {
      return llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 16);
    }
    if (type.isRef()) {
      return llvm::PointerType::get(
        ctx, refAddrSpaceForHeapType(type.getHeapType()));
    }
    if (type.isTuple()) {
      std::vector<llvm::Type*> elems;
      elems.reserve(type.size());
      for (Type elem : type) {
        llvm::Type* lt = toLLVMType(elem);
        if (!lt) {
          return nullptr;
        }
        elems.push_back(lt);
      }
      return llvm::StructType::get(ctx, elems);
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
    if (lit.type == Type::v128) {
      auto bytes = lit.getv128();
      return llvm::ConstantDataVector::get(
        ctx, llvm::ArrayRef<uint8_t>(bytes.data(), bytes.size()));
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
    for (unsigned as = kRefAnyAS; as <= kRefWaitqueueAS; ++as) {
      dl += "-p" + std::to_string(as) + ":64:64";
    }
    for (unsigned as = kRefAnyAS + kSharedRefOffset;
         as <= kRefWaitqueueAS + kSharedRefOffset;
         ++as) {
      dl += "-p" + std::to_string(as) + ":64:64";
    }
    dl += "-ni:10:11:12:13:14:15:20:21:22:23:24:25";
    dl += "-i64:64-n32:64-S128";
    return dl;
  }

  llvm::Attribute noCaptureAttr() const {
    return llvm::Attribute::getWithCaptureInfo(ctx, llvm::CaptureInfo::none());
  }

  void addPackedRangeAttr(llvm::Function* fn,
                          Field::PackedType packedType,
                          bool signed_) const {
    if (packedType == Field::i8) {
      llvm::AttrBuilder ab(ctx);
      if (signed_) {
        ab.addRangeAttr(llvm::ConstantRange(llvm::APInt(32, uint32_t(-128)),
                                            llvm::APInt(32, 128)));
      } else {
        ab.addRangeAttr(
          llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 256)));
      }
      fn->addRetAttrs(ab);
    } else if (packedType == Field::i16) {
      llvm::AttrBuilder ab(ctx);
      if (signed_) {
        ab.addRangeAttr(llvm::ConstantRange(llvm::APInt(32, uint32_t(-32768)),
                                            llvm::APInt(32, 32768)));
      } else {
        ab.addRangeAttr(
          llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 65536)));
      }
      fn->addRetAttrs(ab);
    }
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
    if (!g->mutable_ && !g->imported() && g->init) {
      if (g->init->is<Const>()) {
        init = makeLLVMConst(g->init->cast<Const>()->value);
        if (init) {
          linkage = llvm::GlobalValue::InternalLinkage;
        }
      } else if (g->init->is<RefNull>() && ty->isPointerTy()) {
        init = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ty));
        linkage = llvm::GlobalValue::InternalLinkage;
      }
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
    // Intentionally omit NoUnwind: in Wasm, traps unwind to the host, which
    // may subsequently observe globals/memory written before the trap.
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
    fn->addFnAttr(llvm::Attribute::NoSync);
    if (options.trapsNeverHappen) {
      // Under --traps-never-happen, trunc calls can be DCE'd/CSE'd, but omit
      // Speculatable so LLVM never hoists a trapping Wasm trunc above guards.
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
    }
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
    if (!mem->shared) {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->setMemoryEffects(
        llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref));
    } else {
      // Shared memory.size synchronizes (SeqCst) with memory.grow on other
      // threads: omit NoSync and use unknown() so LLVM never hoists it out of
      // spin loops or marks callers @binaryen.removable.if.unused.
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    }
    fn->addFnAttr(llvm::Attribute::WillReturn);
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
    if (!mem->shared) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
    fn->addFnAttr(llvm::Attribute::WillReturn);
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

  // Length-prefixes a Wasm Name in composite cache keys so identifiers
  // containing ':' can never collide across adjacent name fields.
  static std::string encodeKeyName(Name n) {
    std::string s = n.toString();
    return std::to_string(s.size()) + ":" + s;
  }

  llvm::Function* getOrCreateMemoryCopyFunc(Name destMem, Name srcMem) {
    std::string key =
      "mem_copy:" + encodeKeyName(destMem) + ":" + srcMem.toString();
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
    if (!dm->shared && !sm->shared) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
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
    if (!m->shared) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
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
      "mem_init:" + encodeKeyName(memName) + ":" + segName.toString();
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
    if (!m->shared) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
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

  // Returns true if `t` cannot carry freshly-allocated GC/host object identity.
  static bool isScalarNonIdentityType(Type t) {
    if (t == Type::none) {
      return true;
    }
    if (t.isTuple()) {
      for (Type elem : t) {
        if (!isScalarNonIdentityType(elem)) {
          return false;
        }
      }
      return true;
    }
    if (t.isNumber()) {
      return true;
    }
    if (t.isRef()) {
      HeapType ht = t.getHeapType();
      return ht.isFunction() || ht.isMaybeShared(HeapType::i31) ||
             ht.isBottom();
    }
    return false;
  }

  void applyCallEffects(llvm::Function* fn,
                        const EffectAnalyzer* eff,
                        bool canImplicitTrap,
                        bool isReturnCall,
                        Type resultType,
                        bool isNonGenerative,
                        bool mayAllocate,
                        bool readsTable,
                        bool readsPassiveSegment,
                        bool mayReturnCall,
                        bool accessesSharedArray,
                        bool mayPause) {
    bool hasEH = wasmModule->features.hasExceptionHandling();
    if (isReturnCall) {
      fn->addFnAttr(llvm::Attribute::NoReturn);
    }
    if (!eff || eff->suspends) {
      // Omit NoUnwind: unknown/suspending callees may trap or throw, and the
      // host/caller can observe stores performed before a trap/exception.
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
      return;
    }

    bool mayThrow = hasEH && eff->throws();
    bool mayTrap = eff->trap || canImplicitTrap;
    // GlobalEffects models call-graph cycles via eff->trap (assuming stack
    // overflow), NOT eff->mayNotReturn. With tail calls enabled, a cycle that
    // uses return_call* can diverge forever without trapping.
    bool mayTailCallDiverge =
      wasmModule->features.hasTailCall() && eff->trap && mayReturnCall;
    bool mayExitAbnormally =
      mayThrow || (mayTrap && !options.trapsNeverHappen);
    if (!mayExitAbnormally) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
    }
    if (!isReturnCall && !eff->mayNotReturn && !mayTailCallDiverge &&
        !mayExitAbnormally) {
      fn->addFnAttr(llvm::Attribute::WillReturn);
    }
    if (!eff->hasSynchronization() && !eff->accessesSharedGlobalState() &&
        !accessesSharedArray && !mayPause) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }

    // Binaryen's EffectAnalyzer does not mark GC allocations (struct.new,
    // array.new, etc.) as writesGlobalState(). If a callee may allocate and can
    // return a reference type with observable object identity or mutable state,
    // mark it as reading/writing InaccessibleMem so EarlyCSE/GVN/LICM never
    // merge two distinct allocations into one shared object. Known
    // non-allocating callees (such as pure interface vtable lookups) keep
    // MemoryEffects::none()/readOnly().
    bool mayAllocateIdentity = !isReturnCall && !isNonGenerative &&
                               mayAllocate &&
                               !isScalarNonIdentityType(resultType);
    // A return_call returns control to our caller's caller, which can observe
    // all prior writes to globals, linear memory, tables, and escaped/passed GC
    // objects. Never give a return_call MemoryEffects::none() (which lets DSE
    // delete stores preceding the trailing `unreachable`).
    if (accessesSharedArray || mayPause) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else if (!isReturnCall && !eff->writesGlobalState() &&
               !eff->readsMutableGlobalState() && !readsTable &&
               !readsPassiveSegment && !eff->hasSynchronization()) {
      if (mayAllocateIdentity) {
        fn->setMemoryEffects(
          llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
      } else {
        fn->setMemoryEffects(llvm::MemoryEffects::none());
      }
    } else if (!eff->writesGlobalState() && !eff->hasSynchronization()) {
      if (mayAllocateIdentity) {
        fn->setMemoryEffects(
          llvm::MemoryEffects::readOnly() |
          llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
      } else {
        fn->setMemoryEffects(llvm::MemoryEffects::readOnly());
      }
    } else {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    }
  }

  llvm::Function* getOrCreateCallFunc(Name target, bool isReturn) {
    std::string key = (isReturn ? "retcall:" : "call:") + target.toString();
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
    if (!isReturn && sig.results.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    bool calleeMayAllocate =
      !callInfo || callInfo->mayAllocate.contains(target);
    bool calleeReadsTable =
      !callInfo || callInfo->mayCallIndirect.contains(target);
    bool calleeReadsPassive =
      !callInfo || callInfo->mayReadPassiveSegment.contains(target);
    bool calleeMayReturnCall =
      !callInfo || callInfo->mayReturnCall.contains(target);
    bool calleeAccessesSharedArray =
      !callInfo || callInfo->mayAccessSharedArray.contains(target);
    bool calleeMayPause = !callInfo || callInfo->mayPause.contains(target);
    applyCallEffects(fn,
                     targetFunc->effects ? targetFunc->effects.get() : nullptr,
                     /*canImplicitTrap=*/false,
                     isReturn,
                     sig.results,
                     /*isNonGenerative=*/targetFunc->funcAnnotations.idempotent,
                     calleeMayAllocate,
                     calleeReadsTable,
                     calleeReadsPassive,
                     calleeMayReturnCall,
                     calleeAccessesSharedArray,
                     calleeMayPause);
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
    paramTys.push_back(toLLVMType(table->addressType));
    llvm::Type* retTy =
      isReturn ? llvm::Type::getVoidTy(ctx) : toLLVMType(sig.results);
    auto* fnTy = llvm::FunctionType::get(retTy, paramTys, false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      isReturn ? "__byn.retcall_indirect" : "__byn.call_indirect",
      &llvmMod);
    if (!isReturn && sig.results.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    const EffectAnalyzer* eff = nullptr;
    if (auto it = wasmModule->indirectCallEffects.find(heapType);
        it != wasmModule->indirectCallEffects.end()) {
      eff = it->second.get();
    }
    bool calleeReadsPassive = !callInfo || callInfo->anyReadPassiveSegment;
    bool calleeMayReturnCall = !callInfo || callInfo->anyReturnCall;
    bool calleeAccessesSharedArray =
      !callInfo || callInfo->anyAccessSharedArray;
    bool calleeMayPause = !callInfo || callInfo->anyPause;
    applyCallEffects(fn,
                     eff,
                     /*canImplicitTrap=*/true,
                     isReturn,
                     sig.results,
                     /*isNonGenerative=*/false,
                     /*mayAllocate=*/true,
                     /*readsTable=*/true,
                     calleeReadsPassive,
                     calleeMayReturnCall,
                     calleeAccessesSharedArray,
                     calleeMayPause);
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

  llvm::Function* getOrCreateCallRefFunc(HeapType heapType,
                                         bool isReturn,
                                         bool targetNonNull) {
    std::string key = (isReturn ? "retcall_ref:" : "call_ref:") +
                      std::to_string(heapType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Signature sig = heapType.getSignature();
    std::vector<llvm::Type*> paramTys;
    for (Type p : sig.params) {
      paramTys.push_back(toLLVMType(p));
    }
    // Last argument is the function reference (evaluated after operands).
    paramTys.push_back(toLLVMType(Type(heapType, Nullable)));
    llvm::Type* retTy =
      isReturn ? llvm::Type::getVoidTy(ctx) : toLLVMType(sig.results);
    auto* fnTy = llvm::FunctionType::get(retTy, paramTys, false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      isReturn ? "__byn.retcall_ref" : "__byn.call_ref",
      &llvmMod);
    if (!isReturn && sig.results.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    const EffectAnalyzer* eff = nullptr;
    if (auto it = wasmModule->indirectCallEffects.find(heapType);
        it != wasmModule->indirectCallEffects.end()) {
      eff = it->second.get();
    }
    // Baseline declaration assumes target could be null; non-null call sites
    // may refine willreturn below.
    (void)targetNonNull;
    bool calleeReadsTable = !callInfo || callInfo->anyCallIndirect;
    bool calleeReadsPassive = !callInfo || callInfo->anyReadPassiveSegment;
    bool calleeMayReturnCall = !callInfo || callInfo->anyReturnCall;
    bool calleeAccessesSharedArray =
      !callInfo || callInfo->anyAccessSharedArray;
    bool calleeMayPause = !callInfo || callInfo->anyPause;
    applyCallEffects(fn,
                     eff,
                     /*canImplicitTrap=*/true,
                     isReturn,
                     sig.results,
                     /*isNonGenerative=*/false,
                     /*mayAllocate=*/true,
                     calleeReadsTable,
                     calleeReadsPassive,
                     calleeMayReturnCall,
                     calleeAccessesSharedArray,
                     calleeMayPause);
    OpaqueOpInfo info;
    info.kind = isReturn ? OpaqueOpKind::ReturnCallRef : OpaqueOpKind::CallRef;
    info.heapType = heapType;
    info.resultType = sig.results;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateThrowFunc(Name tagName) {
    std::string key = "throw:" + tagName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Tag* tag = wasmModule->getTag(tagName);
    std::vector<llvm::Type*> paramTys;
    for (Type p : tag->params()) {
      paramTys.push_back(toLLVMType(p));
    }
    auto* fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), paramTys, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.throw", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoReturn);
    // Intentionally omit NoUnwind since Wasm throw unwinds to callers.
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::Throw;
    info.name = tagName;
    info.resultType = Type::unreachable;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateThrowRefFunc(Type exnType) {
    unsigned as = refAddrSpaceForHeapType(exnType.getHeapType());
    std::string key = "throw_ref:" + std::to_string(as);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx), {llvm::PointerType::get(ctx, as)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.throw_ref", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoReturn);
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ThrowRef;
    info.resultType = Type::unreachable;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- Reference, Cast, i31, Custom Descriptor Opaque Ops ----

  llvm::Function* getOrCreateRefFuncFunc(Name funcName, Type resultType) {
    std::string key = "ref_func:" + funcName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(toLLVMType(resultType), false);
    auto* fn = llvm::Function::Create(fnTy,
                                      llvm::Function::ExternalLinkage,
                                      "__byn.ref_func." + funcName.toString(),
                                      &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RefFunc;
    info.name = funcName;
    info.resultType = resultType;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRefAsFunc(RefAsOp op,
                                       Type srcType,
                                       Type resultType) {
    unsigned srcAS = refAddrSpaceForHeapType(srcType.getHeapType());
    unsigned dstAS = refAddrSpaceForHeapType(resultType.getHeapType());
    std::string key = "ref_as:" + std::to_string(static_cast<int>(op)) + ":" +
                      std::to_string(srcAS) + ":" + std::to_string(dstAS) +
                      ":" + std::to_string(resultType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resultType), {toLLVMType(srcType)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.ref_as", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    if (resultType.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    if (op != RefAsNonNull) {
      // any.convert_extern and extern.convert_any never trap.
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addFnAttr(llvm::Attribute::Speculatable);
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RefAs;
    info.refAsOp = op;
    info.resultType = resultType;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRefI31Func(Shareability share) {
    std::string key = "ref_i31:" + std::to_string(share == Shared ? 1 : 0);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type resTy(HeapType(HeapType::i31).getBasic(share), NonNullable);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resTy), {llvm::Type::getInt32Ty(ctx)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.ref_i31", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RefI31;
    info.share = share;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateI31GetFunc(bool signed_,
                                        Shareability share,
                                        bool speculatableNonNull = false) {
    std::string key = "i31_get:" + std::to_string(signed_ ? 1 : 0) + ":" +
                      std::to_string(share == Shared ? 1 : 0) + ":" +
                      std::to_string(speculatableNonNull ? 1 : 0);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type argTy(HeapType(HeapType::i31).getBasic(share), Nullable);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx), {toLLVMType(argTy)}, false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      signed_ ? "__byn.i31_get_s" : "__byn.i31_get_u",
      &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    if (speculatableNonNull) {
      fn->addFnAttr(llvm::Attribute::Speculatable);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addFnAttr(llvm::Attribute::NoUnwind);
    }
    llvm::AttrBuilder ab(ctx);
    if (signed_) {
      ab.addRangeAttr(llvm::ConstantRange(llvm::APInt(32, uint32_t(-(1 << 30))),
                                          llvm::APInt(32, 1 << 30)));
    } else {
      ab.addRangeAttr(
        llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 1u << 31)));
    }
    fn->addRetAttrs(ab);
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::I31Get;
    info.signed_ = signed_;
    info.share = share;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRefTestFunc(Type castType) {
    std::string key = "ref_test:" + std::to_string(castType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx), {toLLVMType(castType)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.ref_test", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    // Intentionally omit Speculatable: ref.test is too expensive for
    // SimplifyCFG to hoist unconditionally out of short-circuit null checks
    // (e.g. `if (ref.is_null x) 0 else (ref.test x)`). Keeping NoUnwind +
    // WillReturn + MemoryEffects::none() still allows DCE, GVN/CSE, and
    // guaranteed-to-execute LICM.
    fn->addParamAttr(0, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    llvm::AttrBuilder ab(ctx);
    ab.addRangeAttr(llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 2)));
    fn->addRetAttrs(ab);
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RefTest;
    info.targetType = castType;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRefTestDescEqFunc(Type castType, Type descType) {
    std::string key = "ref_test_desc_eq:" + std::to_string(castType.getID()) +
                      ":" + std::to_string(descType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx),
      {toLLVMType(castType), toLLVMType(descType)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.ref_test_desc_eq", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->addParamAttr(1, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    llvm::AttrBuilder ab(ctx);
    ab.addRangeAttr(llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 2)));
    fn->addRetAttrs(ab);
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RefTestDescEq;
    info.targetType = castType;
    info.heapType = descType.getHeapType();
    info.hasDesc = true;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRefCastFunc(Type castType,
                                         std::optional<Type> descType) {
    std::string key = "ref_cast:" + std::to_string(castType.getID()) + ":" +
                      (descType ? std::to_string(descType->getID()) : "none");
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    std::vector<llvm::Type*> params = {toLLVMType(castType)};
    if (descType) {
      params.push_back(toLLVMType(*descType));
    }
    auto* fnTy =
      llvm::FunctionType::get(toLLVMType(castType), params, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.ref_cast", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    if (descType) {
      fn->addParamAttr(1, noCaptureAttr());
    }
    if (castType.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RefCast;
    info.targetType = castType;
    info.resultType = castType;
    if (descType) {
      info.hasDesc = true;
      info.heapType = descType->getHeapType();
    }
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRefGetDescFunc(HeapType describedHT,
                                            Type resultType,
                                            bool speculatableNonNull = false) {
    std::string key = "ref_get_desc:" + std::to_string(describedHT.getID()) +
                      ":" + std::to_string(resultType.getID()) + ":" +
                      std::to_string(speculatableNonNull ? 1 : 0);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resultType), {toLLVMType(Type(describedHT, Nullable))}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.ref_get_desc", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    if (speculatableNonNull) {
      fn->addFnAttr(llvm::Attribute::Speculatable);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addFnAttr(llvm::Attribute::NoUnwind);
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RefGetDesc;
    info.heapType = describedHT;
    info.resultType = resultType;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- GC Struct Opaque Ops ----

  llvm::Function* getOrCreateStructNewFunc(HeapType ht,
                                           bool isWithDefault,
                                           bool hasDesc) {
    std::string key = "struct_new:" + std::to_string(ht.getID()) + ":" +
                      (isWithDefault ? "d" : "v") + ":" +
                      (hasDesc ? "desc" : "nodesc");
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    std::vector<llvm::Type*> params;
    if (!isWithDefault) {
      for (const auto& f : ht.getStruct().fields) {
        params.push_back(toLLVMType(f.type));
      }
    }
    if (hasDesc) {
      auto descHT = ht.getDescriptorType();
      assert(descHT);
      params.push_back(toLLVMType(Type(*descHT, Nullable)));
    }
    Type resTy(ht, NonNullable, Exact);
    auto* fnTy = llvm::FunctionType::get(toLLVMType(resTy), params, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.struct_new", &llvmMod);
    if (!ht.isShared()) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
    if (!hasDesc) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
    }
    fn->addRetAttr(llvm::Attribute::NoAlias);
    fn->addRetAttr(llvm::Attribute::NonNull);
    // CRITICAL: inaccessiblemem: readwrite prevents CSE of distinct allocations!
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StructNew;
    info.heapType = ht;
    info.isWithDefault = isWithDefault;
    info.hasDesc = hasDesc;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStructGetFunc(HeapType ht,
                                           Index fieldIdx,
                                           bool signed_,
                                           MemoryOrder order,
                                           bool speculatableNonNull = false) {
    const Field& field = ht.getStruct().fields[fieldIdx];
    bool isAtomicOrShared = order != MemoryOrder::Unordered || ht.isShared();
    bool canSpeculate =
      speculatableNonNull && !isAtomicOrShared && field.mutable_ == Immutable;
    std::string key = "struct_get:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(fieldIdx) + ":" +
                      std::to_string(signed_ ? 1 : 0) + ":" +
                      std::to_string(static_cast<int>(order)) + ":" +
                      std::to_string(canSpeculate ? 1 : 0);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(field.type), {toLLVMType(Type(ht, Nullable))}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.struct_get", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    if (field.type.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    addPackedRangeAttr(fn, field.packedType, signed_);

    if (isAtomicOrShared) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      if (field.mutable_ == Immutable) {
        fn->setMemoryEffects(llvm::MemoryEffects::none());
        if (canSpeculate) {
          fn->addFnAttr(llvm::Attribute::Speculatable);
          fn->addFnAttr(llvm::Attribute::WillReturn);
          fn->addFnAttr(llvm::Attribute::NoUnwind);
        }
      } else {
        fn->addParamAttr(0, llvm::Attribute::ReadOnly);
        fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
      }
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StructGet;
    info.heapType = ht;
    info.fieldIdx = fieldIdx;
    info.signed_ = signed_;
    info.order = order;
    info.resultType = field.type;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStructSetFunc(HeapType ht,
                                           Index fieldIdx,
                                           MemoryOrder order) {
    std::string key = "struct_set:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(fieldIdx) + ":" +
                      std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    const Field& field = ht.getStruct().fields[fieldIdx];
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(Type(ht, Nullable)), toLLVMType(field.type)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.struct_set", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    bool isAtomicOrShared = order != MemoryOrder::Unordered || ht.isShared();
    if (isAtomicOrShared) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->addParamAttr(0, llvm::Attribute::WriteOnly);
      if (field.type.isRef()) {
        fn->addParamAttr(1, llvm::Attribute::ReadNone);
      }
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StructSet;
    info.heapType = ht;
    info.fieldIdx = fieldIdx;
    info.order = order;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- GC Array Opaque Ops ----

  llvm::Function* getOrCreateArrayNewFunc(HeapType ht, bool isWithDefault) {
    std::string key = "array_new:" + std::to_string(ht.getID()) + ":" +
                      (isWithDefault ? "d" : "v");
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    std::vector<llvm::Type*> params;
    if (!isWithDefault) {
      params.push_back(toLLVMType(ht.getArray().element.type));
    }
    params.push_back(llvm::Type::getInt32Ty(ctx));
    Type resTy(ht, NonNullable, Exact);
    auto* fnTy = llvm::FunctionType::get(toLLVMType(resTy), params, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_new", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    if (!ht.isShared()) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addRetAttr(llvm::Attribute::NoAlias);
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayNew;
    info.heapType = ht;
    info.isWithDefault = isWithDefault;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayNewSegFunc(OpaqueOpKind kind,
                                             HeapType ht,
                                             Name segName) {
    std::string key =
      (kind == OpaqueOpKind::ArrayNewData ? "array_new_data:" : "array_new_elem:") +
      std::to_string(ht.getID()) + ":" + segName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type resTy(ht, NonNullable, Exact);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy =
      llvm::FunctionType::get(toLLVMType(resTy), {i32Ty, i32Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      kind == OpaqueOpKind::ArrayNewData ? "__byn.array_new_data"
                                         : "__byn.array_new_elem",
      &llvmMod);
    if (!ht.isShared()) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
    fn->addRetAttr(llvm::Attribute::NoAlias);
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = kind;
    info.heapType = ht;
    info.name = segName;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayNewFixedFunc(HeapType ht, Index count) {
    std::string key = "array_new_fixed:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(count);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    llvm::Type* elemTy = toLLVMType(ht.getArray().element.type);
    std::vector<llvm::Type*> params(count, elemTy);
    Type resTy(ht, NonNullable, Exact);
    auto* fnTy = llvm::FunctionType::get(toLLVMType(resTy), params, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_new_fixed", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    if (!ht.isShared()) {
      fn->addFnAttr(llvm::Attribute::NoSync);
    }
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addRetAttr(llvm::Attribute::NoAlias);
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayNewFixed;
    info.heapType = ht;
    info.fieldIdx = count;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayGetFunc(HeapType ht,
                                          bool signed_,
                                          MemoryOrder order) {
    std::string key = "array_get:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(signed_ ? 1 : 0) + ":" +
                      std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    const Field& elem = ht.getArray().element;
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(elem.type),
      {toLLVMType(Type(ht, Nullable)), llvm::Type::getInt32Ty(ctx)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_get", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    if (elem.type.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    addPackedRangeAttr(fn, elem.packedType, signed_);
    bool isAtomicOrShared = order != MemoryOrder::Unordered || ht.isShared();
    if (isAtomicOrShared) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      if (elem.mutable_ == Immutable) {
        fn->setMemoryEffects(llvm::MemoryEffects::none());
      } else {
        fn->addParamAttr(0, llvm::Attribute::ReadOnly);
        fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
      }
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayGet;
    info.heapType = ht;
    info.signed_ = signed_;
    info.order = order;
    info.resultType = elem.type;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArraySetFunc(HeapType ht, MemoryOrder order) {
    std::string key = "array_set:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    const Field& elem = ht.getArray().element;
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(Type(ht, Nullable)),
       llvm::Type::getInt32Ty(ctx),
       toLLVMType(elem.type)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_set", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    bool isAtomicOrShared = order != MemoryOrder::Unordered || ht.isShared();
    if (isAtomicOrShared) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->addParamAttr(0, llvm::Attribute::WriteOnly);
      if (elem.type.isRef()) {
        fn->addParamAttr(2, llvm::Attribute::ReadNone);
      }
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArraySet;
    info.heapType = ht;
    info.order = order;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayLoadFunc(HeapType ht,
                                           uint8_t bytes,
                                           bool signed_,
                                           Address offset,
                                           Address align,
                                           Type resultType) {
    std::string key = "array_load:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(bytes) + ":" +
                      std::to_string(signed_ ? 1 : 0) + ":" +
                      std::to_string(offset.addr) + ":" +
                      std::to_string(align.addr) + ":" +
                      std::to_string(resultType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resultType),
      {toLLVMType(Type(ht, Nullable)), llvm::Type::getInt32Ty(ctx)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_load", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    if (ht.isShared()) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      if (ht.getArray().element.mutable_ == Immutable) {
        fn->setMemoryEffects(llvm::MemoryEffects::none());
      } else {
        fn->addParamAttr(0, llvm::Attribute::ReadOnly);
        fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
      }
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayLoad;
    info.heapType = ht;
    info.bytes = bytes;
    info.signed_ = signed_;
    info.offset = offset;
    info.align = align;
    info.resultType = resultType;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayStoreFunc(HeapType ht,
                                            uint8_t bytes,
                                            Address offset,
                                            Address align,
                                            Type valueType) {
    std::string key = "array_store:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(bytes) + ":" +
                      std::to_string(offset.addr) + ":" +
                      std::to_string(align.addr) + ":" +
                      std::to_string(valueType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(Type(ht, Nullable)),
       llvm::Type::getInt32Ty(ctx),
       toLLVMType(valueType)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_store", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    if (ht.isShared()) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->addParamAttr(0, llvm::Attribute::WriteOnly);
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayStore;
    info.heapType = ht;
    info.bytes = bytes;
    info.offset = offset;
    info.align = align;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayLenFunc(Shareability share,
                                          bool speculatableNonNull = false) {
    std::string key = "array_len:" + std::to_string(share == Shared ? 1 : 0) +
                      ":" + std::to_string(speculatableNonNull ? 1 : 0);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type argTy(HeapType(HeapType::array).getBasic(share), Nullable);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx), {toLLVMType(argTy)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_len", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    if (speculatableNonNull) {
      fn->addFnAttr(llvm::Attribute::Speculatable);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addFnAttr(llvm::Attribute::NoUnwind);
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayLen;
    info.share = share;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayCopyFunc(HeapType destHT, HeapType srcHT) {
    std::string key = "array_copy:" + std::to_string(destHT.getID()) + ":" +
                      std::to_string(srcHT.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(Type(destHT, Nullable)),
       i32Ty,
       toLLVMType(Type(srcHT, Nullable)),
       i32Ty,
       i32Ty},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_copy", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    fn->addParamAttr(2, noCaptureAttr());
    if (destHT.isShared() || srcHT.isShared()) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->addParamAttr(0, llvm::Attribute::WriteOnly);
      fn->addParamAttr(2, llvm::Attribute::ReadOnly);
      fn->setMemoryEffects(
        llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::ModRef));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayCopy;
    info.heapType = destHT;
    info.secondaryHeapType = srcHT;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayFillFunc(HeapType ht) {
    std::string key = "array_fill:" + std::to_string(ht.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    const Field& elem = ht.getArray().element;
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(Type(ht, Nullable)), i32Ty, toLLVMType(elem.type), i32Ty},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_fill", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    if (ht.isShared()) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->addParamAttr(0, llvm::Attribute::WriteOnly);
      if (elem.type.isRef()) {
        fn->addParamAttr(2, llvm::Attribute::ReadNone);
      }
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayFill;
    info.heapType = ht;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayInitSegFunc(OpaqueOpKind kind,
                                              HeapType ht,
                                              Name segName) {
    std::string key =
      (kind == OpaqueOpKind::ArrayInitData ? "array_init_data:"
                                           : "array_init_elem:") +
      std::to_string(ht.getID()) + ":" + segName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(Type(ht, Nullable)), i32Ty, i32Ty, i32Ty},
      false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      kind == OpaqueOpKind::ArrayInitData ? "__byn.array_init_data"
                                          : "__byn.array_init_elem",
      &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    if (ht.isShared()) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->addParamAttr(0, llvm::Attribute::WriteOnly);
      llvm::MemoryEffects me =
        llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod);
      me |= llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref);
      fn->setMemoryEffects(me);
    }
    OpaqueOpInfo info;
    info.kind = kind;
    info.heapType = ht;
    info.name = segName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- Table Opaque Ops ----

  llvm::Function* getOrCreateTableGetFunc(Name tableName) {
    std::string key = "table_get:" + tableName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Table* tbl = wasmModule->getTable(tableName);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(tbl->type), {toLLVMType(tbl->addressType)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.table_get", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    if (tbl->type.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    fn->setMemoryEffects(
      llvm::MemoryEffects(llvm::MemoryEffects::Location::Other,
                          llvm::ModRefInfo::Ref));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::TableGet;
    info.name = tableName;
    info.resultType = tbl->type;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateTableSetFunc(Name tableName) {
    std::string key = "table_set:" + tableName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Table* tbl = wasmModule->getTable(tableName);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(tbl->addressType), toLLVMType(tbl->type)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.table_set", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    if (tbl->type.isRef()) {
      fn->addParamAttr(1, llvm::Attribute::ReadNone);
    }
    fn->setMemoryEffects(
      llvm::MemoryEffects(llvm::MemoryEffects::Location::Other,
                          llvm::ModRefInfo::Mod));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::TableSet;
    info.name = tableName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateTableSizeFunc(Name tableName) {
    std::string key = "table_size:" + tableName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Table* tbl = wasmModule->getTable(tableName);
    auto* fnTy = llvm::FunctionType::get(toLLVMType(tbl->addressType), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.table_size", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::TableSize;
    info.name = tableName;
    info.resultType = tbl->addressType;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateTableGrowFunc(Name tableName) {
    std::string key = "table_grow:" + tableName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Table* tbl = wasmModule->getTable(tableName);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(tbl->addressType),
      {toLLVMType(tbl->type), toLLVMType(tbl->addressType)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.table_grow", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::TableGrow;
    info.name = tableName;
    info.resultType = tbl->addressType;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateTableFillFunc(Name tableName) {
    std::string key = "table_fill:" + tableName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Table* tbl = wasmModule->getTable(tableName);
    llvm::Type* idxTy = toLLVMType(tbl->addressType);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx), {idxTy, toLLVMType(tbl->type), idxTy}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.table_fill", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    if (tbl->type.isRef()) {
      fn->addParamAttr(1, llvm::Attribute::ReadNone);
    }
    fn->setMemoryEffects(
      llvm::MemoryEffects(llvm::MemoryEffects::Location::Other,
                          llvm::ModRefInfo::Mod));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::TableFill;
    info.name = tableName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateTableCopyFunc(Name destTable, Name srcTable) {
    std::string key =
      "table_copy:" + encodeKeyName(destTable) + ":" + srcTable.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Table* dt = wasmModule->getTable(destTable);
    Table* st = wasmModule->getTable(srcTable);
    llvm::Type* nTy =
      (dt->is64() && st->is64()) ? llvm::Type::getInt64Ty(ctx)
                                 : llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(dt->addressType), toLLVMType(st->addressType), nTy},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.table_copy", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(
      llvm::MemoryEffects(llvm::MemoryEffects::Location::Other,
                          llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::TableCopy;
    info.name = destTable;
    info.secondaryName = srcTable;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateTableInitFunc(Name tableName, Name segName) {
    std::string key =
      "table_init:" + encodeKeyName(tableName) + ":" + segName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Table* tbl = wasmModule->getTable(tableName);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(tbl->addressType), i32Ty, i32Ty},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.table_init", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    llvm::MemoryEffects me(llvm::MemoryEffects::Location::Other,
                           llvm::ModRefInfo::Mod);
    me |= llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref);
    fn->setMemoryEffects(me);
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::TableInit;
    info.name = tableName;
    info.secondaryName = segName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateElemDropFunc(Name segName) {
    std::string key = "elem_drop:" + segName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.elem_drop", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ElemDrop;
    info.name = segName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- String Opaque Ops ----

  llvm::Function* getOrCreateStringConstFunc(Name str) {
    std::string key = "string_const:" + str.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type resTy(HeapType::string, NonNullable);
    auto* fnTy = llvm::FunctionType::get(toLLVMType(resTy), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_const", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringConst;
    info.name = str;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringNewFunc(StringNewOp op,
                                           std::optional<HeapType> arrayHT) {
    std::string key = "string_new:" + std::to_string(static_cast<int>(op)) +
                      ":" + (arrayHT ? std::to_string(arrayHT->getID()) : "cp");
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type resTy(HeapType::string, NonNullable);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    std::vector<llvm::Type*> params;
    if (op == StringNewFromCodePoint) {
      params = {i32Ty};
    } else {
      params = {toLLVMType(Type(*arrayHT, Nullable)), i32Ty, i32Ty};
    }
    auto* fnTy = llvm::FunctionType::get(toLLVMType(resTy), params, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_new", &llvmMod);
    fn->addRetAttr(llvm::Attribute::NonNull);
    if (op == StringNewFromCodePoint) {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->setMemoryEffects(llvm::MemoryEffects::none());
    } else {
      fn->addParamAttr(0, noCaptureAttr());
      if (arrayHT->isShared()) {
        fn->setMemoryEffects(llvm::MemoryEffects::unknown());
      } else {
        fn->addFnAttr(llvm::Attribute::NoSync);
        fn->addParamAttr(0, llvm::Attribute::ReadOnly);
        fn->setMemoryEffects(
          llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
      }
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringNew;
    info.stringNewOp = op;
    if (arrayHT) {
      info.heapType = *arrayHT;
    }
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringMeasureFunc(StringMeasureOp op,
                                               Shareability share,
                                               bool speculatableNonNull = false) {
    std::string key = "string_measure:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(static_cast<int>(share)) + ":" +
                      std::to_string(speculatableNonNull ? 1 : 0);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx),
      {toLLVMType(Type(HeapTypes::ext.getBasic(share), Nullable))},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_measure", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    if (speculatableNonNull) {
      // Only WTF16 length is O(1); UTF-8 measurement is O(N) and too expensive
      // to speculate unconditionally in SimplifyCFG.
      if (op == StringMeasureWTF16) {
        fn->addFnAttr(llvm::Attribute::Speculatable);
      }
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addFnAttr(llvm::Attribute::NoUnwind);
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringMeasure;
    info.stringMeasureOp = op;
    info.share = share;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringEncodeFunc(StringEncodeOp op,
                                              HeapType arrayHT,
                                              Shareability strShare) {
    std::string key = "string_encode:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(arrayHT.getID()) + ":" +
                      std::to_string(static_cast<int>(strShare));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx),
      {toLLVMType(Type(HeapTypes::ext.getBasic(strShare), Nullable)),
       toLLVMType(Type(arrayHT, Nullable)),
       llvm::Type::getInt32Ty(ctx)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_encode", &llvmMod);
    fn->addParamAttr(0, noCaptureAttr());
    fn->addParamAttr(1, noCaptureAttr());
    if (arrayHT.isShared()) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->addParamAttr(0, llvm::Attribute::ReadNone);
      fn->addParamAttr(1, llvm::Attribute::WriteOnly);
      fn->setMemoryEffects(
        llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringEncode;
    info.stringEncodeOp = op;
    info.heapType = arrayHT;
    info.share = strShare;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringConcatFunc(Shareability share) {
    std::string key =
      "string_concat:" + std::to_string(static_cast<int>(share));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type extNull(HeapTypes::ext.getBasic(share), Nullable);
    Type strNonNull(HeapType::string, NonNullable);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(strNonNull), {toLLVMType(extNull), toLLVMType(extNull)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_concat", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->addParamAttr(1, noCaptureAttr());
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringConcat;
    info.share = share;
    info.resultType = strNonNull;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringEqFunc(StringEqOp op,
                                          Shareability share,
                                          bool nonTrapping = false) {
    std::string key = "string_eq:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(static_cast<int>(share)) + ":" +
                      std::to_string(nonTrapping ? 1 : 0);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type extNull(HeapTypes::ext.getBasic(share), Nullable);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx),
      {toLLVMType(extNull), toLLVMType(extNull)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_eq", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->addParamAttr(1, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    if (nonTrapping) {
      // Intentionally omit Speculatable: string.eq / string.compare are O(N)
      // and too expensive for SimplifyCFG to hoist unconditionally.
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
    }
    if (op == StringEqEqual) {
      llvm::AttrBuilder ab(ctx);
      ab.addRangeAttr(
        llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 2)));
      fn->addRetAttrs(ab);
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringEq;
    info.stringEqOp = op;
    info.share = share;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringTestFunc(Shareability share) {
    std::string key = "string_test:" + std::to_string(static_cast<int>(share));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx),
      {toLLVMType(Type(HeapTypes::ext.getBasic(share), Nullable))},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_test", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    // Intentionally omit Speculatable: string.test is a runtime type check
    // (like ref.test) and too expensive for SimplifyCFG to hoist
    // unconditionally.
    fn->addParamAttr(0, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    llvm::AttrBuilder ab(ctx);
    ab.addRangeAttr(llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 2)));
    fn->addRetAttrs(ab);
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringTest;
    info.share = share;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringWTF16GetFunc(Shareability share) {
    std::string key =
      "string_wtf16_get:" + std::to_string(static_cast<int>(share));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      i32Ty,
      {toLLVMType(Type(HeapTypes::ext.getBasic(share), Nullable)), i32Ty},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_wtf16_get", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    llvm::AttrBuilder ab(ctx);
    ab.addRangeAttr(
      llvm::ConstantRange(llvm::APInt(32, 0), llvm::APInt(32, 65536)));
    fn->addRetAttrs(ab);
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringWTF16Get;
    info.share = share;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStringSliceWTFFunc(Shareability share) {
    std::string key =
      "string_slice_wtf:" + std::to_string(static_cast<int>(share));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    Type extNull(HeapTypes::ext.getBasic(share), Nullable);
    Type strNonNull(HeapType::string, NonNullable);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(strNonNull), {toLLVMType(extNull), i32Ty, i32Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.string_slice_wtf", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addParamAttr(0, noCaptureAttr());
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StringSliceWTF;
    info.share = share;
    info.resultType = strNonNull;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- SIMD Opaque Ops ----

  llvm::Function* getOrCreateSIMDUnaryFunc(UnaryOp op, Type srcTy, Type resTy) {
    std::string key = "simd_unary:" + std::to_string(static_cast<int>(op));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy =
      llvm::FunctionType::get(toLLVMType(resTy), {toLLVMType(srcTy)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_unary", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDUnary;
    info.unaryOp = op;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function*
  getOrCreateSIMDBinaryFunc(BinaryOp op, Type lhsTy, Type rhsTy, Type resTy) {
    std::string key = "simd_binary:" + std::to_string(static_cast<int>(op));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resTy), {toLLVMType(lhsTy), toLLVMType(rhsTy)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_binary", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDBinary;
    info.binaryOp = op;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateSIMDTernaryFunc(SIMDTernaryOp op) {
    std::string key = "simd_ternary:" + std::to_string(static_cast<int>(op));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    llvm::Type* v128Ty = toLLVMType(Type::v128);
    auto* fnTy =
      llvm::FunctionType::get(v128Ty, {v128Ty, v128Ty, v128Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_ternary", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDTernary;
    info.simdTernaryOp = op;
    info.resultType = Type::v128;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateSIMDShiftFunc(SIMDShiftOp op) {
    std::string key = "simd_shift:" + std::to_string(static_cast<int>(op));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    llvm::Type* v128Ty = toLLVMType(Type::v128);
    auto* fnTy = llvm::FunctionType::get(
      v128Ty, {v128Ty, llvm::Type::getInt32Ty(ctx)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_shift", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDShift;
    info.simdShiftOp = op;
    info.resultType = Type::v128;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function*
  getOrCreateSIMDExtractFunc(SIMDExtractOp op, uint8_t laneIdx, Type resTy) {
    std::string key = "simd_extract:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(laneIdx);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resTy), {toLLVMType(Type::v128)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_extract", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDExtract;
    info.simdExtractOp = op;
    info.laneIdx = laneIdx;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function*
  getOrCreateSIMDReplaceFunc(SIMDReplaceOp op, uint8_t laneIdx, Type valTy) {
    std::string key = "simd_replace:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(laneIdx);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    llvm::Type* v128Ty = toLLVMType(Type::v128);
    auto* fnTy =
      llvm::FunctionType::get(v128Ty, {v128Ty, toLLVMType(valTy)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_replace", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDReplace;
    info.simdReplaceOp = op;
    info.laneIdx = laneIdx;
    info.resultType = Type::v128;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateSIMDLoadFunc(SIMDLoadOp op,
                                          Address offset,
                                          Address align,
                                          Name memName) {
    std::string key = "simd_load:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(offset.addr) + ":" +
                      std::to_string(align.addr) + ":" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(Type::v128), {toLLVMType(m->addressType)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_load", &llvmMod);
    if (m->shared) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->setMemoryEffects(
        llvm::MemoryEffects(llvm::MemoryEffects::Location::Other,
                            llvm::ModRefInfo::Ref));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDLoad;
    info.simdLoadOp = op;
    info.offset = offset;
    info.align = align;
    info.name = memName;
    info.resultType = Type::v128;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateSIMDLoadStoreLaneFunc(SIMDLoadStoreLaneOp op,
                                                   Address offset,
                                                   Address align,
                                                   uint8_t laneIdx,
                                                   Name memName,
                                                   bool isStore) {
    std::string key = "simd_lane:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(offset.addr) + ":" +
                      std::to_string(align.addr) + ":" +
                      std::to_string(laneIdx) + ":" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    llvm::Type* v128Ty = toLLVMType(Type::v128);
    llvm::Type* retTy = isStore ? llvm::Type::getVoidTy(ctx) : v128Ty;
    auto* fnTy = llvm::FunctionType::get(
      retTy, {toLLVMType(m->addressType), v128Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.simd_lane", &llvmMod);
    if (m->shared) {
      fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    } else {
      fn->addFnAttr(llvm::Attribute::NoSync);
      fn->setMemoryEffects(llvm::MemoryEffects(
        llvm::MemoryEffects::Location::Other,
        isStore ? llvm::ModRefInfo::Mod : llvm::ModRefInfo::Ref));
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SIMDLoadStoreLane;
    info.simdLoadStoreLaneOp = op;
    info.offset = offset;
    info.align = align;
    info.laneIdx = laneIdx;
    info.name = memName;
    info.resultType = isStore ? Type::none : Type::v128;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- Atomic & Shared Linear Memory Opaque Ops ----

  llvm::Function* getOrCreateSharedMemLoadFunc(uint8_t bytes,
                                               bool signed_,
                                               Address offset,
                                               Address align,
                                               MemoryOrder order,
                                               Type resTy,
                                               Name memName) {
    std::string key = "shared_load:" + std::to_string(bytes) + ":" +
                      std::to_string(signed_ ? 1 : 0) + ":" +
                      std::to_string(offset.addr) + ":" +
                      std::to_string(align.addr) + ":" +
                      std::to_string(static_cast<int>(order)) + ":" +
                      std::to_string(resTy.getID()) + ":" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resTy), {toLLVMType(m->addressType)}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.atomic_load", &llvmMod);
    // Omit NoSync & use unknown memory effects for shared/atomic ordering.
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SharedMemLoad;
    info.bytes = bytes;
    info.signed_ = signed_;
    info.offset = offset;
    info.align = align;
    info.order = order;
    info.name = memName;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateSharedMemStoreFunc(uint8_t bytes,
                                                Address offset,
                                                Address align,
                                                MemoryOrder order,
                                                Type valTy,
                                                Name memName) {
    std::string key = "shared_store:" + std::to_string(bytes) + ":" +
                      std::to_string(offset.addr) + ":" +
                      std::to_string(align.addr) + ":" +
                      std::to_string(static_cast<int>(order)) + ":" +
                      std::to_string(valTy.getID()) + ":" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getVoidTy(ctx),
      {toLLVMType(m->addressType), toLLVMType(valTy)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.atomic_store", &llvmMod);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::SharedMemStore;
    info.bytes = bytes;
    info.offset = offset;
    info.align = align;
    info.order = order;
    info.targetType = valTy;
    info.name = memName;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateAtomicRMWFunc(AtomicRMWOp op,
                                           uint8_t bytes,
                                           Address offset,
                                           MemoryOrder order,
                                           Type resTy,
                                           Name memName) {
    std::string key = "atomic_rmw:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(bytes) + ":" +
                      std::to_string(offset.addr) + ":" +
                      std::to_string(static_cast<int>(order)) + ":" +
                      std::to_string(resTy.getID()) + ":" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    llvm::Type* valTy = toLLVMType(resTy);
    auto* fnTy = llvm::FunctionType::get(
      valTy, {toLLVMType(m->addressType), valTy}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.atomic_rmw", &llvmMod);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::AtomicRMW;
    info.atomicRMWOp = op;
    info.bytes = bytes;
    info.offset = offset;
    info.order = order;
    info.name = memName;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateAtomicCmpxchgFunc(uint8_t bytes,
                                               Address offset,
                                               MemoryOrder order,
                                               Type resTy,
                                               Name memName) {
    std::string key = "atomic_cmpxchg:" + std::to_string(bytes) + ":" +
                      std::to_string(offset.addr) + ":" +
                      std::to_string(static_cast<int>(order)) + ":" +
                      std::to_string(resTy.getID()) + ":" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    llvm::Type* valTy = toLLVMType(resTy);
    auto* fnTy = llvm::FunctionType::get(
      valTy, {toLLVMType(m->addressType), valTy, valTy}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.atomic_cmpxchg", &llvmMod);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::AtomicCmpxchg;
    info.bytes = bytes;
    info.offset = offset;
    info.order = order;
    info.name = memName;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateAtomicWaitFunc(Address offset,
                                            Type expectedTy,
                                            Name memName) {
    std::string key = "atomic_wait:" + std::to_string(offset.addr) + ":" +
                      std::to_string(expectedTy.getID()) + ":" +
                      memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    auto* fnTy = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(ctx),
      {toLLVMType(m->addressType),
       toLLVMType(expectedTy),
       llvm::Type::getInt64Ty(ctx)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.atomic_wait", &llvmMod);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::AtomicWait;
    info.offset = offset;
    info.targetType = expectedTy;
    info.name = memName;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateAtomicNotifyFunc(Address offset, Name memName) {
    std::string key =
      "atomic_notify:" + std::to_string(offset.addr) + ":" + memName.toString();
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Memory* m = wasmModule->getMemory(memName);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy =
      llvm::FunctionType::get(i32Ty, {toLLVMType(m->addressType), i32Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.atomic_notify", &llvmMod);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::AtomicNotify;
    info.offset = offset;
    info.name = memName;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateAtomicFenceFunc(MemoryOrder order) {
    std::string key = "atomic_fence:" + std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.atomic_fence", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::AtomicFence;
    info.order = order;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreatePauseFunc() {
    std::string key = "pause";
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.pause", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::Pause;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- Shared-Everything GC Atomic & Waitqueue Opaque Ops ----

  llvm::Function* getOrCreateStructRMWFunc(AtomicRMWOp op,
                                           HeapType ht,
                                           Index fieldIdx,
                                           MemoryOrder order) {
    std::string key = "struct_rmw:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(ht.getID()) + ":" +
                      std::to_string(fieldIdx) + ":" +
                      std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type fieldTy = ht.getStruct().fields[fieldIdx].type;
    llvm::Type* lvTy = toLLVMType(fieldTy);
    auto* fnTy = llvm::FunctionType::get(
      lvTy, {toLLVMType(Type(ht, Nullable)), lvTy}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.struct_rmw", &llvmMod);
    if (fieldTy.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StructRMW;
    info.atomicRMWOp = op;
    info.heapType = ht;
    info.fieldIdx = fieldIdx;
    info.order = order;
    info.resultType = fieldTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function*
  getOrCreateStructCmpxchgFunc(HeapType ht, Index fieldIdx, MemoryOrder order) {
    std::string key = "struct_cmpxchg:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(fieldIdx) + ":" +
                      std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type fieldTy = ht.getStruct().fields[fieldIdx].type;
    llvm::Type* lvTy = toLLVMType(fieldTy);
    auto* fnTy = llvm::FunctionType::get(
      lvTy, {toLLVMType(Type(ht, Nullable)), lvTy, lvTy}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.struct_cmpxchg", &llvmMod);
    if (fieldTy.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StructCmpxchg;
    info.heapType = ht;
    info.fieldIdx = fieldIdx;
    info.order = order;
    info.resultType = fieldTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateStructWaitFunc(HeapType ht, Index fieldIdx) {
    std::string key = "struct_wait:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(fieldIdx);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type fieldTy = ht.getStruct().fields[fieldIdx].type;
    Type expectedTy = fieldTy.isRef()
                        ? Type(HeapTypes::eq.getBasic(Shared), Nullable)
                        : fieldTy;
    Type wqTy(HeapTypes::sharedWaitqueue, Nullable);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      i32Ty,
      {toLLVMType(Type(ht, Nullable)),
       toLLVMType(wqTy),
       toLLVMType(expectedTy),
       llvm::Type::getInt64Ty(ctx)},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.struct_wait", &llvmMod);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::StructWait;
    info.heapType = ht;
    info.fieldIdx = fieldIdx;
    info.targetType = expectedTy;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateWaitqueueNewFunc() {
    std::string key = "waitqueue_new";
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type resTy(HeapTypes::sharedWaitqueue, NonNullable);
    auto* fnTy = llvm::FunctionType::get(toLLVMType(resTy), false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.waitqueue_new", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addRetAttr(llvm::Attribute::NoAlias);
    fn->addRetAttr(llvm::Attribute::NonNull);
    fn->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::WaitqueueNew;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateWaitqueueNotifyFunc() {
    std::string key = "waitqueue_notify";
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type wqTy(HeapTypes::sharedWaitqueue, Nullable);
    auto* i32Ty = llvm::Type::getInt32Ty(ctx);
    auto* fnTy =
      llvm::FunctionType::get(i32Ty, {toLLVMType(wqTy), i32Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.waitqueue_notify", &llvmMod);
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::WaitqueueNotify;
    info.resultType = Type::i32;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreatePublishFunc(Type refTy) {
    std::string key = "publish:" + std::to_string(refTy.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    llvm::Type* ptrTy = toLLVMType(refTy);
    auto* fnTy = llvm::FunctionType::get(ptrTy, {ptrTy}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.publish", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    if (refTy.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::Publish;
    info.resultType = refTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function*
  getOrCreateArrayRMWFunc(AtomicRMWOp op, HeapType ht, MemoryOrder order) {
    std::string key = "array_rmw:" + std::to_string(static_cast<int>(op)) +
                      ":" + std::to_string(ht.getID()) + ":" +
                      std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type elemTy = ht.getArray().element.type;
    llvm::Type* lvTy = toLLVMType(elemTy);
    auto* fnTy = llvm::FunctionType::get(
      lvTy,
      {toLLVMType(Type(ht, Nullable)), llvm::Type::getInt32Ty(ctx), lvTy},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_rmw", &llvmMod);
    if (elemTy.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayRMW;
    info.atomicRMWOp = op;
    info.heapType = ht;
    info.order = order;
    info.resultType = elemTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateArrayCmpxchgFunc(HeapType ht, MemoryOrder order) {
    std::string key = "array_cmpxchg:" + std::to_string(ht.getID()) + ":" +
                      std::to_string(static_cast<int>(order));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type elemTy = ht.getArray().element.type;
    llvm::Type* lvTy = toLLVMType(elemTy);
    auto* fnTy = llvm::FunctionType::get(
      lvTy,
      {toLLVMType(Type(ht, Nullable)), llvm::Type::getInt32Ty(ctx), lvTy, lvTy},
      false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.array_cmpxchg", &llvmMod);
    if (elemTy.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    fn->setMemoryEffects(llvm::MemoryEffects::unknown());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::ArrayCmpxchg;
    info.heapType = ht;
    info.order = order;
    info.resultType = elemTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- Wide Arithmetic Opaque Ops ----

  llvm::Function* getOrCreateWideIntAddSubFunc(WideIntAddSubOp op) {
    std::string key = "wide_addsub:" + std::to_string(static_cast<int>(op));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type resTy({Type::i64, Type::i64});
    auto* i64Ty = llvm::Type::getInt64Ty(ctx);
    auto* fnTy = llvm::FunctionType::get(
      toLLVMType(resTy), {i64Ty, i64Ty, i64Ty, i64Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.wide_addsub", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::WideIntAddSub;
    info.wideIntAddSubOp = op;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateWideIntMulFunc(WideIntMulOp op) {
    std::string key = "wide_mul:" + std::to_string(static_cast<int>(op));
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type resTy({Type::i64, Type::i64});
    auto* i64Ty = llvm::Type::getInt64Ty(ctx);
    auto* fnTy =
      llvm::FunctionType::get(toLLVMType(resTy), {i64Ty, i64Ty}, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.wide_mul", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    fn->addFnAttr(llvm::Attribute::Speculatable);
    fn->setMemoryEffects(llvm::MemoryEffects::none());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::WideIntMul;
    info.wideIntMulOp = op;
    info.resultType = resTy;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  // ---- Sub-Region Boundary Opaque Ops (for TryTable Region Optimization) ----

  llvm::GlobalVariable* getOrCreateRegionLocalGlobal(Index localIdx) {
    if (auto it = localToRegionGlobal.find(localIdx);
        it != localToRegionGlobal.end()) {
      return it->second;
    }
    Type lt = wasmFunc->getLocalType(localIdx);
    llvm::Type* ty = toLLVMType(lt);
    assert(ty);
    auto* gv = new llvm::GlobalVariable(llvmMod,
                                        ty,
                                        /*isConstant=*/false,
                                        llvm::GlobalValue::ExternalLinkage,
                                        /*Initializer=*/nullptr,
                                        "__byn.rloc." + std::to_string(localIdx),
                                        /*InsertBefore=*/nullptr,
                                        llvm::GlobalValue::NotThreadLocal,
                                        kGlobalAddrSpace);
    localToRegionGlobal[localIdx] = gv;
    regionLocalGlobals[gv] = localIdx;
    return gv;
  }

  llvm::Function* getOrCreateRegionLocalGetFunc(Index localIdx) {
    std::string key = "rloc_get:" + std::to_string(localIdx);
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    Type lt = wasmFunc->getLocalType(localIdx);
    auto* fnTy = llvm::FunctionType::get(toLLVMType(lt), false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      "__byn.rloc_get." + std::to_string(localIdx),
      &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->addFnAttr(llvm::Attribute::WillReturn);
    // Intentionally omit Speculatable: this local is non-defaultable and not
    // structurally assigned before the region, so LLVM must not hoist reads
    // above its initializing local.set.
    fn->setMemoryEffects(llvm::MemoryEffects::readOnly());
    if (lt.isNonNullableRef()) {
      fn->addRetAttr(llvm::Attribute::NonNull);
    }
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RegionLocalGet;
    info.fieldIdx = localIdx;
    info.resultType = lt;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRegionBrFunc(Name label, Type branchType) {
    std::string key = "region_br:" + label.toString() + ":" +
                      std::to_string(branchType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    std::vector<llvm::Type*> params;
    if (branchType.isTuple()) {
      for (Type elem : branchType) {
        params.push_back(toLLVMType(elem));
      }
    } else if (branchType.isConcrete()) {
      params.push_back(toLLVMType(branchType));
    }
    auto* fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), params, false);
    auto* fn = llvm::Function::Create(
      fnTy,
      llvm::Function::ExternalLinkage,
      "__byn.region_br." + label.toString(),
      &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoReturn);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    // ReadOnly keeps preceding stores to memory/globals/region locals live
    // before branching out of the region.
    fn->setMemoryEffects(llvm::MemoryEffects::readOnly());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RegionBr;
    info.name = label;
    info.targetType = branchType;
    info.resultType = Type::unreachable;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }

  llvm::Function* getOrCreateRegionFuncReturnFunc(Type retType) {
    std::string key = "region_func_ret:" + std::to_string(retType.getID());
    if (auto it = namedOpaqueFuncs.find(key); it != namedOpaqueFuncs.end()) {
      return it->second;
    }
    std::vector<llvm::Type*> params;
    if (retType.isTuple()) {
      for (Type elem : retType) {
        params.push_back(toLLVMType(elem));
      }
    } else if (retType.isConcrete()) {
      params.push_back(toLLVMType(retType));
    }
    auto* fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), params, false);
    auto* fn = llvm::Function::Create(
      fnTy, llvm::Function::ExternalLinkage, "__byn.region_ret", &llvmMod);
    fn->addFnAttr(llvm::Attribute::NoReturn);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::NoSync);
    fn->setMemoryEffects(llvm::MemoryEffects::readOnly());
    OpaqueOpInfo info;
    info.kind = OpaqueOpKind::RegionFuncReturn;
    info.targetType = retType;
    info.resultType = Type::unreachable;
    namedOpaqueFuncs[key] = fn;
    opaqueOps[fn] = info;
    return fn;
  }
};

// Returns true if |expr| (and its children) uses only ops supported by the
// LLVM bridge.
bool canLowerExpression(const LLVMState& state, Expression* expr);

// Stage 1: Lower Binaryen IR for a function (or state.region) into LLVM IR.
bool lowerBinaryenToLLVM(LLVMState& state);

// Stage 2: Run mem2reg and LLVM 22's optimization pipeline on state.llvmFunc.
// If |outAnnotations| is non-null, infers function-level annotations from the
// optimized LLVM IR even when the IR itself was unchanged.
bool optimizeLLVMFunction(LLVMState& state,
                          InferredAnnotations* outAnnotations = nullptr);

// Stage 3: Lift the optimized LLVM IR back to Binaryen IR via Relooper.
bool liftLLVMToBinaryen(LLVMState& state);

} // namespace wasm::LLVMBridge

#endif // wasm_passes_llvm_state_h
