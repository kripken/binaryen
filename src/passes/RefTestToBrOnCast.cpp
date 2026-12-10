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

// TODO: this increases code size slightly (even modulo -O3 after), so it may
// not be worth it, given that VMs optimize a ref.test+branch+ref.cast

//
// Folds `ref.test` in an `if` condition together with redundant `ref.cast`s of
// the same local inside the `if`'s `then` arm by rewriting the `if` to use
// `br_on_cast_fail`. For example:
//
//   (if
//     (ref.test (ref $A) (local.tee $x (...)))
//     (then
//       (br $out (ref.cast (ref $A) (local.get $x)))
//     )
//   )
//
// =>
//
//   (drop
//     (block $cast_fail (result anyref)
//       (local.set $temp
//         (br_on_cast_fail $cast_fail (ref $A) (local.tee $x (...)))
//       )
//       (br $out (local.get $temp))
//     )
//   )
//
// Using `br_on_cast_fail` keeps the tested branch straight-line without an
// extra block or branch when the `then` arm does not fall through. When it does
// fall through (or when there is an `else` arm), we wrap the `drop` in an outer
// block so control skips the `else` arm with the branch value if any.
//

#include "ir/eh-utils.h"
#include "ir/label-utils.h"
#include "ir/local-graph.h"
#include "ir/utils.h"
#include "pass.h"
#include "wasm-builder.h"
#include "wasm-traversal.h"
#include "wasm.h"

namespace wasm {

namespace {

struct TestInfo {
  Index localIndex;
  Type castType;
};

// If `iff` tests a local.get or local.tee with `ref.test`, return the local
// index and the tightened cast type valid for `br_on_cast_fail`.
std::optional<TestInfo> getCandidateTest(If* iff) {
  auto* refTest = iff->condition->dynCast<RefTest>();
  if (!refTest || refTest->ref->type == Type::unreachable) {
    return std::nullopt;
  }
  Index localIndex;
  if (auto* get = refTest->ref->dynCast<LocalGet>()) {
    localIndex = get->index;
  } else if (auto* set = refTest->ref->dynCast<LocalSet>()) {
    assert(set->isTee());
    localIndex = set->index;
  } else {
    return std::nullopt;
  }
  auto castType =
    Type::getGreatestLowerBound(refTest->castType, refTest->ref->type);
  if (castType == Type::unreachable) {
    return std::nullopt;
  }
  return TestInfo{localIndex, castType};
}

// Read-only walk that matches `ref.cast` expressions against enclosing `if`
// conditions without mutating the IR, so LazyLocalGraph always sees the
// original function and is only constructed when the tested local is actually
// written somewhere inside the `if`'s `then` arm.
struct CandidateFinder : public PostWalker<CandidateFinder> {
  struct CandidateCast {
    Expression** castp;
    LocalGet* get;
  };

  struct ActiveIf {
    Expression** ifp;
    Index localIndex;
    Type castType;
    size_t enterTime;
    bool hasLocalSet = false;
    std::vector<CandidateCast> candidates = {};
  };

  struct Rewrite {
    Expression** ifp = nullptr;
    Type castType;
    std::vector<Expression**> casts = {};
  };

  // Enclosing candidate `if`s whose `ifTrue` branch we are currently scanning.
  std::vector<ActiveIf> activeIfs;

  // Monotonic DFS timestamps used to check whether a reaching LocalSet lives
  // syntactically inside an `if`'s `ifTrue` branch.
  size_t timer = 0;
  std::unordered_map<LocalSet*, size_t> setTimes;

  // Verified rewrites waiting for `visitIf` (after `ifFalse` is also scanned)
  // so `rewrites` is strictly ordered post-order (innermost `if` first).
  std::unordered_map<If*, Rewrite> pendingRewrites;
  std::vector<Rewrite> rewrites;

  std::optional<LazyLocalGraph> localGraph;

  static void doPushIf(CandidateFinder* self, Expression** currp) {
    auto info = getCandidateTest((*currp)->cast<If>());
    assert(info);
    self->activeIfs.push_back(
      {currp, info->localIndex, info->castType, ++self->timer});
  }

  static void doPopIf(CandidateFinder* self, Expression** currp) {
    auto active = std::move(self->activeIfs.back());
    self->activeIfs.pop_back();
    assert(active.ifp == currp);
    if (active.candidates.empty()) {
      return;
    }

    auto exitTime = ++self->timer;
    std::vector<Expression**> matched;
    if (!active.hasLocalSet) {
      matched.reserve(active.candidates.size());
      for (auto& candidate : active.candidates) {
        matched.push_back(candidate.castp);
      }
    } else {
      if (!self->localGraph) {
        self->localGraph.emplace(self->getFunction(), self->getModule());
      }
      // Since nothing executes between evaluating `ref.test`'s operand and
      // entering `ifTrue`, a `local.get` of the same index inside `ifTrue` is
      // guaranteed to hold the tested value unless some `local.set` inside
      // `ifTrue` can reach it.
      for (auto& candidate : active.candidates) {
        bool overwritten = false;
        for (auto* set : self->localGraph->getSets(candidate.get)) {
          auto iter = self->setTimes.find(set);
          if (iter != self->setTimes.end() && iter->second > active.enterTime &&
              iter->second < exitTime) {
            overwritten = true;
            break;
          }
        }
        if (!overwritten) {
          matched.push_back(candidate.castp);
        }
      }
    }

    if (!matched.empty()) {
      self->pendingRewrites[(*currp)->cast<If>()] = {
        active.ifp, active.castType, std::move(matched)};
    }
  }

  static void scan(CandidateFinder* self, Expression** currp) {
    if (auto* iff = (*currp)->dynCast<If>()) {
      if (getCandidateTest(iff)) {
        self->pushTask(doVisitIf, currp);
        if (iff->ifFalse) {
          self->pushTask(scan, &iff->ifFalse);
        }
        self->pushTask(doPopIf, currp);
        self->pushTask(scan, &iff->ifTrue);
        self->pushTask(doPushIf, currp);
        self->pushTask(scan, &iff->condition);
        return;
      }
    }
    PostWalker<CandidateFinder>::scan(self, currp);
  }

  void visitIf(If* curr) {
    auto iter = pendingRewrites.find(curr);
    if (iter != pendingRewrites.end()) {
      rewrites.push_back(std::move(iter->second));
      pendingRewrites.erase(iter);
    }
  }

  void visitLocalSet(LocalSet* curr) {
    if (activeIfs.empty()) {
      return;
    }
    bool tracked = false;
    for (auto& active : activeIfs) {
      if (active.localIndex == curr->index) {
        active.hasLocalSet = true;
        tracked = true;
      }
    }
    if (tracked) {
      setTimes[curr] = ++timer;
    }
  }

  void visitRefCast(RefCast* curr) {
    if (activeIfs.empty() || curr->desc || curr->type == Type::unreachable) {
      return;
    }
    auto* get = curr->ref->dynCast<LocalGet>();
    if (!get || Type::isSubType(get->type, curr->type)) {
      return;
    }
    // Pick the innermost enclosing `if` testing this local to a subtype of the
    // cast target. If the local was overwritten inside an inner `ifTrue`, it
    // was also overwritten inside any outer `ifTrue`, so we can stop at the
    // first match.
    for (auto it = activeIfs.rbegin(); it != activeIfs.rend(); ++it) {
      if (it->localIndex == get->index &&
          Type::isSubType(it->castType, curr->type)) {
        it->candidates.push_back({getCurrentPointer(), get});
        break;
      }
    }
  }
};

struct RefTestToBrOnCast : public WalkerPass<PostWalker<RefTestToBrOnCast>> {
  bool isFunctionParallel() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<RefTestToBrOnCast>();
  }

  void doWalkFunction(Function* func) {
    auto* wasm = getModule();
    if (!wasm->features.hasGC()) {
      return;
    }

    CandidateFinder finder;
    finder.walkFunctionInModule(func, wasm);
    if (finder.rewrites.empty()) {
      return;
    }

    Builder builder(*wasm);
    LabelUtils::LabelManager labels(func);

    // Replace all matched `ref.cast`s before rewriting any `if` so stored
    // Expression** slots stay valid (including when a cast is directly
    // `iff->ifTrue`). Matched casts only wrap `LocalGet`s, so they cannot nest.
    std::vector<Index> tempLocals;
    tempLocals.reserve(finder.rewrites.size());
    for (auto& rewrite : finder.rewrites) {
      auto temp = Builder::addVar(func, rewrite.castType);
      tempLocals.push_back(temp);
      for (auto* castp : rewrite.casts) {
        *castp = builder.makeLocalGet(temp, rewrite.castType);
      }
    }

    // Rewrite `if`s in strict post-order so enclosing `if`s read already-
    // rewritten child pointers.
    for (size_t i = 0; i < finder.rewrites.size(); i++) {
      auto& rewrite = finder.rewrites[i];
      auto* iff = (*rewrite.ifp)->cast<If>();
      auto* refTest = iff->condition->cast<RefTest>();

      auto failName = labels.getUnique("cast_fail");
      auto* brOn =
        builder.makeBrOn(BrOnCastFail, failName, refTest->ref, rewrite.castType);
      assert(brOn->type == rewrite.castType);
      auto* setTemp = builder.makeLocalSet(tempLocals[i], brOn);

      ExpressionList failList(wasm->allocator);
      failList.push_back(setTemp);

      Name doneName;
      if (iff->ifTrue->type != Type::unreachable) {
        doneName = labels.getUnique("cast_done");
        if (iff->ifTrue->type.isConcrete()) {
          failList.push_back(builder.makeBreak(doneName, iff->ifTrue));
        } else {
          failList.push_back(iff->ifTrue);
          failList.push_back(builder.makeBreak(doneName));
        }
      } else {
        failList.push_back(iff->ifTrue);
      }

      auto* drop = builder.makeDrop(
        builder.makeBlock(failName, failList, brOn->getSentType()));

      if (!doneName.is() && !iff->ifFalse) {
        *rewrite.ifp = drop;
      } else {
        ExpressionList outerList(wasm->allocator);
        outerList.push_back(drop);
        if (iff->ifFalse) {
          outerList.push_back(iff->ifFalse);
        }
        *rewrite.ifp = builder.makeBlock(doneName, outerList, iff->type);
      }
    }

    // Replacing casts with more refined tested types can refine enclosing
    // expressions.
    ReFinalize().walkFunctionInModule(func, wasm);
    // Moving `ref.test`'s operand inside a block may nest a legacy EH `pop`.
    EHUtils::handleBlockNestedPops(func, *wasm);
  }
};

} // anonymous namespace

Pass* createRefTestToBrOnCastPass() { return new RefTestToBrOnCast(); }

} // namespace wasm
