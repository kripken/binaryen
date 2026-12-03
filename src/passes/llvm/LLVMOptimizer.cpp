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

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Triple.h"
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

std::string getDefaultPipeline(const PassOptions& options,
                               FeatureSet features) {
  if (auto it = options.arguments.find("llvm-passes");
      it != options.arguments.end() && !it->second.empty()) {
    return it->second;
  }

  bool shrink = options.shrinkLevel > 0;
  if (auto it = options.arguments.find("llvm-opt-level");
      it != options.arguments.end()) {
    if (it->second == "Os" || it->second == "Oz") {
      shrink = true;
    } else if (it->second == "O1" || it->second == "O2" || it->second == "O3") {
      shrink = false;
    }
  }

  // Curated middle-end pipeline tuned for Wasm:
  //  * Always uses no-switch-to-lookup so LLVM never fabricates constant
  //    lookup-table arrays in linear memory.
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

  std::string pipeline =
    "simplifycfg<no-switch-to-lookup>,"
    "sroa,"
    "early-cse<memssa>,"
    "jump-threading,"
    "correlated-propagation,"
    "simplifycfg<no-switch-to-lookup>,"
    "instcombine<no-verify-fixpoint>,"
    "aggressive-instcombine,"
    "reassociate,"
    "constraint-elimination,"
    "loop-mssa(loop-instsimplify,loop-simplifycfg,"
    "licm<no-allowspeculation>,loop-rotate,licm<allowspeculation>,"
    "simple-loop-unswitch),"
    "simplifycfg<no-switch-to-lookup>,"
    "instcombine<no-verify-fixpoint>,"
    "loop(" +
    loopPasses +
    "),"
    "sroa,"
    "gvn,"
    "sccp,"
    "bdce,"
    "instcombine<no-verify-fixpoint>,"
    "jump-threading,"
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

} // namespace

bool optimizeLLVMFunction(LLVMState& state) {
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
  pto.LoopUnrolling = (state.options.shrinkLevel == 0);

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

  if (dumpIR) {
    llvm::errs() << "; === LLVM IR before opt (" << state.wasmFunc->name.toString()
                 << ") ===\n"
                 << beforeOptIR;
  }

  // Step 2: Run the curated optimization pipeline.
  llvm::FunctionPassManager optFPM;
  std::string pipeline =
    getDefaultPipeline(state.options, state.wasmModule->features);
  if (auto parseErr = pb.parsePassPipeline(optFPM, pipeline)) {
    llvm::errs() << "[llvm-opt] Failed to parse LLVM pass pipeline: "
                 << llvm::toString(std::move(parseErr)) << "\n";
    return false;
  }

  auto pa = optFPM.run(*state.llvmFunc, fam);

  std::string afterOptIR = fingerprintIR();
  if (dumpIR) {
    llvm::errs() << "; === LLVM IR after opt (" << state.wasmFunc->name.toString()
                 << ") ===\n"
                 << afterOptIR;
  }

#ifndef NDEBUG
  if (llvm::verifyFunction(*state.llvmFunc, &llvm::errs())) {
    state.llvmFunc->print(llvm::errs());
    WASM_UNREACHABLE("LLVM optimization produced invalid LLVM IR");
  }
#endif

  // Fast path: if LLVM made zero IR changes after mem2reg, keep original
  // Binaryen IR untouched (unless llvm-always-lift is set for testing).
  if ((pa.areAllPreserved() || beforeOptIR == afterOptIR) &&
      !state.options.arguments.contains("llvm-always-lift")) {
    return false;
  }

  return true;
}

} // namespace wasm::LLVMBridge
