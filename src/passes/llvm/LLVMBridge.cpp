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

#include "passes/llvm/LLVMBridge.h"
#include "passes/llvm/LLVMState.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include "ir/branch-utils.h"
#include "ir/iteration.h"
#include "ir/type-updating.h"
#include "ir/utils.h"
#include "parsing.h"
#include "wasm-builder.h"
#include "wasm-traversal.h"

namespace wasm::LLVMBridge {

namespace {

// Skip tiny TryTable-free fragments to avoid per-region LLVM setup overhead
// when there is little room to optimize.
constexpr Index kMinRegionCost = 10;

bool startsWith(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool isReservedInternalLabel(Name name) {
  if (!name.is()) {
    return false;
  }
  std::string s = name.toString();
  return startsWith(s, "block$") || startsWith(s, "shape$") ||
         startsWith(s, "switch$") || startsWith(s, "llvm_sw_") ||
         startsWith(s, "__llvm_desc_") || startsWith(s, "__byn_r");
}

// Ensures every existing label in |root| is unique and cannot collide with
// Relooper/region-generated labels (`block$...`, `shape$...`, `switch$...`,
// `llvm_sw_...`, `__llvm_desc_...`, `__byn_r...`).
void sanitizeOuterLabels(Expression* root) {
  UniqueNameMapper::uniquify(root);

  struct NameCollector
    : public PostWalker<NameCollector,
                        UnifiedExpressionVisitor<NameCollector>> {
    std::unordered_set<Name> existingNames;
    std::vector<Name> reservedDefs;
    void visitExpression(Expression* curr) {
      BranchUtils::operateOnScopeNameDefs(curr, [&](Name& name) {
        if (!name.is()) {
          return;
        }
        existingNames.insert(name);
        if (isReservedInternalLabel(name)) {
          reservedDefs.push_back(name);
        }
      });
    }
  } collector;
  collector.walk(root);
  if (collector.reservedDefs.empty()) {
    return;
  }

  // Allocate collision-free replacement names so renaming a reserved outer
  // label (e.g. $block$0 -> $__orig_block$0) can never collide with an
  // existing inner label of that name and lexically capture branches.
  std::unordered_map<Name, Name> renameMap;
  for (Name oldName : collector.reservedDefs) {
    std::string base = "__orig_" + oldName.toString();
    Name candidate(base);
    unsigned suffix = 0;
    while (collector.existingNames.contains(candidate) ||
           isReservedInternalLabel(candidate)) {
      candidate = Name(base + "_" + std::to_string(suffix++));
    }
    collector.existingNames.insert(candidate);
    renameMap[oldName] = candidate;
  }

  struct ReservedRenamer
    : public PostWalker<ReservedRenamer,
                        UnifiedExpressionVisitor<ReservedRenamer>> {
    const std::unordered_map<Name, Name>& renameMap;
    explicit ReservedRenamer(const std::unordered_map<Name, Name>& renameMap)
      : renameMap(renameMap) {}
    void visitExpression(Expression* curr) {
      auto rename = [&](Name& name) {
        if (auto it = renameMap.find(name); it != renameMap.end()) {
          name = it->second;
        }
      };
      BranchUtils::operateOnScopeNameDefs(curr, rename);
      BranchUtils::operateOnScopeNameUses(curr, rename);
    }
  } renamer(renameMap);
  renamer.walk(root);
}

struct NodeSummary {
  bool hasEH = false;
  Index cost = 0;
};

struct FuncPreScan
  : public PostWalker<FuncPreScan, UnifiedExpressionVisitor<FuncPreScan>> {
  bool hasTryTable = false;
  bool hasLegacyTry = false;
  std::vector<Index> totalReads;
  std::unordered_map<Expression*, NodeSummary> summaries;

  explicit FuncPreScan(Index numLocals) : totalReads(numLocals, 0) {}

  void visitExpression(Expression* curr) {
    if (curr->is<TryTable>()) {
      hasTryTable = true;
    } else if (curr->is<Try>()) {
      hasLegacyTry = true;
    }
    if (auto* lg = curr->dynCast<LocalGet>()) {
      if (lg->index < totalReads.size()) {
        totalReads[lg->index]++;
      }
    }
    NodeSummary sum;
    sum.cost = 1;
    sum.hasEH = curr->is<TryTable>() || curr->is<Try>() ||
                curr->is<Rethrow>() || curr->is<Pop>();
    for (auto* child : ChildIterator(curr)) {
      if (auto it = summaries.find(child); it != summaries.end()) {
        sum.hasEH |= it->second.hasEH;
        sum.cost += it->second.cost;
      }
    }
    summaries[curr] = sum;
  }
};

// Forward structural-dominance walk matching Wasm validation rules: computes
// which locals may be read on a reachable path inside |expr| before a
// structurally dominating LocalSet inside |expr|, and updates |assigned| for
// straight-line assignments that escape |expr|.
void walkStructuralAssignment(Expression* expr,
                              std::vector<bool>& assigned,
                              std::vector<bool>* mayBeLiveIn,
                              Index origNumLocals) {
  if (!expr) {
    return;
  }
  if (auto* lg = expr->dynCast<LocalGet>()) {
    if (mayBeLiveIn && lg->index < origNumLocals && !assigned[lg->index]) {
      (*mayBeLiveIn)[lg->index] = true;
    }
    return;
  }
  if (auto* ls = expr->dynCast<LocalSet>()) {
    walkStructuralAssignment(ls->value, assigned, mayBeLiveIn, origNumLocals);
    if (ls->value->type != Type::unreachable && ls->index < origNumLocals) {
      assigned[ls->index] = true;
    }
    return;
  }
  if (auto* blk = expr->dynCast<Block>()) {
    if (!blk->name.is()) {
      for (auto* child : blk->list) {
        walkStructuralAssignment(child, assigned, mayBeLiveIn, origNumLocals);
        if (child->type == Type::unreachable) {
          break;
        }
      }
    } else {
      auto inner = assigned;
      for (auto* child : blk->list) {
        walkStructuralAssignment(child, inner, mayBeLiveIn, origNumLocals);
        if (child->type == Type::unreachable) {
          break;
        }
      }
    }
    return;
  }
  if (auto* iff = expr->dynCast<If>()) {
    walkStructuralAssignment(
      iff->condition, assigned, mayBeLiveIn, origNumLocals);
    if (iff->condition->type == Type::unreachable) {
      return;
    }
    auto trueAssigned = assigned;
    walkStructuralAssignment(
      iff->ifTrue, trueAssigned, mayBeLiveIn, origNumLocals);
    if (iff->ifFalse) {
      auto falseAssigned = assigned;
      walkStructuralAssignment(
        iff->ifFalse, falseAssigned, mayBeLiveIn, origNumLocals);
    }
    return;
  }
  if (auto* lp = expr->dynCast<Loop>()) {
    auto inner = assigned;
    walkStructuralAssignment(lp->body, inner, mayBeLiveIn, origNumLocals);
    return;
  }
  if (auto* tt = expr->dynCast<TryTable>()) {
    auto inner = assigned;
    walkStructuralAssignment(tt->body, inner, mayBeLiveIn, origNumLocals);
    return;
  }
  for (auto* child : ChildIterator(expr)) {
    walkStructuralAssignment(child, assigned, mayBeLiveIn, origNumLocals);
    if (child->type == Type::unreachable) {
      break;
    }
  }
}

struct LocalAccessCounts
  : public PostWalker<LocalAccessCounts,
                      UnifiedExpressionVisitor<LocalAccessCounts>> {
  std::vector<Index> reads;
  std::vector<Index> writes;

  explicit LocalAccessCounts(Index numLocals)
    : reads(numLocals, 0), writes(numLocals, 0) {}

  void visitLocalGet(LocalGet* curr) {
    if (curr->index < reads.size()) {
      reads[curr->index]++;
    }
  }
  void visitLocalSet(LocalSet* curr) {
    if (curr->index < writes.size()) {
      writes[curr->index]++;
    }
  }
};

// Walks a function containing TryTable top-down and runs LLVM on each maximal
// EH-free sub-region (both TryTable bodies and surrounding code, including
// contiguous EH-free slices inside Block::list), leaving TryTable structure
// intact in Binaryen IR.
struct RegionDriver {
  Module* module;
  Function* func;
  const PassOptions& options;
  const ModuleCallInfo* callInfo;
  Index origNumLocals;
  std::vector<Index> totalReads;
  std::unordered_map<Expression*, NodeSummary> summaries;
  std::vector<RegionOuterLabel> outerLabels;
  unsigned loopDepth = 0;
  unsigned nextRegionId = 0;
  bool anyModified = false;

  RegionDriver(Module* module,
               Function* func,
               const PassOptions& options,
               const ModuleCallInfo* callInfo,
               FuncPreScan&& scan)
    : module(module), func(func), options(options), callInfo(callInfo),
      origNumLocals(func->getNumLocals()),
      totalReads(std::move(scan.totalReads)),
      summaries(std::move(scan.summaries)) {}

  bool tryOptimizeRegion(Expression*& slot,
                         Index cost,
                         const std::vector<bool>& assignedBefore) {
    if (cost < kMinRegionCost) {
      return false;
    }

    Expression* root = slot;
    LocalAccessCounts counts(origNumLocals);
    counts.walk(root);

    std::vector<bool> assignedCopy(origNumLocals, false);
    std::vector<bool> mayBeLiveIn(origNumLocals, false);
    walkStructuralAssignment(root, assignedCopy, &mayBeLiveIn, origNumLocals);

    RegionInfo reg;
    reg.root = root;
    reg.resultType = root->type;
    reg.outerLabels = outerLabels;
    unsigned rid = nextRegionId++;
    reg.labelPrefix = "__byn_r" + std::to_string(rid) + "_";
    reg.exitLabel = Name(reg.labelPrefix + "done");

    bool inLoop = loopDepth > 0;
    for (Index i = 0; i < origNumLocals; ++i) {
      bool r = counts.reads[i] > 0;
      bool w = counts.writes[i] > 0;
      if (!r && !w) {
        continue;
      }
      Type lt = func->getLocalType(i);
      bool readOutside = totalReads[i] > counts.reads[i];
      // Any local written inside the region that can be read outside (normal
      // exit, outer branch, TryTable catch handler, or enclosing loop re-entry)
      // is modeled as an external GlobalVariable so LLVM preserves stores
      // across throwing calls and region exits.
      bool isLiveOut = w && (readOutside || (inLoop && mayBeLiveIn[i]));
      if (isLiveOut) {
        if (lt.isTuple()) {
          return false;
        }
        reg.globalLocals.insert(i);
        if (!lt.isDefaultable() && !assignedBefore[i]) {
          reg.nonSpecGlobalLocals.insert(i);
        }
      } else if (w) {
        reg.privateLocals.insert(i);
        if (mayBeLiveIn[i]) {
          if (lt.isTuple()) {
            return false;
          }
          unsigned argIdx = static_cast<unsigned>(reg.argToLocal.size());
          reg.argToLocal.push_back(i);
          reg.localToArg[i] = argIdx;
        }
      } else if (mayBeLiveIn[i]) {
        if (lt.isTuple()) {
          return false;
        }
        unsigned argIdx = static_cast<unsigned>(reg.argToLocal.size());
        reg.argToLocal.push_back(i);
        reg.localToArg[i] = argIdx;
      }
    }

    llvm::LLVMContext ctx;
    llvm::Module llvmMod("byn_llvm_region", ctx);
    LLVMState state(module, func, options, ctx, llvmMod, callInfo);
    state.region = &reg;

    if (!lowerBinaryenToLLVM(state)) {
      return false;
    }
    if (!optimizeLLVMFunction(state, /*outAnnotations=*/nullptr)) {
      return false;
    }
    if (!liftLLVMToBinaryen(state)) {
      return false;
    }

    // Keep totalReads up to date for subsequent regions in the same function.
    LocalAccessCounts newCounts(origNumLocals);
    newCounts.walk(reg.liftedExpr);
    for (Index i = 0; i < origNumLocals; ++i) {
      totalReads[i] = totalReads[i] - counts.reads[i] + newCounts.reads[i];
    }

    slot = reg.liftedExpr;
    anyModified = true;
    return true;
  }

  void walkSlot(Expression*& slot, std::vector<bool>& assigned) {
    Expression* curr = slot;
    if (!curr) {
      return;
    }
    auto it = summaries.find(curr);
    if (it == summaries.end()) {
      return;
    }
    if (!it->second.hasEH) {
      auto before = assigned;
      bool modified = tryOptimizeRegion(slot, it->second.cost, before);
      walkStructuralAssignment(
        modified ? slot : curr, assigned, nullptr, origNumLocals);
      return;
    }

    if (auto* blk = curr->dynCast<Block>()) {
      bool isNamed = blk->name.is();
      if (isNamed) {
        outerLabels.push_back(RegionOuterLabel{
          blk->name, blk->type.isConcrete() ? blk->type : Type::none});
      }
      std::vector<bool> localAssigned = assigned;
      std::vector<bool>& curAssigned = isNamed ? localAssigned : assigned;

      // Group maximal contiguous runs of EH-free items in blk->list so LLVM
      // can optimize across straight-line sequences before/after a TryTable.
      size_t i = 0;
      while (i < blk->list.size()) {
        auto itemIt = summaries.find(blk->list[i]);
        bool itemHasEH = (itemIt == summaries.end()) || itemIt->second.hasEH;
        if (itemHasEH) {
          walkSlot(blk->list[i], curAssigned);
          if (blk->list[i]->type == Type::unreachable) {
            break;
          }
          ++i;
          continue;
        }
        size_t j = i;
        Index runCost = 0;
        while (j < blk->list.size()) {
          auto jt = summaries.find(blk->list[j]);
          if (jt == summaries.end() || jt->second.hasEH) {
            break;
          }
          runCost += jt->second.cost;
          bool term = blk->list[j]->type == Type::unreachable;
          ++j;
          if (term) {
            break;
          }
        }
        if (j - i == 1) {
          walkSlot(blk->list[i], curAssigned);
          if (blk->list[i]->type == Type::unreachable) {
            break;
          }
          ++i;
        } else {
          auto before = curAssigned;
          Block* sliceBlk = Builder(*module).makeBlock();
          sliceBlk->list.reserve(j - i);
          for (size_t k = i; k < j; ++k) {
            sliceBlk->list.push_back(blk->list[k]);
          }
          sliceBlk->finalize();
          Expression* sliceExpr = sliceBlk;
          if (tryOptimizeRegion(sliceExpr, runCost, before)) {
            blk->list[i] = sliceExpr;
            size_t removed = (j - i) - 1;
            for (size_t k = i + 1; k + removed < blk->list.size(); ++k) {
              blk->list[k] = blk->list[k + removed];
            }
            blk->list.resize(blk->list.size() - removed);
            walkStructuralAssignment(
              blk->list[i], curAssigned, nullptr, origNumLocals);
            if (blk->list[i]->type == Type::unreachable) {
              break;
            }
            ++i;
          } else {
            bool hitUnreach = false;
            for (size_t k = i; k < j; ++k) {
              walkStructuralAssignment(
                blk->list[k], curAssigned, nullptr, origNumLocals);
              if (blk->list[k]->type == Type::unreachable) {
                hitUnreach = true;
                break;
              }
            }
            if (hitUnreach) {
              break;
            }
            i = j;
          }
        }
      }

      if (isNamed) {
        outerLabels.pop_back();
      }
      return;
    }

    if (auto* tt = curr->dynCast<TryTable>()) {
      auto inner = assigned;
      walkSlot(tt->body, inner);
      return;
    }

    if (auto* lp = curr->dynCast<Loop>()) {
      if (lp->name.is()) {
        outerLabels.push_back(RegionOuterLabel{lp->name, Type::none});
      }
      auto inner = assigned;
      ++loopDepth;
      walkSlot(lp->body, inner);
      --loopDepth;
      if (lp->name.is()) {
        outerLabels.pop_back();
      }
      return;
    }

    if (auto* iff = curr->dynCast<If>()) {
      walkSlot(iff->condition, assigned);
      if (iff->condition->type == Type::unreachable) {
        return;
      }
      auto tInner = assigned;
      walkSlot(iff->ifTrue, tInner);
      if (iff->ifFalse) {
        auto fInner = assigned;
        walkSlot(iff->ifFalse, fInner);
      }
      return;
    }

    if (auto* ls = curr->dynCast<LocalSet>()) {
      walkSlot(ls->value, assigned);
      if (ls->value->type != Type::unreachable && ls->index < origNumLocals) {
        assigned[ls->index] = true;
      }
      return;
    }

    for (auto*& child : ChildIterator(curr)) {
      walkSlot(child, assigned);
      if (child->type == Type::unreachable) {
        break;
      }
    }
  }
};

bool optimizeTryTableRegions(Module* module,
                             Function* func,
                             const PassOptions& options,
                             const ModuleCallInfo* callInfo) {
  if (!func->body) {
    return false;
  }

  FuncPreScan scan(func->getNumLocals());
  scan.walk(func->body);
  // Focus only on modern TryTable; skip functions using legacy Try.
  if (!scan.hasTryTable || scan.hasLegacyTry) {
    return false;
  }

  sanitizeOuterLabels(func->body);

  RegionDriver driver(module, func, options, callInfo, std::move(scan));
  std::vector<bool> assigned(func->getNumLocals(), false);
  for (Index i = 0; i < func->getNumParams(); ++i) {
    assigned[i] = true;
  }
  driver.walkSlot(func->body, assigned);

  if (!driver.anyModified) {
    return false;
  }

  func->debugLocations.clear();
  func->codeAnnotations.clear();
  TypeUpdating::handleNonDefaultableLocals(func, *module);
  ReFinalize().walkFunctionInModule(func, module);
  return true;
}

} // namespace

bool optimizeFunction(Module* module,
                      Function* func,
                      const PassOptions& options,
                      InferredAnnotations* outAnnotations,
                      const ModuleCallInfo* callInfo) {
  llvm::LLVMContext ctx;
  llvm::Module llvmMod("byn_llvm", ctx);
  LLVMState state(module, func, options, ctx, llvmMod, callInfo);

  if (!lowerBinaryenToLLVM(state)) {
    return optimizeTryTableRegions(module, func, options, callInfo);
  }
  if (!optimizeLLVMFunction(state, outAnnotations)) {
    return false;
  }
  return liftLLVMToBinaryen(state);
}

} // namespace wasm::LLVMBridge
