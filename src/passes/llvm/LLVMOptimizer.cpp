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
// Runs LLVM 22's New Pass Manager (mem2reg + curated Wasm-tuned middle-end
// pipeline) on a lowered LLVM function.
//

#include "passes/llvm/LLVMState.h"

#include <memory>
#include <mutex>
#include <string>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/MemorySSAUpdater.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Scalar/JumpThreading.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"

namespace wasm::LLVMBridge {

namespace {

void ensureWebAssemblyTargetInitialized() {
  static std::once_flag flag;
  std::call_once(flag, []() {
    LLVMInitializeWebAssemblyTargetInfo();
    LLVMInitializeWebAssemblyTarget();
    LLVMInitializeWebAssemblyTargetMC();
  });
}

std::string buildFeatureString(FeatureSet features) {
  std::string out;
  auto add = [&](const char* feat) {
    if (!out.empty()) {
      out += ',';
    }
    out += feat;
  };
  if (features.hasSignExt()) {
    add("+sign-ext");
  }
  if (features.hasMutableGlobals()) {
    add("+mutable-globals");
  }
  if (features.hasTruncSat()) {
    add("+nontrapping-fptoint");
  }
  if (features.hasBulkMemory()) {
    add("+bulk-memory");
  }
  if (features.hasSIMD()) {
    add("+simd128");
  }
  if (features.hasRelaxedSIMD()) {
    add("+relaxed-simd");
  }
  if (features.hasMultivalue()) {
    add("+multivalue");
  }
  if (features.hasTailCall()) {
    add("+tail-call");
  }
  if (features.hasAtomics()) {
    add("+atomics");
  }
  if (features.hasReferenceTypes()) {
    add("+reference-types");
  }
  if (features.hasWideArithmetic()) {
    add("+wide-arithmetic");
  }
  return out;
}

bool shouldShrink(const PassOptions& options) {
  bool shrink = options.shrinkLevel > 0;
  if (auto it = options.arguments.find("llvm-opt-level");
      it != options.arguments.end()) {
    if (it->second == "Os" || it->second == "Oz") {
      shrink = true;
    } else if (it->second == "O1" || it->second == "O2" || it->second == "O3") {
      shrink = false;
    }
  }
  return shrink;
}

std::string getDefaultPipeline(const PassOptions& options,
                               FeatureSet features) {
  if (auto it = options.arguments.find("llvm-passes");
      it != options.arguments.end() && !it->second.empty()) {
    return it->second;
  }

  bool shrink = shouldShrink(options);

  // Curated middle-end pipeline tuned for Wasm:
  //  * Always uses no-switch-to-lookup so LLVM never fabricates constant
  //    lookup-table arrays in linear memory.
  //  * Uses byn-jump-threading (BBDupThreshold=1) instead of default
  //    jump-threading (BBDupThreshold=6) so empty/single-compare merge blocks
  //    still thread without cloning opaque calls or tangling CFGs for Relooper.
  //  * Deliberately omits loop-rotate: rotating top-tested loops duplicates
  //    loop-header conditions (e.g. virtual `call_ref` iterator checks,
  //    `array.len`, `struct.get`), inflating Wasm code size without clear
  //    runtime wins — Wasm VMs (such as V8 Turboshaft's LoopPeeling) can peel
  //    or rotate hot loops at JIT time without download-size overhead for cold
  //    code. By contrast, LICM and GVN are kept because Binaryen has
  //    whole-program GlobalEffects and --traps-never-happen that VMs lack.
  //  * Skips LoopVectorize / SLPVectorize in Phase 1 (opt-in later).
  //  * Respects shrinkLevel for loop unrolling.
  //  * Ends with unreachableblockelim so Relooper never sees dead blocks.
  std::string loopPasses = "indvars,loop-deletion";
  if (!shrink) {
    loopPasses += ",loop-unroll-full";
  }
  if (features.hasBulkMemory()) {
    loopPasses += ",loop-idiom";
  }

  std::string gcOpt = features.hasGC() ? "byn-gc-opt," : "";
  std::string pipeline =
    "simplifycfg<no-switch-to-lookup>,"
    "sroa,"
    "early-cse<memssa>," +
    gcOpt +
    "byn-jump-threading,"
    "correlated-propagation,"
    "simplifycfg<no-switch-to-lookup>,"
    "instcombine<no-verify-fixpoint>,"
    "aggressive-instcombine,"
    "reassociate,"
    "constraint-elimination,"
    "loop-mssa(loop-instsimplify,loop-simplifycfg,"
    "licm<allowspeculation>,"
    "simple-loop-unswitch),"
    "simplifycfg<no-switch-to-lookup>,"
    "instcombine<no-verify-fixpoint>,"
    "loop(" +
    loopPasses +
    "),"
    "sroa," +
    gcOpt +
    "gvn,"
    "sccp,"
    "bdce,"
    "instcombine<no-verify-fixpoint>,"
    "byn-jump-threading,"
    "correlated-propagation,"
    "adce,";
  if (features.hasBulkMemory()) {
    pipeline += "memcpyopt,";
  }
  pipeline +=
    "dse,"
    "loop-mssa(licm<allowspeculation>),"
    "simplifycfg<no-switch-to-lookup;hoist-common-insts;sink-common-insts>,"
    "instcombine<no-verify-fixpoint>,"
    "unreachableblockelim";
  return pipeline;
}

// Lightweight WasmGC value-forwarding and allocation-folding pass.
// Because WasmGC operations are modeled as opaque @__byn.* calls, standard LLVM
// passes cannot forward values through struct.new/struct.set/array.new or fold
// exact ref.test/ref.cast. Doing this inside LLVM lets InstCombine, GVN, SCCP,
// LICM, and ADCE cascade on the revealed values.
//
// This pass is deliberately kept minimal. More elaborate GC optimizations were
// prototyped and omitted because their measured benefit on real WasmGC binaries
// (after Binaryen -O3) was very small relative to their complexity:
//  * Cross-branch / loop MemoryPhi forwarding for struct.get: adds substantial
//    dominance/cycle/packed-field complexity, produces no measurable runtime
//    gain in V8, and tends to grow Wasm code size by introducing PHI copies on
//    predecessor edges when the struct escapes and its struct.sets remain.
//  * ArrayGet forwarding (array.new / array.new_fixed / array.set -> array.get)
//    and GC dead-store / write-only-allocation elimination: Binaryen's own GC
//    passes (e.g. Heap2Local, MultiHeap2Local, HeapStoreOptimization) already
//    handle most non-escaping allocations and init overwrites, leaving very
//    small post--O3 gains (<0.05% code size, within noise at runtime).
class WasmGCOptPass : public llvm::PassInfoMixin<WasmGCOptPass> {
  const LLVMState& state;

  const OpaqueOpInfo* getOpaqueInfo(const llvm::Value* v) const {
    auto* call = llvm::dyn_cast<llvm::CallInst>(v);
    if (!call) {
      return nullptr;
    }
    auto* callee = call->getCalledFunction();
    if (!callee) {
      return nullptr;
    }
    auto it = state.opaqueOps.find(callee);
    return it != state.opaqueOps.end() ? &it->second : nullptr;
  }

  static bool isExactNonNullAlloc(OpaqueOpKind kind) {
    return kind == OpaqueOpKind::StructNew || kind == OpaqueOpKind::ArrayNew ||
           kind == OpaqueOpKind::ArrayNewData ||
           kind == OpaqueOpKind::ArrayNewElem ||
           kind == OpaqueOpKind::ArrayNewFixed || kind == OpaqueOpKind::RefI31;
  }

  static bool isNonNullProducer(OpaqueOpKind kind) {
    return isExactNonNullAlloc(kind) || kind == OpaqueOpKind::RefFunc ||
           kind == OpaqueOpKind::StringConst;
  }

  static bool isRemovableAlloc(const OpaqueOpInfo& info) {
    return (info.kind == OpaqueOpKind::StructNew && !info.hasDesc) ||
           info.kind == OpaqueOpKind::ArrayNew ||
           info.kind == OpaqueOpKind::ArrayNewFixed;
  }

  static bool clobberPrecedesDef(const llvm::MemorySSA& MSSA,
                                 const llvm::DominatorTree& DT,
                                 const llvm::MemoryAccess* clobber,
                                 const llvm::Instruction* defInst) {
    if (!clobber || MSSA.isLiveOnEntryDef(clobber)) {
      return true;
    }
    if (auto* mp = llvm::dyn_cast<llvm::MemoryPhi>(clobber)) {
      return mp->getBlock() == defInst->getParent() ||
             DT.properlyDominates(mp->getBlock(), defInst->getParent());
    }
    if (auto* md = llvm::dyn_cast<llvm::MemoryDef>(clobber)) {
      const llvm::Instruction* ci = md->getMemoryInst();
      if (!ci) {
        return false;
      }
      if (ci == defInst) {
        return true;
      }
      if (ci->getParent() == defInst->getParent()) {
        return ci->comesBefore(defInst);
      }
      return DT.properlyDominates(ci->getParent(), defInst->getParent());
    }
    return false;
  }

  static llvm::Value* castPackedFieldValue(llvm::Instruction* insertBefore,
                                           llvm::Value* val,
                                           const Field& field,
                                           bool signed_) {
    if (field.packedType == Field::NotPacked) {
      return val;
    }
    unsigned bits = field.packedType == Field::i8 ? 8 : 16;
    llvm::IRBuilder<> builder(insertBefore);
    llvm::Value* tr = builder.CreateTrunc(val, builder.getIntNTy(bits));
    return signed_ ? builder.CreateSExt(tr, builder.getInt32Ty())
                   : builder.CreateZExt(tr, builder.getInt32Ty());
  }

public:
  explicit WasmGCOptPass(const LLVMState& state) : state(state) {}

  llvm::PreservedAnalyses run(llvm::Function& F,
                              llvm::FunctionAnalysisManager& FAM) {
    if (!state.wasmModule->features.hasGC() || state.opaqueOps.empty()) {
      return llvm::PreservedAnalyses::all();
    }

    auto& DT = FAM.getResult<llvm::DominatorTreeAnalysis>(F);
    auto& MSSA = FAM.getResult<llvm::MemorySSAAnalysis>(F).getMSSA();
    llvm::MemorySSAUpdater MSSAU(&MSSA);
    auto* i32Ty = llvm::Type::getInt32Ty(F.getContext());
    bool changed = false;

    for (auto* node : llvm::depth_first(DT.getRootNode())) {
      llvm::BasicBlock* bb = node->getBlock();
      for (auto it = bb->begin(), end = bb->end(); it != end;) {
        llvm::Instruction& inst = *it++;
        auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (!call) {
          continue;
        }
        const OpaqueOpInfo* info = getOpaqueInfo(call);
        if (!info) {
          continue;
        }

        llvm::Value* replacement = nullptr;

        switch (info->kind) {
          case OpaqueOpKind::StructGet: {
            if (info->order != MemoryOrder::Unordered ||
                info->heapType.isShared()) {
              break;
            }
            llvm::Value* ptr = call->getArgOperand(0);
            const Field& getField =
              info->heapType.getStruct().fields[info->fieldIdx];

            // 1) struct.get(struct.new(...), k) -> field k (always for
            // immutable fields; for mutable fields when MSSA proves no
            // intervening clobber).
            if (const OpaqueOpInfo* srcInfo = getOpaqueInfo(ptr);
                srcInfo && srcInfo->kind == OpaqueOpKind::StructNew &&
                !srcInfo->heapType.isShared() &&
                info->fieldIdx < srcInfo->heapType.getStruct().fields.size() &&
                HeapType::isSubType(srcInfo->heapType, info->heapType)) {
              auto* allocCall = llvm::cast<llvm::CallInst>(ptr);
              const Field& allocField =
                srcInfo->heapType.getStruct().fields[info->fieldIdx];
              bool safe = allocField.mutable_ == Immutable;
              if (!safe) {
                if (auto* getMA = MSSA.getMemoryAccess(call)) {
                  auto* clobber =
                    MSSA.getWalker()->getClobberingMemoryAccess(getMA);
                  safe = clobberPrecedesDef(MSSA, DT, clobber, allocCall);
                }
              }
              if (safe) {
                llvm::Value* raw =
                  srcInfo->isWithDefault
                    ? static_cast<llvm::Value*>(
                        llvm::Constant::getNullValue(call->getType()))
                    : allocCall->getArgOperand(info->fieldIdx);
                if (raw->getType() == call->getType()) {
                  replacement =
                    srcInfo->isWithDefault
                      ? raw
                      : castPackedFieldValue(
                          call, raw, allocField, info->signed_);
                }
              }
              if (replacement) {
                break;
              }
            }

            // 2) struct.set(p, k, v) -> dominated struct.get(p, k) when the
            // immediate MSSA clobber is that struct.set.
            if (getField.mutable_ == Mutable) {
              if (auto* getMA = MSSA.getMemoryAccess(call)) {
                auto* clobber =
                  MSSA.getWalker()->getClobberingMemoryAccess(getMA);
                if (auto* md = llvm::dyn_cast_or_null<llvm::MemoryDef>(clobber)) {
                  if (auto* setCall =
                        llvm::dyn_cast_or_null<llvm::CallInst>(
                          md->getMemoryInst())) {
                    const OpaqueOpInfo* setInfo = getOpaqueInfo(setCall);
                    if (setInfo && setInfo->kind == OpaqueOpKind::StructSet &&
                        setInfo->order == MemoryOrder::Unordered &&
                        !setInfo->heapType.isShared() &&
                        setInfo->fieldIdx == info->fieldIdx &&
                        (HeapType::isSubType(setInfo->heapType,
                                             info->heapType) ||
                         HeapType::isSubType(info->heapType,
                                             setInfo->heapType)) &&
                        setCall->getArgOperand(0) == ptr &&
                        DT.dominates(setCall, call) &&
                        setCall->getArgOperand(1)->getType() ==
                          call->getType()) {
                      replacement = castPackedFieldValue(
                        call, setCall->getArgOperand(1), getField, info->signed_);
                    }
                  }
                }
              }
            }
            break;
          }
          case OpaqueOpKind::ArrayLen: {
            llvm::Value* ptr = call->getArgOperand(0);
            if (const OpaqueOpInfo* srcInfo = getOpaqueInfo(ptr)) {
              auto* allocCall = llvm::cast<llvm::CallInst>(ptr);
              if (srcInfo->kind == OpaqueOpKind::ArrayNew) {
                replacement =
                  allocCall->getArgOperand(srcInfo->isWithDefault ? 0 : 1);
              } else if (srcInfo->kind == OpaqueOpKind::ArrayNewFixed) {
                replacement = llvm::ConstantInt::get(i32Ty, srcInfo->fieldIdx);
              } else if (srcInfo->kind == OpaqueOpKind::ArrayNewData ||
                         srcInfo->kind == OpaqueOpKind::ArrayNewElem) {
                replacement = allocCall->getArgOperand(1);
              }
            }
            break;
          }
          case OpaqueOpKind::RefTest: {
            if (info->hasDesc) {
              break;
            }
            llvm::Value* arg = call->getArgOperand(0);
            if (llvm::isa<llvm::ConstantPointerNull>(arg)) {
              replacement = llvm::ConstantInt::get(
                i32Ty, info->targetType.isNullableRef() ? 1 : 0);
            } else if (const OpaqueOpInfo* srcInfo = getOpaqueInfo(arg);
                       srcInfo && isExactNonNullAlloc(srcInfo->kind)) {
              bool match =
                Type::isSubType(srcInfo->resultType, info->targetType);
              replacement = llvm::ConstantInt::get(i32Ty, match ? 1 : 0);
            }
            break;
          }
          case OpaqueOpKind::RefCast: {
            if (info->hasDesc) {
              break;
            }
            llvm::Value* arg = call->getArgOperand(0);
            if (llvm::isa<llvm::ConstantPointerNull>(arg) &&
                info->targetType.isNullableRef()) {
              replacement = arg;
            } else if (const OpaqueOpInfo* srcInfo = getOpaqueInfo(arg);
                       srcInfo && isExactNonNullAlloc(srcInfo->kind) &&
                       Type::isSubType(srcInfo->resultType, info->targetType)) {
              replacement = arg;
            }
            break;
          }
          case OpaqueOpKind::RefAs: {
            if (info->refAsOp == RefAsNonNull) {
              llvm::Value* arg = call->getArgOperand(0);
              if (const OpaqueOpInfo* srcInfo = getOpaqueInfo(arg);
                  srcInfo && isNonNullProducer(srcInfo->kind)) {
                replacement = arg;
              }
            }
            break;
          }
          default:
            break;
        }

        if (replacement) {
          call->replaceAllUsesWith(replacement);
          MSSAU.removeMemoryAccess(call);
          call->eraseFromParent();
          changed = true;
        }
      }
    }

    // Clean up non-trapping GC allocations that became dead after forwarding.
    // Iterate until fixpoint so nested dead allocations also vanish.
    bool erasedAny = true;
    while (erasedAny) {
      erasedAny = false;
      for (llvm::BasicBlock& bb : F) {
        for (auto it = bb.begin(), end = bb.end(); it != end;) {
          llvm::Instruction& inst = *it++;
          auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
          if (!call || !call->use_empty()) {
            continue;
          }
          if (const OpaqueOpInfo* info = getOpaqueInfo(call);
              info && isRemovableAlloc(*info)) {
            MSSAU.removeMemoryAccess(call);
            call->eraseFromParent();
            erasedAny = true;
            changed = true;
          }
        }
      }
    }

    if (!changed) {
      return llvm::PreservedAnalyses::all();
    }
    auto pa = llvm::PreservedAnalyses::none();
    pa.preserveSet<llvm::CFGAnalyses>();
    pa.preserve<llvm::MemorySSAAnalysis>();
    return pa;
  }
};

// Returns true if every reachable cycle in |F| is a reducible natural loop
// with a provably finite backedge-taken count in ScalarEvolution.
bool hasFiniteControlFlow(llvm::Function& F,
                          llvm::DominatorTree& DT,
                          llvm::FunctionAnalysisManager& fam) {
  // Iterative DFS from entry to verify reducibility: a flowgraph is reducible
  // iff every DFS backedge (u -> v) satisfies v dominates u.
  enum class Color : uint8_t { White, Gray, Black };
  llvm::DenseMap<const llvm::BasicBlock*, Color> color;
  struct Frame {
    const llvm::BasicBlock* bb;
    llvm::const_succ_iterator it;
    llvm::const_succ_iterator end;
  };
  llvm::SmallVector<Frame, 32> stack;
  const llvm::BasicBlock* entry = &F.getEntryBlock();
  color[entry] = Color::Gray;
  stack.push_back({entry, llvm::succ_begin(entry), llvm::succ_end(entry)});
  bool hasAnyCycle = false;

  while (!stack.empty()) {
    auto& top = stack.back();
    if (top.it == top.end) {
      color[top.bb] = Color::Black;
      stack.pop_back();
      continue;
    }
    const llvm::BasicBlock* succ = *top.it++;
    Color c = color.lookup(succ);
    if (c == Color::Gray) {
      hasAnyCycle = true;
      if (!DT.dominates(succ, top.bb)) {
        // Irreducible cycle: cannot prove termination via LoopInfo/SCEV.
        return false;
      }
    } else if (c == Color::White) {
      color[succ] = Color::Gray;
      stack.push_back({succ, llvm::succ_begin(succ), llvm::succ_end(succ)});
    }
  }

  if (!hasAnyCycle) {
    return true;
  }

  auto& LI = fam.getResult<llvm::LoopAnalysis>(F);
  auto& SE = fam.getResult<llvm::ScalarEvolutionAnalysis>(F);
  for (llvm::Loop* L : LI.getLoopsInPreorder()) {
    const llvm::SCEV* maxBTC = SE.getSymbolicMaxBackedgeTakenCount(L);
    if (llvm::isa<llvm::SCEVCouldNotCompute>(maxBTC)) {
      return false;
    }
  }
  return true;
}

// Returns true if |root| can ONLY point to objects freshly allocated inside
// state.llvmFunc (allocas or fresh GC struct/array allocations), tracing
// through PHIs, selects, casts, and opaque ref-preserving casts.
bool isOnlyFreshLocalObject(const llvm::Value* root,
                            const LLVMState& state,
                            bool allowNull) {
  llvm::SmallPtrSet<const llvm::Value*, 16> visited;
  llvm::SmallVector<const llvm::Value*, 16> worklist;
  worklist.push_back(root);

  while (!worklist.empty()) {
    const llvm::Value* v = worklist.pop_back_val();
    if (!visited.insert(v).second) {
      continue;
    }
    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(v)) {
      for (const llvm::Value* inc : phi->incoming_values()) {
        worklist.push_back(inc);
      }
    } else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(v)) {
      worklist.push_back(sel->getTrueValue());
      worklist.push_back(sel->getFalseValue());
    } else if (auto* bc = llvm::dyn_cast<llvm::BitCastInst>(v)) {
      worklist.push_back(bc->getOperand(0));
    } else if (auto* asc = llvm::dyn_cast<llvm::AddrSpaceCastInst>(v)) {
      worklist.push_back(asc->getOperand(0));
    } else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(v)) {
      worklist.push_back(gep->getPointerOperand());
    } else if (auto* fr = llvm::dyn_cast<llvm::FreezeInst>(v)) {
      worklist.push_back(fr->getOperand(0));
    } else if (llvm::isa<llvm::AllocaInst>(v)) {
      continue;
    } else if (llvm::isa<llvm::ConstantPointerNull>(v) ||
               llvm::isa<llvm::UndefValue>(v)) {
      // Covers PoisonValue as well. When !allowNull (e.g. raw stack loads/
      // stores), reject null/undef/poison pointers conservatively.
      if (!allowNull) {
        return false;
      }
    } else if (auto* cb = llvm::dyn_cast<llvm::CallBase>(v)) {
      const llvm::Function* callee = cb->getCalledFunction();
      if (!callee) {
        return false;
      }
      auto it = state.opaqueOps.find(callee);
      if (it == state.opaqueOps.end()) {
        return false;
      }
      switch (it->second.kind) {
        case OpaqueOpKind::StructNew:
        case OpaqueOpKind::ArrayNew:
        case OpaqueOpKind::ArrayNewFixed:
        case OpaqueOpKind::ArrayNewData:
        case OpaqueOpKind::ArrayNewElem:
          continue;
        case OpaqueOpKind::RefAs:
        case OpaqueOpKind::RefCast:
          worklist.push_back(cb->getArgOperand(0));
          continue;
        default:
          return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

// Returns true if a call to state.wasmFunc whose result is unused can be safely
// removed (i.e. @binaryen.removable.if.unused): it terminates, never throws or
// suspends, never traps (unless trapsNeverHappen), never synchronizes, and
// only ever mutates freshly allocated local objects that do not escape except
// possibly via the return value.
bool inferRemovableIfUnused(const LLVMState& state,
                            llvm::FunctionAnalysisManager& fam) {
  llvm::Function& F = *state.llvmFunc;
  if (F.empty()) {
    return false;
  }

  auto& DT = fam.getResult<llvm::DominatorTreeAnalysis>(F);
  if (!hasFiniteControlFlow(F, DT, fam)) {
    return false;
  }

  const bool tnh = state.options.trapsNeverHappen;
  const llvm::DataLayout& DL = state.llvmMod.getDataLayout();
  bool hasReturn = false;

  for (const llvm::BasicBlock& BB : F) {
    if (!DT.isReachableFromEntry(&BB)) {
      continue;
    }
    for (const llvm::Instruction& I : BB) {
      if (llvm::isa<llvm::ReturnInst>(&I)) {
        hasReturn = true;
        continue;
      }
      if (llvm::isa<llvm::BranchInst>(&I) || llvm::isa<llvm::SwitchInst>(&I)) {
        continue;
      }
      if (llvm::isa<llvm::UnreachableInst>(&I)) {
        if (!tnh) {
          return false;
        }
        continue;
      }
      if (auto* li = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (li->isAtomic() || li->isVolatile()) {
          return false;
        }
        continue;
      }
      if (auto* si = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        if (si->isAtomic() || si->isVolatile()) {
          return false;
        }
        if (si->getPointerAddressSpace() != 0 ||
            !isOnlyFreshLocalObject(
              si->getPointerOperand(), state, /*allowNull=*/false)) {
          return false;
        }
        continue;
      }
      if (auto* cb = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const llvm::Function* callee = cb->getCalledFunction();
        if (!callee) {
          return false;
        }
        if (callee->isIntrinsic()) {
          if (llvm::isAssumeLikeIntrinsic(cb)) {
            continue;
          }
          if (cb->doesNotAccessMemory() && cb->willReturn() &&
              cb->doesNotThrow() &&
              (tnh || llvm::isSafeToSpeculativelyExecute(cb))) {
            continue;
          }
          return false;
        }
        auto it = state.opaqueOps.find(callee);
        if (it == state.opaqueOps.end()) {
          return false;
        }
        const OpaqueOpInfo& info = it->second;
        bool nonTrapping = cb->doesNotThrow() && cb->willReturn();
        bool noSync = cb->hasFnAttr(llvm::Attribute::NoSync);
        switch (info.kind) {
          case OpaqueOpKind::Trap:
          case OpaqueOpKind::CheckMem:
            if (!tnh) {
              return false;
            }
            continue;
          case OpaqueOpKind::Call: {
            Function* targetFunc = state.wasmModule->getFunction(info.name);
            if (targetFunc->funcAnnotations.removableIfUnused) {
              continue;
            }
            if (nonTrapping && noSync && cb->onlyReadsMemory()) {
              continue;
            }
            return false;
          }
          case OpaqueOpKind::CallIndirect:
          case OpaqueOpKind::CallRef:
            if (nonTrapping && noSync && cb->onlyReadsMemory()) {
              continue;
            }
            return false;
          case OpaqueOpKind::StructNew:
          case OpaqueOpKind::ArrayNew:
          case OpaqueOpKind::ArrayNewFixed:
          case OpaqueOpKind::ArrayNewData:
          case OpaqueOpKind::ArrayNewElem:
            if (nonTrapping && noSync) {
              continue;
            }
            return false;
          case OpaqueOpKind::StructSet: {
            if (!noSync) {
              return false;
            }
            bool freshNonNull = isOnlyFreshLocalObject(
              cb->getArgOperand(0), state, /*allowNull=*/false);
            if (freshNonNull) {
              continue;
            }
            if (nonTrapping &&
                isOnlyFreshLocalObject(
                  cb->getArgOperand(0), state, /*allowNull=*/tnh)) {
              continue;
            }
            return false;
          }
          case OpaqueOpKind::ArraySet:
          case OpaqueOpKind::ArrayStore:
          case OpaqueOpKind::ArrayFill:
          case OpaqueOpKind::ArrayCopy:
          case OpaqueOpKind::ArrayInitData:
          case OpaqueOpKind::ArrayInitElem:
            if (nonTrapping && noSync &&
                isOnlyFreshLocalObject(
                  cb->getArgOperand(0), state, /*allowNull=*/tnh)) {
              continue;
            }
            return false;
          case OpaqueOpKind::StructGet:
          case OpaqueOpKind::ArrayLen:
          case OpaqueOpKind::I31Get: {
            if (!noSync || !cb->onlyReadsMemory()) {
              return false;
            }
            if (nonTrapping ||
                llvm::isKnownNonZero(cb->getArgOperand(0), DL)) {
              continue;
            }
            return false;
          }
          case OpaqueOpKind::RefAs: {
            if (!noSync || !cb->onlyReadsMemory()) {
              return false;
            }
            if (nonTrapping ||
                (info.refAsOp == RefAsNonNull &&
                 llvm::isKnownNonZero(cb->getArgOperand(0), DL))) {
              continue;
            }
            return false;
          }
          case OpaqueOpKind::StringNew:
          case OpaqueOpKind::StringConcat:
          case OpaqueOpKind::StringSliceWTF:
          case OpaqueOpKind::StringConst:
          case OpaqueOpKind::StringMeasure:
          case OpaqueOpKind::StringEq:
          case OpaqueOpKind::StringTest:
          case OpaqueOpKind::StringWTF16Get:
            if (nonTrapping && noSync) {
              continue;
            }
            return false;
          case OpaqueOpKind::ArrayGet:
          case OpaqueOpKind::ArrayLoad:
          case OpaqueOpKind::RefFunc:
          case OpaqueOpKind::RefI31:
          case OpaqueOpKind::RefTest:
          case OpaqueOpKind::RefTestDescEq:
          case OpaqueOpKind::RefCast:
          case OpaqueOpKind::RefGetDesc:
          case OpaqueOpKind::MemorySize:
          case OpaqueOpKind::TableSize:
          case OpaqueOpKind::TableGet:
          case OpaqueOpKind::TruncS32F32:
          case OpaqueOpKind::TruncU32F32:
          case OpaqueOpKind::TruncS32F64:
          case OpaqueOpKind::TruncU32F64:
          case OpaqueOpKind::TruncS64F32:
          case OpaqueOpKind::TruncU64F32:
          case OpaqueOpKind::TruncS64F64:
          case OpaqueOpKind::TruncU64F64:
          case OpaqueOpKind::SIMDUnary:
          case OpaqueOpKind::SIMDBinary:
          case OpaqueOpKind::SIMDTernary:
          case OpaqueOpKind::SIMDShift:
          case OpaqueOpKind::SIMDExtract:
          case OpaqueOpKind::SIMDReplace:
          case OpaqueOpKind::SIMDLoad:
          case OpaqueOpKind::SIMDLoadStoreLane:
          case OpaqueOpKind::WideIntAddSub:
          case OpaqueOpKind::WideIntMul:
            if (nonTrapping && noSync && cb->onlyReadsMemory()) {
              continue;
            }
            return false;
          default:
            return false;
        }
      }
      if (llvm::isa<llvm::BinaryOperator>(&I) ||
          llvm::isa<llvm::UnaryOperator>(&I) ||
          llvm::isa<llvm::CastInst>(&I) || llvm::isa<llvm::CmpInst>(&I) ||
          llvm::isa<llvm::SelectInst>(&I) || llvm::isa<llvm::PHINode>(&I) ||
          llvm::isa<llvm::GetElementPtrInst>(&I) ||
          llvm::isa<llvm::ExtractElementInst>(&I) ||
          llvm::isa<llvm::InsertElementInst>(&I) ||
          llvm::isa<llvm::ShuffleVectorInst>(&I) ||
          llvm::isa<llvm::ExtractValueInst>(&I) ||
          llvm::isa<llvm::InsertValueInst>(&I) ||
          llvm::isa<llvm::FreezeInst>(&I) || llvm::isa<llvm::AllocaInst>(&I)) {
        unsigned op = I.getOpcode();
        if (!tnh &&
            (op == llvm::Instruction::SDiv || op == llvm::Instruction::UDiv ||
             op == llvm::Instruction::SRem || op == llvm::Instruction::URem) &&
            !llvm::isSafeToSpeculativelyExecute(&I)) {
          return false;
        }
        continue;
      }
      return false;
    }
  }

  return hasReturn;
}

bool isImmutableWasmGlobalLoad(const llvm::LoadInst* li,
                               const LLVMState& state) {
  if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(
        li->getPointerOperand()->stripPointerCasts())) {
    return gv->isConstant() && state.globalVarToName.contains(gv);
  }
  return false;
}

// Returns true if |root| is guaranteed not to be a freshly allocated object
// created inside state.llvmFunc (every reachable leaf is either a non-identity
// scalar/null/undef, an incoming argument, an immutable global, or an immutable
// field/element/descriptor of such a pre-existing object).
bool isNonGenerativeValue(const llvm::Value* root, const LLVMState& state) {
  llvm::SmallPtrSet<const llvm::Value*, 16> visited;
  llvm::SmallVector<const llvm::Value*, 16> worklist;
  worklist.push_back(root);

  while (!worklist.empty()) {
    const llvm::Value* v = worklist.pop_back_val();
    if (!visited.insert(v).second) {
      continue;
    }
    if (auto* structTy = llvm::dyn_cast<llvm::StructType>(v->getType())) {
      (void)structTy;
      if (auto* iv = llvm::dyn_cast<llvm::InsertValueInst>(v)) {
        worklist.push_back(iv->getAggregateOperand());
        worklist.push_back(iv->getInsertedValueOperand());
        continue;
      }
      if (auto* phi = llvm::dyn_cast<llvm::PHINode>(v)) {
        for (const llvm::Value* inc : phi->incoming_values()) {
          worklist.push_back(inc);
        }
        continue;
      }
      if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(v)) {
        worklist.push_back(sel->getTrueValue());
        worklist.push_back(sel->getFalseValue());
        continue;
      }
      if (llvm::isa<llvm::UndefValue>(v) || llvm::isa<llvm::ConstantAggregateZero>(v)) {
        continue;
      }
      return false;
    }
    // Non-reference scalars/vectors cannot carry GC object identity.
    auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(v->getType());
    if (!ptrTy || !isRefAddrSpace(ptrTy->getAddressSpace())) {
      continue;
    }
    if (llvm::isa<llvm::ConstantPointerNull>(v) ||
        llvm::isa<llvm::UndefValue>(v) || llvm::isa<llvm::Argument>(v)) {
      continue;
    }
    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(v)) {
      for (const llvm::Value* inc : phi->incoming_values()) {
        worklist.push_back(inc);
      }
    } else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(v)) {
      worklist.push_back(sel->getTrueValue());
      worklist.push_back(sel->getFalseValue());
    } else if (auto* bc = llvm::dyn_cast<llvm::BitCastInst>(v)) {
      worklist.push_back(bc->getOperand(0));
    } else if (auto* asc = llvm::dyn_cast<llvm::AddrSpaceCastInst>(v)) {
      worklist.push_back(asc->getOperand(0));
    } else if (auto* fr = llvm::dyn_cast<llvm::FreezeInst>(v)) {
      worklist.push_back(fr->getOperand(0));
    } else if (auto* ev = llvm::dyn_cast<llvm::ExtractValueInst>(v)) {
      worklist.push_back(ev->getAggregateOperand());
    } else if (auto* li = llvm::dyn_cast<llvm::LoadInst>(v)) {
      if (!isImmutableWasmGlobalLoad(li, state)) {
        return false;
      }
    } else if (auto* cb = llvm::dyn_cast<llvm::CallBase>(v)) {
      const llvm::Function* callee = cb->getCalledFunction();
      if (!callee) {
        return false;
      }
      auto it = state.opaqueOps.find(callee);
      if (it == state.opaqueOps.end()) {
        return false;
      }
      const OpaqueOpInfo& info = it->second;
      switch (info.kind) {
        case OpaqueOpKind::RefFunc:
        case OpaqueOpKind::RefI31:
        case OpaqueOpKind::StringConst:
          continue;
        case OpaqueOpKind::RefAs:
        case OpaqueOpKind::RefCast:
        case OpaqueOpKind::RefGetDesc:
          worklist.push_back(cb->getArgOperand(0));
          continue;
        case OpaqueOpKind::StructGet:
          if (info.heapType.getStruct().fields[info.fieldIdx].mutable_ ==
              Immutable) {
            worklist.push_back(cb->getArgOperand(0));
            continue;
          }
          return false;
        case OpaqueOpKind::ArrayGet:
          if (info.heapType.getArray().element.mutable_ == Immutable) {
            worklist.push_back(cb->getArgOperand(0));
            continue;
          }
          return false;
        case OpaqueOpKind::Call: {
          Function* targetFunc = state.wasmModule->getFunction(info.name);
          if (targetFunc->funcAnnotations.idempotent) {
            for (const llvm::Value* arg : cb->args()) {
              worklist.push_back(arg);
            }
            continue;
          }
          return false;
        }
        default:
          return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

bool isPureCallEffect(const EffectAnalyzer* eff, bool hasEH) {
  if (!eff) {
    return false;
  }
  return !eff->suspends && !(hasEH && eff->throws()) && !eff->mayNotReturn &&
         !eff->writesGlobalState() && !eff->readsMutableGlobalState() &&
         !eff->hasSynchronization() && !eff->accessesSharedGlobalState();
}

// Returns true if state.wasmFunc satisfies @binaryen.idempotent:
//   * Depends solely on its parameters and immutable module state (no reads of
//     mutable globals, linear memory, tables, passive segments, or mutable
//     fields of caller-visible GC objects).
//   * Performs no observable writes, throws, suspends, or synchronization
//     (mutations are permitted only on fresh local allocations).
//   * Never returns a freshly allocated GC object identity (non-generative).
//   * Terminates on finite control flow and has at least one return.
bool inferIdempotent(const LLVMState& state,
                     llvm::FunctionAnalysisManager& fam) {
  llvm::Function& F = *state.llvmFunc;
  if (F.empty()) {
    return false;
  }

  auto& DT = fam.getResult<llvm::DominatorTreeAnalysis>(F);
  if (!hasFiniteControlFlow(F, DT, fam)) {
    return false;
  }

  const bool hasEH = state.wasmModule->features.hasExceptionHandling();
  const bool scalarResult =
    LLVMState::isScalarNonIdentityType(state.wasmFunc->getResults());
  bool hasReturn = false;

  for (const llvm::BasicBlock& BB : F) {
    if (!DT.isReachableFromEntry(&BB)) {
      continue;
    }
    for (const llvm::Instruction& I : BB) {
      if (auto* ri = llvm::dyn_cast<llvm::ReturnInst>(&I)) {
        hasReturn = true;
        if (ri->getReturnValue() && !scalarResult &&
            !isNonGenerativeValue(ri->getReturnValue(), state)) {
          return false;
        }
        continue;
      }
      if (llvm::isa<llvm::BranchInst>(&I) || llvm::isa<llvm::SwitchInst>(&I) ||
          llvm::isa<llvm::UnreachableInst>(&I)) {
        continue;
      }
      if (auto* li = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (li->isAtomic() || li->isVolatile()) {
          return false;
        }
        if (isImmutableWasmGlobalLoad(li, state) ||
            (li->getPointerAddressSpace() == 0 &&
             isOnlyFreshLocalObject(
               li->getPointerOperand(), state, /*allowNull=*/false))) {
          continue;
        }
        return false;
      }
      if (auto* si = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        if (si->isAtomic() || si->isVolatile()) {
          return false;
        }
        if (si->getPointerAddressSpace() != 0 ||
            !isOnlyFreshLocalObject(
              si->getPointerOperand(), state, /*allowNull=*/false)) {
          return false;
        }
        continue;
      }
      if (auto* cb = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const llvm::Function* callee = cb->getCalledFunction();
        if (!callee) {
          return false;
        }
        if (callee->isIntrinsic()) {
          if (llvm::isAssumeLikeIntrinsic(cb)) {
            continue;
          }
          if (cb->doesNotAccessMemory() && cb->willReturn() &&
              cb->doesNotThrow()) {
            continue;
          }
          return false;
        }
        auto it = state.opaqueOps.find(callee);
        if (it == state.opaqueOps.end()) {
          return false;
        }
        const OpaqueOpInfo& info = it->second;
        bool noSync = cb->hasFnAttr(llvm::Attribute::NoSync);
        switch (info.kind) {
          case OpaqueOpKind::Trap:
            continue;
          case OpaqueOpKind::Call: {
            Function* targetFunc = state.wasmModule->getFunction(info.name);
            bool readsUnmodeled =
              !state.callInfo ||
              state.callInfo->mayCallIndirect.contains(info.name) ||
              state.callInfo->mayReadPassiveSegment.contains(info.name) ||
              state.callInfo->mayAccessSharedArray.contains(info.name) ||
              state.callInfo->mayPause.contains(info.name);
            bool mayTailCallDiverge =
              state.wasmModule->features.hasTailCall() && targetFunc->effects &&
              targetFunc->effects->trap &&
              (!state.callInfo ||
               state.callInfo->mayReturnCall.contains(info.name));
            if (!readsUnmodeled && !mayTailCallDiverge &&
                isPureCallEffect(targetFunc->effects.get(), hasEH)) {
              continue;
            }
            return false;
          }
          case OpaqueOpKind::CallRef: {
            bool readsUnmodeled =
              !state.callInfo || state.callInfo->anyCallIndirect ||
              state.callInfo->anyReadPassiveSegment ||
              state.callInfo->anyAccessSharedArray || state.callInfo->anyPause;
            auto itEff =
              state.wasmModule->indirectCallEffects.find(info.heapType);
            bool mayTailCallDiverge =
              state.wasmModule->features.hasTailCall() &&
              itEff != state.wasmModule->indirectCallEffects.end() &&
              itEff->second->trap &&
              (!state.callInfo || state.callInfo->anyReturnCall);
            if (!readsUnmodeled && !mayTailCallDiverge &&
                itEff != state.wasmModule->indirectCallEffects.end() &&
                isPureCallEffect(itEff->second.get(), hasEH)) {
              continue;
            }
            return false;
          }
          case OpaqueOpKind::StructNew:
          case OpaqueOpKind::ArrayNew:
          case OpaqueOpKind::ArrayNewFixed:
            if (noSync) {
              continue;
            }
            return false;
          case OpaqueOpKind::StructSet:
          case OpaqueOpKind::ArraySet:
          case OpaqueOpKind::ArrayStore:
          case OpaqueOpKind::ArrayFill:
            if (noSync &&
                isOnlyFreshLocalObject(
                  cb->getArgOperand(0), state, /*allowNull=*/true)) {
              continue;
            }
            return false;
          case OpaqueOpKind::ArrayCopy:
            if (noSync &&
                isOnlyFreshLocalObject(
                  cb->getArgOperand(0), state, /*allowNull=*/true) &&
                (info.secondaryHeapType.getArray().element.mutable_ ==
                   Immutable ||
                 isOnlyFreshLocalObject(
                   cb->getArgOperand(2), state, /*allowNull=*/true))) {
              continue;
            }
            return false;
          case OpaqueOpKind::StructGet:
            if (noSync &&
                (info.heapType.getStruct().fields[info.fieldIdx].mutable_ ==
                   Immutable ||
                 isOnlyFreshLocalObject(
                   cb->getArgOperand(0), state, /*allowNull=*/true))) {
              continue;
            }
            return false;
          case OpaqueOpKind::ArrayGet:
          case OpaqueOpKind::ArrayLoad:
            if (noSync &&
                (info.heapType.getArray().element.mutable_ == Immutable ||
                 isOnlyFreshLocalObject(
                   cb->getArgOperand(0), state, /*allowNull=*/true))) {
              continue;
            }
            return false;
          case OpaqueOpKind::ArrayLen:
          case OpaqueOpKind::StringConst:
          case OpaqueOpKind::StringMeasure:
          case OpaqueOpKind::StringConcat:
          case OpaqueOpKind::StringEq:
          case OpaqueOpKind::StringTest:
          case OpaqueOpKind::StringWTF16Get:
          case OpaqueOpKind::StringSliceWTF:
            if (noSync) {
              continue;
            }
            return false;
          case OpaqueOpKind::StringNew:
            if (noSync &&
                (info.stringNewOp == StringNewFromCodePoint ||
                 isOnlyFreshLocalObject(
                   cb->getArgOperand(0), state, /*allowNull=*/true))) {
              continue;
            }
            return false;
          case OpaqueOpKind::RefFunc:
          case OpaqueOpKind::RefAs:
          case OpaqueOpKind::RefI31:
          case OpaqueOpKind::I31Get:
          case OpaqueOpKind::RefTest:
          case OpaqueOpKind::RefTestDescEq:
          case OpaqueOpKind::RefCast:
          case OpaqueOpKind::RefGetDesc:
          case OpaqueOpKind::TruncS32F32:
          case OpaqueOpKind::TruncU32F32:
          case OpaqueOpKind::TruncS32F64:
          case OpaqueOpKind::TruncU32F64:
          case OpaqueOpKind::TruncS64F32:
          case OpaqueOpKind::TruncU64F32:
          case OpaqueOpKind::TruncS64F64:
          case OpaqueOpKind::TruncU64F64:
          case OpaqueOpKind::SIMDUnary:
          case OpaqueOpKind::SIMDBinary:
          case OpaqueOpKind::SIMDTernary:
          case OpaqueOpKind::SIMDShift:
          case OpaqueOpKind::SIMDExtract:
          case OpaqueOpKind::SIMDReplace:
          case OpaqueOpKind::WideIntAddSub:
          case OpaqueOpKind::WideIntMul:
            if (noSync && cb->doesNotAccessMemory()) {
              continue;
            }
            return false;
          default:
            return false;
        }
      }
      if (llvm::isa<llvm::BinaryOperator>(&I) ||
          llvm::isa<llvm::UnaryOperator>(&I) ||
          llvm::isa<llvm::CastInst>(&I) || llvm::isa<llvm::CmpInst>(&I) ||
          llvm::isa<llvm::SelectInst>(&I) || llvm::isa<llvm::PHINode>(&I) ||
          llvm::isa<llvm::GetElementPtrInst>(&I) ||
          llvm::isa<llvm::ExtractElementInst>(&I) ||
          llvm::isa<llvm::InsertElementInst>(&I) ||
          llvm::isa<llvm::ShuffleVectorInst>(&I) ||
          llvm::isa<llvm::ExtractValueInst>(&I) ||
          llvm::isa<llvm::InsertValueInst>(&I) ||
          llvm::isa<llvm::FreezeInst>(&I) || llvm::isa<llvm::AllocaInst>(&I)) {
        continue;
      }
      return false;
    }
  }

  return hasReturn;
}

} // namespace

bool optimizeLLVMFunction(LLVMState& state,
                          InferredAnnotations* outAnnotations) {
  ensureWebAssemblyTargetInitialized();

  bool dumpIR = state.options.arguments.contains("llvm-dump-ir");
  const llvm::Triple& triple = state.llvmMod.getTargetTriple();
  std::string err;
  const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, err);
  std::unique_ptr<llvm::TargetMachine> tm;
  if (target) {
    llvm::TargetOptions targetOpts;
    std::string featStr = buildFeatureString(state.wasmModule->features);
    tm.reset(target->createTargetMachine(
      triple, "", featStr, targetOpts, std::nullopt));
  }

  llvm::PipelineTuningOptions pto;
  pto.LoopVectorization = false;
  pto.SLPVectorization = false;
  pto.LoopInterleaving = false;
  pto.LoopUnrolling = !shouldShrink(state.options);

  llvm::PassBuilder pb(tm.get(), pto);
  llvm::LoopAnalysisManager lam;
  llvm::FunctionAnalysisManager fam;
  llvm::CGSCCAnalysisManager cgam;
  llvm::ModuleAnalysisManager mam;

  // Disable all C library assumptions so LLVM never synthesizes libc calls.
  fam.registerPass([&] {
    llvm::TargetLibraryInfoImpl tlii(triple);
    tlii.disableAllFunctions();
    return llvm::TargetLibraryAnalysis(std::move(tlii));
  });
  fam.registerPass([&] { return pb.buildDefaultAAPipeline(); });

  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);

  // Step 1: Promote entry allocas to SSA form (mem2reg).
  {
    llvm::FunctionPassManager ssaFPM;
    ssaFPM.addPass(llvm::PromotePass());
    ssaFPM.run(*state.llvmFunc, fam);
  }

  auto fingerprintIR = [&]() {
    std::string str;
    llvm::raw_string_ostream os(str);
    state.llvmFunc->print(os);
    return str;
  };
  std::string beforeOptIR = fingerprintIR();

  static std::mutex errMutex;
  if (dumpIR) {
    std::lock_guard<std::mutex> lock(errMutex);
    llvm::errs() << "; === LLVM IR before opt (" << state.wasmFunc->name.toString()
                 << ") ===\n"
                 << beforeOptIR;
  }

  // Step 2: Run the curated optimization pipeline.
  pb.registerPipelineParsingCallback(
    [&state](llvm::StringRef name,
             llvm::FunctionPassManager& fpm,
             llvm::ArrayRef<llvm::PassBuilder::PipelineElement>) {
      if (name == "byn-jump-threading") {
        // Allow threading across empty/PHI-only blocks or a single cheap
        // condition instruction (such as `icmp ne %phi, 0` from Wasm branches),
        // without duplicating opaque calls or multi-instruction blocks.
        fpm.addPass(llvm::JumpThreadingPass(/*BBDupThreshold=*/1));
        return true;
      }
      if (name == "byn-gc-opt") {
        fpm.addPass(WasmGCOptPass(state));
        return true;
      }
      return false;
    });
  llvm::FunctionPassManager optFPM;
  std::string pipeline =
    getDefaultPipeline(state.options, state.wasmModule->features);
  if (auto parseErr = pb.parsePassPipeline(optFPM, pipeline)) {
    std::lock_guard<std::mutex> lock(errMutex);
    llvm::errs() << "[llvm-opt] Failed to parse LLVM pass pipeline: "
                 << llvm::toString(std::move(parseErr)) << "\n";
    return false;
  }

  auto pa = optFPM.run(*state.llvmFunc, fam);
  fam.invalidate(*state.llvmFunc, pa);

  std::string afterOptIR = fingerprintIR();
  if (dumpIR) {
    std::lock_guard<std::mutex> lock(errMutex);
    llvm::errs() << "; === LLVM IR after opt (" << state.wasmFunc->name.toString()
                 << ") ===\n"
                 << afterOptIR;
  }

#ifndef NDEBUG
  {
    std::string verifyErr;
    llvm::raw_string_ostream verifyOS(verifyErr);
    if (llvm::verifyFunction(*state.llvmFunc, &verifyOS)) {
      std::lock_guard<std::mutex> lock(errMutex);
      llvm::errs() << verifyErr;
      state.llvmFunc->print(llvm::errs());
      WASM_UNREACHABLE("LLVM optimization produced invalid LLVM IR");
    }
  }
#endif

  if (outAnnotations && !state.region) {
    outAnnotations->removableIfUnused = inferRemovableIfUnused(state, fam);
    outAnnotations->idempotent = inferIdempotent(state, fam);
  }

  // Fast path: if LLVM made zero IR changes after mem2reg, keep original
  // Binaryen IR untouched (unless llvm-always-lift is set for testing).
  if ((pa.areAllPreserved() || beforeOptIR == afterOptIR) &&
      !state.options.arguments.contains("llvm-always-lift")) {
    return false;
  }

  return true;
}

} // namespace wasm::LLVMBridge
