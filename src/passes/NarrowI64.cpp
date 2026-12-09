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
// Narrow 64-bit integer operations to 32-bit where possible.
//
// In languages like Dart where all integers are 64-bit, expressions frequently
// perform 64-bit math and then wrap the result to 32 bits (e.g. for array
// indices or 32-bit operations). When the upper 32 bits do not affect the
// wrapped result, we can convert the operations to 32-bit and push i32.wrap_i64
// down onto remaining i64 leaves.
//
// TODO: Remaining opportunities (e.g. Dart MD5/SHA256 i64-emulated 32-bit math,
// https://github.com/WebAssembly/binaryen/issues/5004):
// - Narrow subtrees rooted at i64.and(..., <= 0xffffffff) to i32 followed by
//   i64.extend_i32_u when profitable.
// - Track local.get/local.set/local.tee with LocalGraph instead of treating
//   them as opaque i64 leaves: compute per-def demanded masks as the bitwise
//   OR of reaching uses (avoiding coalesce-locals poisoning when one local
//   holds both 64-bit indices and 32-bit math), and narrow single-def
//   i64.extend_i32_u locals and 32-bit def-use live ranges (including
//   local.tee intermediates and values stored across bounds checks/branches)
//   to i32 locals.
//

#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <ir/bits.h>
#include <ir/branch-utils.h>
#include <ir/effects.h>
#include <ir/iteration.h>
#include <ir/local-graph.h>
#include <ir/utils.h>
#include <pass.h>
#include <support/small_vector.h>
#include <wasm-builder.h>
#include <wasm-traversal.h>
#include <wasm.h>

namespace wasm {

namespace {

constexpr uint64_t kFullMask64 = ~uint64_t(0);

Index maxDemandedBits64(uint64_t mask) {
  return mask ? 64 - Bits::countLeadingZeroes(mask) : 0;
}

Expression* stripMask32(Expression* curr) {
  auto* binary = curr->dynCast<Binary>();
  if (!binary || binary->op != AndInt64) {
    return nullptr;
  }
  if (auto* c = binary->right->dynCast<Const>()) {
    if (uint64_t(c->value.geti64()) == 0xFFFFFFFFu) {
      return binary->left;
    }
  }
  if (auto* c = binary->left->dynCast<Const>()) {
    if (uint64_t(c->value.geti64()) == 0xFFFFFFFFu) {
      return binary->right;
    }
  }
  return nullptr;
}

// Emit (childPtr, childDemandedMask) pairs in reverse execution order for a
// top-down LIFO traversal.
template<typename Fn>
void forEachDemandedChild(Expression* curr, uint64_t demandedMask, Fn&& emit) {
  if (curr->type != Type::i64) {
    if (auto* unary = curr->dynCast<Unary>()) {
      if (unary->op == WrapInt64) {
        emit(&unary->value, 0xFFFFFFFFu);
        return;
      }
    } else if (auto* store = curr->dynCast<Store>()) {
      uint64_t valMask = (store->value->type == Type::i64 && store->bytes < 8)
                           ? uint64_t(Bits::lowBitMask64(store->bytes * 8))
                           : kFullMask64;
      emit(&store->value, valMask);
      emit(&store->ptr, kFullMask64);
      return;
    } else if (auto* store = curr->dynCast<ArrayStore>()) {
      uint64_t valMask = (store->value->type == Type::i64 && store->bytes < 8)
                           ? uint64_t(Bits::lowBitMask64(store->bytes * 8))
                           : kFullMask64;
      emit(&store->value, valMask);
      emit(&store->index, kFullMask64);
      emit(&store->ref, kFullMask64);
      return;
    }
    for (auto* childp : ChildIterator(curr).children) {
      emit(childp, kFullMask64);
    }
    return;
  }

  if (auto* unary = curr->dynCast<Unary>()) {
    switch (unary->op) {
      case ExtendS8Int64:
        emit(&unary->value,
             (demandedMask & 0xFF) |
               ((demandedMask & ~uint64_t(0xFF)) ? 0x80 : 0));
        return;
      case ExtendS16Int64:
        emit(&unary->value,
             (demandedMask & 0xFFFF) |
               ((demandedMask & ~uint64_t(0xFFFF)) ? 0x8000 : 0));
        return;
      case ExtendS32Int64:
        emit(&unary->value,
             (demandedMask & 0xFFFFFFFF) |
               ((demandedMask & ~uint64_t(0xFFFFFFFF)) ? uint64_t(0x80000000)
                                                       : 0));
        return;
      default:
        emit(&unary->value, kFullMask64);
        return;
    }
  }
  if (auto* binary = curr->dynCast<Binary>()) {
    auto* leftC = binary->left->dynCast<Const>();
    auto* rightC = binary->right->dynCast<Const>();
    auto maxBits = maxDemandedBits64(demandedMask);
    uint64_t lowMask = uint64_t(Bits::lowBitMask64(maxBits));
    auto emitPair = [&](uint64_t leftMask, uint64_t rightMask) {
      emit(&binary->right, rightMask);
      emit(&binary->left, leftMask);
    };
    switch (binary->op) {
      case AddInt64:
      case SubInt64:
      case MulInt64:
        emitPair(lowMask, lowMask);
        return;
      case AndInt64:
        emitPair(
          rightC ? (demandedMask & uint64_t(rightC->value.geti64()))
                 : demandedMask,
          leftC ? (demandedMask & uint64_t(leftC->value.geti64()))
                : demandedMask);
        return;
      case OrInt64:
        emitPair(
          rightC ? (demandedMask & ~uint64_t(rightC->value.geti64()))
                 : demandedMask,
          leftC ? (demandedMask & ~uint64_t(leftC->value.geti64()))
                : demandedMask);
        return;
      case XorInt64:
        emitPair(demandedMask, demandedMask);
        return;
      case ShlInt64:
        if (rightC) {
          emit(&binary->left, demandedMask >> (rightC->value.geti64() & 63));
        } else {
          emitPair(lowMask, 0x3F);
        }
        return;
      case ShrUInt64:
        if (rightC) {
          emit(&binary->left, demandedMask << (rightC->value.geti64() & 63));
        } else {
          emitPair(kFullMask64, 0x3F);
        }
        return;
      case ShrSInt64:
        if (rightC) {
          Index shift = rightC->value.geti64() & 63;
          uint64_t leftMask = demandedMask << shift;
          if (maxBits + shift > 64) {
            leftMask |= uint64_t(1) << 63;
          }
          emit(&binary->left, leftMask);
        } else {
          emitPair(kFullMask64, 0x3F);
        }
        return;
      case RotLInt64:
      case RotRInt64:
        emitPair(kFullMask64, 0x3F);
        return;
      default:
        emitPair(kFullMask64, kFullMask64);
        return;
    }
  }
  if (auto* rmw = curr->dynCast<AtomicRMW>()) {
    uint64_t valMask = rmw->bytes < 8
                         ? uint64_t(Bits::lowBitMask64(rmw->bytes * 8))
                         : kFullMask64;
    emit(&rmw->value, valMask);
    emit(&rmw->ptr, kFullMask64);
    return;
  }
  if (auto* cmpxchg = curr->dynCast<AtomicCmpxchg>()) {
    uint64_t valMask = cmpxchg->bytes < 8
                         ? uint64_t(Bits::lowBitMask64(cmpxchg->bytes * 8))
                         : kFullMask64;
    emit(&cmpxchg->replacement, valMask);
    emit(&cmpxchg->expected, valMask);
    emit(&cmpxchg->ptr, kFullMask64);
    return;
  }
  if (auto* select = curr->dynCast<Select>()) {
    emit(&select->condition, kFullMask64);
    emit(&select->ifFalse, demandedMask);
    emit(&select->ifTrue, demandedMask);
    return;
  }
  if (auto* iff = curr->dynCast<If>()) {
    if (iff->ifFalse) {
      emit(&iff->ifFalse, demandedMask);
    }
    emit(&iff->ifTrue, demandedMask);
    emit(&iff->condition, kFullMask64);
    return;
  }
  if (auto* block = curr->dynCast<Block>()) {
    if (!block->list.empty()) {
      emit(&block->list.back(), demandedMask);
      for (Index i = block->list.size() - 1; i-- > 0;) {
        emit(&block->list[i], kFullMask64);
      }
    }
    return;
  }
  if (auto* loop = curr->dynCast<Loop>()) {
    emit(&loop->body, demandedMask);
    return;
  }
  if (auto* tryTable = curr->dynCast<TryTable>()) {
    emit(&tryTable->body, demandedMask);
    return;
  }
  if (auto* try_ = curr->dynCast<Try>()) {
    for (Index i = try_->catchBodies.size(); i-- > 0;) {
      emit(&try_->catchBodies[i], demandedMask);
    }
    emit(&try_->body, demandedMask);
    return;
  }
  for (auto* childp : ChildIterator(curr).children) {
    emit(childp, kFullMask64);
  }
}

struct NarrowI64 : public WalkerPass<ExpressionStackWalker<NarrowI64>> {
  bool isFunctionParallel() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<NarrowI64>();
  }

  void doWalkFunction(Function* func) {
    simplifyDemandedBits(&func->body);
    resetLocalAnalysis();
    if (synthesizeRotates32(&func->body)) {
      resetLocalAnalysis();
    }
    Super::doWalkFunction(func);
  }

  void visitUnary(Unary* curr) {
    if (curr->op == WrapInt64 && curr->type == Type::i32) {
      if (auto* ret = optimizeWrappedResult(curr)) {
        replaceCurrent(ret);
      }
    }
  }

private:
  std::optional<LocalGraph> localGraph;
  Bits::LocalInfo localInfo;
  Bits::Provider bits{&localInfo};
  bool scannedLocals = false;

  void resetLocalAnalysis() {
    localGraph.reset();
    scannedLocals = false;
    localInfo.clear();
  }

  void ensureLocalGraph() {
    if (!localGraph) {
      localGraph.emplace(getFunction(), getModule());
      localGraph->computeSetInfluences();
    }
  }

  void ensureLocalInfo() {
    if (!scannedLocals) {
      ensureLocalGraph();
      localInfo.scan(
        getFunction(), *getModule(), getPassOptions(), &*localGraph);
      scannedLocals = true;
    }
  }

  EffectAnalyzer effects(Expression* curr) {
    return EffectAnalyzer(getPassOptions(), *getModule(), curr);
  }

  bool hasSignExtKeptBits(Expression* curr, Index keptBits) {
    auto currKeptBits = bits.getSignExtKeptBits(curr);
    return currKeptBits > 0 && currKeptBits <= keptBits;
  }

  // Propagate 64-bit demanded masks top-down within expression trees to strip
  // i64 operations that are identities on the demanded bits (such as redundant
  // inner `& 0xffffffff` or `& 0x7ffff` masks) and fold pure subexpressions
  // that are constant on the demanded bits.
  void simplifyDemandedBits(Expression** rootp) {
    Builder builder(*getModule());
    SmallVector<std::pair<Expression**, uint64_t>, 32> stack;
    stack.emplace_back(rootp, kFullMask64);

    while (!stack.empty()) {
      auto [currp, demandedMask] = stack.back();
      stack.pop_back();
      auto* curr = *currp;

      auto skipTo = [&](Expression* child) {
        *currp = child;
        stack.emplace_back(currp, demandedMask);
      };
      auto foldConst = [&](int64_t val) {
        *currp = builder.makeConst(Literal(val));
      };
      auto emit = [&](Expression** childp, uint64_t mask) {
        stack.emplace_back(childp, mask);
      };

      if (curr->type == Type::i64 && demandedMask != kFullMask64) {
        if (auto* unary = curr->dynCast<Unary>()) {
          if ((unary->op == ExtendS8Int64 &&
               (demandedMask & ~uint64_t(0xFF)) == 0) ||
              (unary->op == ExtendS16Int64 &&
               (demandedMask & ~uint64_t(0xFFFF)) == 0) ||
              (unary->op == ExtendS32Int64 &&
               (demandedMask & ~uint64_t(0xFFFFFFFF)) == 0)) {
            skipTo(unary->value);
            continue;
          }
        } else if (auto* binary = curr->dynCast<Binary>()) {
          auto* leftC = binary->left->dynCast<Const>();
          auto* rightC = binary->right->dynCast<Const>();
          auto maxBits = maxDemandedBits64(demandedMask);
          uint64_t lowMask = uint64_t(Bits::lowBitMask64(maxBits));
          bool simplified = true;
          switch (binary->op) {
            case AddInt64:
              if (rightC && (uint64_t(rightC->value.geti64()) & lowMask) == 0) {
                skipTo(binary->left);
              } else if (leftC &&
                         (uint64_t(leftC->value.geti64()) & lowMask) == 0) {
                skipTo(binary->right);
              } else {
                simplified = false;
              }
              break;
            case SubInt64:
              if (rightC && (uint64_t(rightC->value.geti64()) & lowMask) == 0) {
                skipTo(binary->left);
              } else {
                simplified = false;
              }
              break;
            case MulInt64:
              if (rightC && (uint64_t(rightC->value.geti64()) & lowMask) == 0 &&
                  !effects(binary->left).hasSideEffects()) {
                foldConst(0);
              } else if (leftC &&
                         (uint64_t(leftC->value.geti64()) & lowMask) == 0 &&
                         !effects(binary->right).hasSideEffects()) {
                foldConst(0);
              } else if (rightC &&
                         (uint64_t(rightC->value.geti64()) & lowMask) ==
                           (uint64_t(1) & lowMask)) {
                skipTo(binary->left);
              } else if (leftC && (uint64_t(leftC->value.geti64()) & lowMask) ==
                                    (uint64_t(1) & lowMask)) {
                skipTo(binary->right);
              } else {
                simplified = false;
              }
              break;
            case AndInt64:
              if (rightC &&
                  (demandedMask & uint64_t(rightC->value.geti64())) == 0 &&
                  !effects(binary->left).hasSideEffects()) {
                foldConst(0);
              } else if (rightC && (demandedMask &
                                    ~uint64_t(rightC->value.geti64())) == 0) {
                skipTo(binary->left);
              } else if (leftC &&
                         (demandedMask & uint64_t(leftC->value.geti64())) ==
                           0 &&
                         !effects(binary->right).hasSideEffects()) {
                foldConst(0);
              } else if (leftC && (demandedMask &
                                   ~uint64_t(leftC->value.geti64())) == 0) {
                skipTo(binary->right);
              } else {
                simplified = false;
              }
              break;
            case OrInt64:
              if (rightC &&
                  (demandedMask & ~uint64_t(rightC->value.geti64())) == 0 &&
                  !effects(binary->left).hasSideEffects()) {
                foldConst(rightC->value.geti64());
              } else if (rightC && (demandedMask &
                                    uint64_t(rightC->value.geti64())) == 0) {
                skipTo(binary->left);
              } else if (leftC &&
                         (demandedMask & ~uint64_t(leftC->value.geti64())) ==
                           0 &&
                         !effects(binary->right).hasSideEffects()) {
                foldConst(leftC->value.geti64());
              } else if (leftC &&
                         (demandedMask & uint64_t(leftC->value.geti64())) ==
                           0) {
                skipTo(binary->right);
              } else {
                simplified = false;
              }
              break;
            case XorInt64:
              if (rightC &&
                  (demandedMask & uint64_t(rightC->value.geti64())) == 0) {
                skipTo(binary->left);
              } else if (leftC &&
                         (demandedMask & uint64_t(leftC->value.geti64())) ==
                           0) {
                skipTo(binary->right);
              } else {
                simplified = false;
              }
              break;
            case ShlInt64:
              if (rightC) {
                Index shift = rightC->value.geti64() & 63;
                if (shift == 0) {
                  skipTo(binary->left);
                } else if (shift >= maxBits &&
                           !effects(binary->left).hasSideEffects()) {
                  foldConst(0);
                } else {
                  simplified = false;
                }
              } else {
                simplified = false;
              }
              break;
            case ShrUInt64:
              if (rightC) {
                Index shift = rightC->value.geti64() & 63;
                if (shift == 0) {
                  skipTo(binary->left);
                } else if ((demandedMask << shift) == 0 &&
                           !effects(binary->left).hasSideEffects()) {
                  foldConst(0);
                } else {
                  simplified = false;
                }
              } else {
                simplified = false;
              }
              break;
            case ShrSInt64:
            case RotLInt64:
            case RotRInt64:
              if (rightC && (rightC->value.geti64() & 63) == 0) {
                skipTo(binary->left);
              } else {
                simplified = false;
              }
              break;
            default:
              simplified = false;
              break;
          }
          if (simplified) {
            continue;
          }
        }
      }
      forEachDemandedChild(curr, demandedMask, emit);
    }
  }

  // Synthesize i32.rotl from 32-bit rotates emulated in i64 (including mixed
  // wrapped i32.or forms, optional `& 0xffffffff`, commuted arms, and
  // consecutive local.tee / local.get pairs where dead tees are dropped).
  Expression* trySynthesizeRotate32(Binary* orBin,
                                    bool low32Only,
                                    Builder& builder) {
    bool parentIs32 = orBin->op == OrInt32;
    if ((parentIs32 && orBin->type != Type::i32) ||
        (!parentIs32 && orBin->type != Type::i64)) {
      return nullptr;
    }
    struct ShiftArm {
      Expression* unmaskedBase = nullptr;
      Index shift = 0;
      bool isLeft = false;
      bool maskedTo32 = false;
      bool inputTruncatedTo32 = false;
    };
    auto parseArm = [&](Expression* expr, ShiftArm& arm) -> bool {
      bool outerWrapped = false;
      bool outerMasked32 = false;
      if (parentIs32) {
        if (auto* u = expr->dynCast<Unary>(); u && u->op == WrapInt64) {
          expr = u->value;
          outerWrapped = true;
        }
      }
      if (!parentIs32 || outerWrapped) {
        if (auto* inner = stripMask32(expr)) {
          expr = inner;
          outerMasked32 = true;
        }
      }
      auto* bin = expr->dynCast<Binary>();
      if (!bin) {
        return false;
      }
      auto* c = bin->right->dynCast<Const>();
      if (!c) {
        return false;
      }
      if (parentIs32 && !outerWrapped && !outerMasked32 &&
          (bin->op == ShlInt32 || bin->op == ShrUInt32)) {
        Index shift = c->value.geti32() & 31;
        auto* wrap = bin->left->dynCast<Unary>();
        if (shift == 0 || !wrap || wrap->op != WrapInt64) {
          return false;
        }
        auto* unmasked = stripMask32(wrap->value);
        arm.unmaskedBase = unmasked ? unmasked : wrap->value;
        arm.shift = shift;
        arm.isLeft = bin->op == ShlInt32;
        arm.maskedTo32 = true;
        arm.inputTruncatedTo32 = true;
        return true;
      }
      if ((!parentIs32 || outerWrapped) &&
          (bin->op == ShlInt64 || bin->op == ShrUInt64)) {
        Index shift = c->value.geti64() & 63;
        if (shift == 0 || shift >= 32) {
          return false;
        }
        auto* unmasked = stripMask32(bin->left);
        arm.unmaskedBase = unmasked ? unmasked : bin->left;
        arm.shift = shift;
        arm.isLeft = bin->op == ShlInt64;
        arm.maskedTo32 = outerMasked32 || parentIs32;
        arm.inputTruncatedTo32 = unmasked != nullptr;
        return true;
      }
      return false;
    };

    ShiftArm leftArm, rightArm;
    if (!parseArm(orBin->left, leftArm) || !parseArm(orBin->right, rightArm) ||
        leftArm.isLeft == rightArm.isLeft ||
        leftArm.shift + rightArm.shift != 32) {
      return nullptr;
    }
    const auto& shlArm = leftArm.isLeft ? leftArm : rightArm;
    const auto& shrArm = leftArm.isLeft ? rightArm : leftArm;
    if (!parentIs32 && !low32Only && !shlArm.maskedTo32) {
      return nullptr;
    }

    auto fitsUnsigned32 = [&](Expression* expr) {
      if (stripMask32(expr)) {
        return true;
      }
      ensureLocalInfo();
      return bits.getMaxBits(expr) <= 32;
    };

    Expression* input64 = nullptr;
    auto* tee = leftArm.unmaskedBase->dynCast<LocalSet>();
    auto* get = rightArm.unmaskedBase->dynCast<LocalGet>();
    if (tee && tee->isTee() && get && tee->index == get->index) {
      if (!shrArm.inputTruncatedTo32 && !fitsUnsigned32(tee->value)) {
        return nullptr;
      }
      ensureLocalGraph();
      const auto& influences = localGraph->getSetInfluences(tee);
      const auto& sets = localGraph->getSets(get);
      bool teeOnlyUsedByGet = influences.size() == 1 &&
                              *influences.begin() == get && sets.size() == 1 &&
                              *sets.begin() == tee;
      if (teeOnlyUsedByGet) {
        auto* unmasked = stripMask32(tee->value);
        input64 = unmasked ? unmasked : tee->value;
      } else {
        input64 = tee;
      }
    } else if (ExpressionAnalyzer::equal(leftArm.unmaskedBase,
                                         rightArm.unmaskedBase) &&
               !effects(leftArm.unmaskedBase).hasSideEffects()) {
      if (!shrArm.inputTruncatedTo32 && !fitsUnsigned32(shrArm.unmaskedBase)) {
        return nullptr;
      }
      input64 = leftArm.unmaskedBase;
    } else {
      return nullptr;
    }

    auto* rotl = builder.makeBinary(
      RotLInt32,
      builder.makeUnary(WrapInt64, input64),
      builder.makeConst(Literal(int32_t(shlArm.shift))));
    return parentIs32 ? static_cast<Expression*>(rotl)
                      : builder.makeUnary(ExtendUInt32, rotl);
  }

  bool synthesizeRotates32(Expression** rootp) {
    if (getPassOptions().targetJS) {
      return false;
    }
    bool changed = false;
    Builder builder(*getModule());
    SmallVector<std::pair<Expression**, uint64_t>, 32> stack;
    stack.emplace_back(rootp, kFullMask64);
    while (!stack.empty()) {
      auto [currp, demandedMask] = stack.back();
      stack.pop_back();
      auto* curr = *currp;
      if (auto* bin = curr->dynCast<Binary>();
          bin && (bin->op == OrInt64 || bin->op == OrInt32)) {
        bool low32Only = (demandedMask & ~uint64_t(0xFFFFFFFF)) == 0;
        if (auto* rot = trySynthesizeRotate32(bin, low32Only, builder)) {
          *currp = rot;
          changed = true;
          auto* rotBin = rot->dynCast<Unary>()
                           ? rot->cast<Unary>()->value->cast<Binary>()
                           : rot->cast<Binary>();
          stack.emplace_back(&rotBin->left->cast<Unary>()->value, 0xFFFFFFFFu);
          continue;
        }
      }
      forEachDemandedChild(
        curr, demandedMask, [&](Expression** cp, uint64_t m) {
          stack.emplace_back(cp, m);
        });
    }
    return changed;
  }

  // Given an i32.wrap_i64 operation, see if we can eliminate it or push it
  // down past 64-bit operations so that as much math as possible runs in 32
  // bits, e.g.:
  //
  //  int32_t(int64_t(x))               => x                 (extend, then wrap)
  //  int32_t(int64_t(x) + int64_t(10)) => x + int32_t(10)            (also add)
  //  int32_t(y + int64_t(10))          => int32_t(y) + int32_t(10)
  //
  // We propagate a 32-bit demanded-bits mask top-down and run a bottom-up
  // cost-based DP over the expression tree so we convert subtrees whenever
  // doing so does not increase the instruction count (or replaces an expensive
  // 64-bit div/rem when not shrinking), and wrap remaining i64 leaves.
  Expression* optimizeWrappedResult(Unary* wrap) {
    assert(wrap->op == WrapInt64);

    if (wrap->value->type != Type::i64) {
      // Leave unreachability for other passes.
      return nullptr;
    }

    ensureLocalInfo();

    // Check if the parent will already eliminate (or fuse) this wrap in
    // OptimizeInstructions. If so, removing the outer wrap does not save an
    // instruction, so we only want to transform if we achieve a net reduction
    // (or zero cost with inner removals) rather than just pushing the wrap
    // onto a leaf.
    bool parentEliminatesWrap = false;
    if (auto* parent = getParent()) {
      if (auto* store = parent->dynCast<Store>()) {
        if (store->value == wrap) {
          parentEliminatesWrap = true;
        }
      } else if (auto* parentUnary = parent->dynCast<Unary>()) {
        if (parentUnary->op == EqZInt32 &&
            bits.getMaxBits(wrap->value) <= 32) {
          parentEliminatesWrap = true;
        } else if (parentUnary->op == ExtendSInt32 &&
                   (bits.getMaxBits(wrap->value) <= 31 ||
                    getModule()->features.hasSignExt())) {
          parentEliminatesWrap = true;
        } else if (parentUnary->op == ExtendUInt32 &&
                   bits.getMaxBits(wrap->value) <= 32) {
          parentEliminatesWrap = true;
        }
      }
    }

    auto maxDemandedBits = [](uint32_t mask) -> Index {
      return mask ? 32 - Bits::countLeadingZeroes(mask) : 0;
    };

    auto fitsInSigned32 = [&](Expression* curr) -> bool {
      if (auto* c = curr->dynCast<Const>()) {
        int64_t val = c->value.geti64();
        return int64_t(int32_t(val)) == val;
      }
      return bits.getMaxBits(curr) <= 31 || hasSignExtKeptBits(curr, 32);
    };

    auto cannotOverflowDivS32 = [&](Expression* left,
                                    Expression* right) -> bool {
      // i32.div_s traps on INT32_MIN / -1, whereas i64.div_s does not.
      bool leftNotMin = bits.getMaxBits(left) <= 31 ||
                        hasSignExtKeptBits(left, 31) ||
                        (left->is<Const>() &&
                         left->cast<Const>()->value.geti64() !=
                           std::numeric_limits<int32_t>::min());
      bool rightNotNegOne =
        bits.getMaxBits(right) <= 31 ||
        (right->is<Const>() && right->cast<Const>()->value.geti64() != -1);
      return leftNotMin || rightNotNegOne;
    };

    // Lazily scan branches inside wrap->value only if we encounter a named
    // Block, to avoid any overhead in the common case and avoid quadratic
    // rescans on nested blocks.
    struct NamedBlockScanner
      : public ExpressionStackWalker<
          NamedBlockScanner,
          UnifiedExpressionVisitor<NamedBlockScanner>> {
      std::unordered_map<Name, SmallVector<Break*, 2>> breaks;
      std::unordered_set<Name> invalidTargets;

      void visitExpression(Expression* curr) {
        if (auto* br = curr->dynCast<Break>()) {
          if (!br->value) {
            invalidTargets.insert(br->name);
            return;
          }
          if (br->condition) {
            // Conditional br_if falls through with its value if not taken, so
            // we can only change its value type if it is immediately dropped.
            auto* parent = getParent();
            if (!parent || !parent->is<Drop>()) {
              invalidTargets.insert(br->name);
              return;
            }
          }
          breaks[br->name].push_back(br);
          return;
        }
        // Any other construct targeting a label (Switch, TryTable, Resume,
        // BrOn, etc.) prevents changing that block's result type.
        BranchUtils::operateOnScopeNameUses(
          curr, [&](Name& name) { invalidTargets.insert(name); });
      }
    };
    std::optional<NamedBlockScanner> namedBlocks;
    auto ensureNamedBlocks = [&]() {
      if (!namedBlocks) {
        namedBlocks.emplace();
        namedBlocks->walk(wrap->value);
      }
    };

    enum class Action : uint8_t {
      Wrap,
      Const,
      Skip,
      Unary,
      Binary,
      ShrS31,
      Load,
      ArrayLoad,
      SIMDExtract,
      Block,
      // Simply update curr->type to Type::i32 (Select, If, Loop, TryTable,
      // Try, AtomicRMW, AtomicCmpxchg).
      SetTypeI32,
    };

    struct Node {
      Expression** currp = nullptr;
      uint32_t demandedMask = 0;
      Action action = Action::Wrap;
      union {
        int32_t constVal = 0;
        UnaryOp unaryOp;
        BinaryOp binaryOp;
      };
      Index firstChild = 0;
      Index numChildren = 0;
      int selfDelta = 0;
      int selfConverted = 0;
      int bestDelta = 1;
      int bestConverted = 0;

      Node() = default;
      Node(Expression** currp, uint32_t demandedMask)
        : currp(currp), demandedMask(demandedMask) {}
    };

    SmallVector<Node, 16> nodes;
    // TODO: Narrow this initial mask when the parent observes fewer than 32
    // bits (e.g. 8/16-bit Store/ArrayStore, packed i8/i16 ArraySet/StructSet,
    // constant-masked i32.and, or constant i32.shl).
    nodes.emplace_back(&wrap->value, 0xFFFFFFFFu);

    // Step 1: Expand nodes top-down (BFS order). Because children of node i
    // are appended contiguously after i, indices [firstChild, firstChild +
    // numChildren) are all > i, so reverse iteration is valid bottom-up order.
    for (Index i = 0; i < nodes.size(); i++) {
      auto* currp = nodes[i].currp;
      auto demandedMask = nodes[i].demandedMask;
      auto* curr = *currp;
      if (curr->type != Type::i64) {
        continue;
      }

      auto finish = [&](Action action,
                        int selfDelta,
                        int selfConverted,
                        Index firstChild,
                        Index numChildren) {
        nodes[i].action = action;
        nodes[i].selfDelta = selfDelta;
        nodes[i].selfConverted = selfConverted;
        nodes[i].firstChild = firstChild;
        nodes[i].numChildren = numChildren;
      };

      if (auto* c = curr->dynCast<Const>()) {
        nodes[i].constVal = int32_t(c->value.getInteger());
        finish(Action::Const, 0, 1, 0, 0);
      } else if (auto* unary = curr->dynCast<Unary>()) {
        switch (unary->op) {
          case ExtendSInt32:
          case ExtendUInt32: {
            // Child is already i32; just skip the extend.
            finish(Action::Skip, -1, 1, 0, 0);
            break;
          }
          case ExtendS32Int64: {
            // Sign-extending from 32 bits does not affect the low 32 bits.
            Index first = nodes.size();
            nodes.emplace_back(&unary->value, demandedMask);
            finish(Action::Skip, -1, 1, first, 1);
            break;
          }
          case ExtendS8Int64: {
            Index first = nodes.size();
            if ((demandedMask & 0xFFFFFF00u) == 0) {
              nodes.emplace_back(&unary->value, demandedMask);
              finish(Action::Skip, -1, 1, first, 1);
            } else {
              nodes.emplace_back(&unary->value,
                                 (demandedMask & 0xFFu) | 0x80u);
              nodes[i].unaryOp = ExtendS8Int32;
              finish(Action::Unary, 0, 1, first, 1);
            }
            break;
          }
          case ExtendS16Int64: {
            Index first = nodes.size();
            if ((demandedMask & 0xFFFF0000u) == 0) {
              nodes.emplace_back(&unary->value, demandedMask);
              finish(Action::Skip, -1, 1, first, 1);
            } else {
              nodes.emplace_back(&unary->value,
                                 (demandedMask & 0xFFFFu) | 0x8000u);
              nodes[i].unaryOp = ExtendS16Int32;
              finish(Action::Unary, 0, 1, first, 1);
            }
            break;
          }
          case PopcntInt64: {
            if (bits.getMaxBits(unary->value) <= 32) {
              Index first = nodes.size();
              nodes.emplace_back(&unary->value, 0xFFFFFFFFu);
              nodes[i].unaryOp = PopcntInt32;
              finish(Action::Unary, 0, 1, first, 1);
            }
            break;
          }
          default:
            break;
        }
      } else if (auto* binary = curr->dynCast<Binary>()) {
        auto* leftC = binary->left->dynCast<Const>();
        auto* rightC = binary->right->dynCast<Const>();
        auto maxBitsDemanded = maxDemandedBits(demandedMask);
        uint32_t lowMask = uint32_t(Bits::lowBitMask(maxBitsDemanded));

        auto convertBinary = [&](BinaryOp op,
                                 uint32_t leftMask,
                                 uint32_t rightMask) {
          Index first = nodes.size();
          nodes.emplace_back(&binary->left, leftMask);
          nodes.emplace_back(&binary->right, rightMask);
          nodes[i].binaryOp = op;
          finish(Action::Binary, 0, 1, first, 2);
        };
        auto skipToChild = [&](Expression** childp, uint32_t childMask) {
          Index first = nodes.size();
          nodes.emplace_back(childp, childMask);
          finish(Action::Skip, -2, 1, first, 1);
        };
        auto foldToConst = [&](int32_t val) {
          nodes[i].constVal = val;
          finish(Action::Const, -2, 1, 0, 0);
        };

        switch (binary->op) {
          case AddInt64: {
            if (rightC && (uint32_t(rightC->value.geti64()) & lowMask) == 0) {
              skipToChild(&binary->left, demandedMask);
            } else if (leftC &&
                       (uint32_t(leftC->value.geti64()) & lowMask) == 0) {
              skipToChild(&binary->right, demandedMask);
            } else {
              // TODO: Reassociate op(x, op(y, C)) -> op(op(x, y), C) for
              // associative/commutative ops (especially i64.add, common in
              // indexed accesses like wrap(base + (idx + C))) so the outer
              // constant op can narrow without adding an extra wrap.
              convertBinary(AddInt32, lowMask, lowMask);
            }
            break;
          }
          case SubInt64: {
            if (rightC && (uint32_t(rightC->value.geti64()) & lowMask) == 0) {
              skipToChild(&binary->left, demandedMask);
            } else {
              convertBinary(SubInt32, lowMask, lowMask);
            }
            break;
          }
          case MulInt64: {
            if (rightC && (uint32_t(rightC->value.geti64()) & lowMask) == 0 &&
                !effects(binary->left).hasSideEffects()) {
              foldToConst(0);
            } else if (leftC &&
                       (uint32_t(leftC->value.geti64()) & lowMask) == 0 &&
                       !effects(binary->right).hasSideEffects()) {
              foldToConst(0);
            } else if (rightC &&
                       (uint32_t(rightC->value.geti64()) & lowMask) ==
                         (1u & lowMask)) {
              skipToChild(&binary->left, demandedMask);
            } else if (leftC && (uint32_t(leftC->value.geti64()) & lowMask) ==
                                  (1u & lowMask)) {
              skipToChild(&binary->right, demandedMask);
            } else {
              convertBinary(MulInt32, lowMask, lowMask);
            }
            break;
          }
          case AndInt64: {
            if (rightC) {
              uint32_t mask = uint32_t(rightC->value.geti64());
              if ((demandedMask & mask) == 0 &&
                  !effects(binary->left).hasSideEffects()) {
                foldToConst(0);
                break;
              }
              if ((demandedMask & ~mask) == 0) {
                skipToChild(&binary->left, demandedMask);
                break;
              }
            }
            if (leftC) {
              uint32_t mask = uint32_t(leftC->value.geti64());
              if ((demandedMask & mask) == 0 &&
                  !effects(binary->right).hasSideEffects()) {
                foldToConst(0);
                break;
              }
              if ((demandedMask & ~mask) == 0) {
                skipToChild(&binary->right, demandedMask);
                break;
              }
            }
            // TODO: Once Bits::Provider tracks KnownBits (zero/one masks),
            // also clear bits known-zero in non-constant peer operands.
            uint32_t leftMask =
              rightC ? (demandedMask & uint32_t(rightC->value.geti64()))
                     : demandedMask;
            uint32_t rightMask =
              leftC ? (demandedMask & uint32_t(leftC->value.geti64()))
                    : demandedMask;
            convertBinary(AndInt32, leftMask, rightMask);
            break;
          }
          case OrInt64: {
            if (rightC) {
              uint32_t mask = uint32_t(rightC->value.geti64());
              if ((demandedMask & ~mask) == 0 &&
                  !effects(binary->left).hasSideEffects()) {
                foldToConst(int32_t(mask));
                break;
              }
              if ((demandedMask & mask) == 0) {
                skipToChild(&binary->left, demandedMask);
                break;
              }
            }
            if (leftC) {
              uint32_t mask = uint32_t(leftC->value.geti64());
              if ((demandedMask & ~mask) == 0 &&
                  !effects(binary->right).hasSideEffects()) {
                foldToConst(int32_t(mask));
                break;
              }
              if ((demandedMask & mask) == 0) {
                skipToChild(&binary->right, demandedMask);
                break;
              }
            }
            uint32_t leftMask =
              rightC ? (demandedMask & ~uint32_t(rightC->value.geti64()))
                     : demandedMask;
            uint32_t rightMask =
              leftC ? (demandedMask & ~uint32_t(leftC->value.geti64()))
                    : demandedMask;
            convertBinary(OrInt32, leftMask, rightMask);
            break;
          }
          case XorInt64: {
            if (rightC && (demandedMask & uint32_t(rightC->value.geti64())) ==
                            0) {
              skipToChild(&binary->left, demandedMask);
            } else if (leftC &&
                       (demandedMask & uint32_t(leftC->value.geti64())) == 0) {
              skipToChild(&binary->right, demandedMask);
            } else {
              convertBinary(XorInt32, demandedMask, demandedMask);
            }
            break;
          }
          case ShlInt64: {
            if (rightC) {
              Index shift = rightC->value.geti64() & 63;
              if (shift == 0) {
                skipToChild(&binary->left, demandedMask);
              } else if (shift >= maxBitsDemanded &&
                         !effects(binary->left).hasSideEffects()) {
                foldToConst(0);
              } else if (shift < 32) {
                convertBinary(ShlInt32, demandedMask >> shift, 0xFFFFFFFFu);
              }
            } else if (bits.getMaxBits(binary->right) <= 5) {
              convertBinary(ShlInt32, lowMask, 0x1Fu);
            }
            break;
          }
          case ShrUInt64: {
            if (rightC) {
              Index shift = rightC->value.geti64() & 63;
              if (shift == 0) {
                skipToChild(&binary->left, demandedMask);
              } else if (shift < 32 && (maxBitsDemanded + shift <= 32 ||
                                        bits.getMaxBits(binary->left) <= 32)) {
                convertBinary(ShrUInt32, demandedMask << shift, 0xFFFFFFFFu);
              } else if (shift >= 32 && bits.getMaxBits(binary->left) <= 32 &&
                         !effects(binary->left).hasSideEffects()) {
                foldToConst(0);
              }
            } else if (bits.getMaxBits(binary->left) <= 32 &&
                       bits.getMaxBits(binary->right) <= 5) {
              convertBinary(ShrUInt32, 0xFFFFFFFFu, 0x1Fu);
            }
            break;
          }
          case ShrSInt64: {
            if (rightC) {
              Index shift = rightC->value.geti64() & 63;
              if (shift == 0) {
                skipToChild(&binary->left, demandedMask);
              } else if (shift < 32 && (maxBitsDemanded + shift <= 32 ||
                                        bits.getMaxBits(binary->left) <= 32)) {
                convertBinary(ShrUInt32, demandedMask << shift, 0xFFFFFFFFu);
              } else if (shift < 32 && fitsInSigned32(binary->left)) {
                convertBinary(ShrSInt32, 0xFFFFFFFFu, 0xFFFFFFFFu);
              } else if (shift >= 32) {
                if (bits.getMaxBits(binary->left) <= 32 &&
                    !effects(binary->left).hasSideEffects()) {
                  foldToConst(0);
                } else if (fitsInSigned32(binary->left)) {
                  Index first = nodes.size();
                  nodes.emplace_back(&binary->left, 0xFFFFFFFFu);
                  finish(Action::ShrS31, 0, 1, first, 1);
                }
              }
            } else if (bits.getMaxBits(binary->right) <= 5) {
              if (bits.getMaxBits(binary->left) <= 32) {
                convertBinary(ShrUInt32, 0xFFFFFFFFu, 0x1Fu);
              } else if (fitsInSigned32(binary->left)) {
                convertBinary(ShrSInt32, 0xFFFFFFFFu, 0x1Fu);
              }
            }
            break;
          }
          case DivUInt64: {
            if (bits.getMaxBits(binary->left) <= 32 &&
                bits.getMaxBits(binary->right) <= 32) {
              convertBinary(DivUInt32, 0xFFFFFFFFu, 0xFFFFFFFFu);
            }
            break;
          }
          case DivSInt64: {
            if (bits.getMaxBits(binary->left) <= 32 &&
                bits.getMaxBits(binary->right) <= 32) {
              convertBinary(DivUInt32, 0xFFFFFFFFu, 0xFFFFFFFFu);
            } else if (fitsInSigned32(binary->left) &&
                       fitsInSigned32(binary->right) &&
                       cannotOverflowDivS32(binary->left, binary->right)) {
              convertBinary(DivSInt32, 0xFFFFFFFFu, 0xFFFFFFFFu);
            }
            break;
          }
          case RemUInt64: {
            if (bits.getMaxBits(binary->left) <= 32 &&
                bits.getMaxBits(binary->right) <= 32) {
              convertBinary(RemUInt32, 0xFFFFFFFFu, 0xFFFFFFFFu);
            }
            break;
          }
          case RemSInt64: {
            if (bits.getMaxBits(binary->left) <= 32 &&
                bits.getMaxBits(binary->right) <= 32) {
              convertBinary(RemUInt32, 0xFFFFFFFFu, 0xFFFFFFFFu);
            } else if (fitsInSigned32(binary->left) &&
                       fitsInSigned32(binary->right)) {
              convertBinary(RemSInt32, 0xFFFFFFFFu, 0xFFFFFFFFu);
            }
            break;
          }
          case RotLInt64:
          case RotRInt64: {
            if (rightC && (rightC->value.geti64() & 63) == 0) {
              skipToChild(&binary->left, demandedMask);
            }
            break;
          }
          default:
            break;
        }
      } else if (auto* load = curr->dynCast<Load>()) {
        if (load->bytes <= 4 ||
            (!load->isAtomic() && getPassOptions().trapsNeverHappen)) {
          finish(Action::Load, 0, 1, 0, 0);
        }
      } else if (auto* load = curr->dynCast<ArrayLoad>()) {
        if (load->bytes <= 4 || getPassOptions().trapsNeverHappen) {
          finish(Action::ArrayLoad, 0, 1, 0, 0);
        }
      } else if (auto* rmw = curr->dynCast<AtomicRMW>()) {
        if (rmw->bytes <= 4) {
          Index first = nodes.size();
          uint32_t valueMask = uint32_t(Bits::lowBitMask(rmw->bytes * 8));
          nodes.emplace_back(&rmw->value, valueMask);
          finish(Action::SetTypeI32, 0, 1, first, 1);
        }
      } else if (auto* cmpxchg = curr->dynCast<AtomicCmpxchg>()) {
        if (cmpxchg->bytes <= 4) {
          Index first = nodes.size();
          uint32_t valueMask = uint32_t(Bits::lowBitMask(cmpxchg->bytes * 8));
          nodes.emplace_back(&cmpxchg->expected, valueMask);
          nodes.emplace_back(&cmpxchg->replacement, valueMask);
          finish(Action::SetTypeI32, 0, 1, first, 2);
        }
      } else if (auto* extract = curr->dynCast<SIMDExtract>()) {
        if (extract->op == ExtractLaneVecI64x2) {
          finish(Action::SIMDExtract, 0, 1, 0, 0);
        }
      } else if (auto* select = curr->dynCast<Select>()) {
        Index first = nodes.size();
        nodes.emplace_back(&select->ifTrue, demandedMask);
        nodes.emplace_back(&select->ifFalse, demandedMask);
        finish(Action::SetTypeI32, 0, 0, first, 2);
      } else if (auto* iff = curr->dynCast<If>()) {
        Index first = nodes.size();
        if (iff->ifTrue->type == Type::i64) {
          nodes.emplace_back(&iff->ifTrue, demandedMask);
        }
        if (iff->ifFalse && iff->ifFalse->type == Type::i64) {
          nodes.emplace_back(&iff->ifFalse, demandedMask);
        }
        Index count = nodes.size() - first;
        if (count > 0) {
          finish(Action::SetTypeI32, 0, 0, first, count);
        }
      } else if (auto* block = curr->dynCast<Block>()) {
        if (!block->list.empty()) {
          if (!block->name.is()) {
            if (block->list.back()->type == Type::i64) {
              Index first = nodes.size();
              nodes.emplace_back(&block->list.back(), demandedMask);
              finish(Action::Block, 0, 0, first, 1);
            }
          } else {
            ensureNamedBlocks();
            if (!namedBlocks->invalidTargets.count(block->name)) {
              Index first = nodes.size();
              if (block->list.back()->type == Type::i64) {
                nodes.emplace_back(&block->list.back(), demandedMask);
              }
              auto it = namedBlocks->breaks.find(block->name);
              if (it != namedBlocks->breaks.end()) {
                for (auto* br : it->second) {
                  if (br->value->type == Type::i64) {
                    nodes.emplace_back(&br->value, demandedMask);
                  }
                }
              }
              Index count = nodes.size() - first;
              if (count > 0) {
                finish(Action::Block, 0, 0, first, count);
              }
            }
          }
        }
      } else if (auto* loop = curr->dynCast<Loop>()) {
        if (loop->body->type == Type::i64) {
          Index first = nodes.size();
          nodes.emplace_back(&loop->body, demandedMask);
          finish(Action::SetTypeI32, 0, 0, first, 1);
        }
      } else if (auto* tryTable = curr->dynCast<TryTable>()) {
        if (tryTable->body->type == Type::i64) {
          Index first = nodes.size();
          nodes.emplace_back(&tryTable->body, demandedMask);
          finish(Action::SetTypeI32, 0, 0, first, 1);
        }
      } else if (auto* try_ = curr->dynCast<Try>()) {
        Index first = nodes.size();
        if (try_->body->type == Type::i64) {
          nodes.emplace_back(&try_->body, demandedMask);
        }
        for (auto& catchBody : try_->catchBodies) {
          if (catchBody->type == Type::i64) {
            nodes.emplace_back(&catchBody, demandedMask);
          }
        }
        Index count = nodes.size() - first;
        if (count > 0) {
          finish(Action::SetTypeI32, 0, 0, first, count);
        }
      }
    }

    // Step 2: Bottom-up DP to choose whether to convert each subtree or wrap
    // it directly as an i64 leaf.
    for (Index i = nodes.size(); i-- > 0;) {
      auto& node = nodes[i];
      if (node.action == Action::Wrap) {
        node.bestDelta = 1;
        node.bestConverted = 0;
        continue;
      }
      int delta = node.selfDelta;
      int converted = node.selfConverted;
      for (Index c = 0; c < node.numChildren; c++) {
        const auto& child = nodes[node.firstChild + c];
        delta += child.bestDelta;
        converted += child.bestConverted;
      }
      bool isExpensiveDivRem =
        node.action == Action::Binary &&
        (node.binaryOp == DivUInt32 || node.binaryOp == DivSInt32 ||
         node.binaryOp == RemUInt32 || node.binaryOp == RemSInt32);
      int maxDelta =
        (isExpensiveDivRem && getPassOptions().shrinkLevel == 0) ? 2 : 1;
      if (delta < 1 || (delta <= maxDelta && converted > 0)) {
        node.bestDelta = delta;
        node.bestConverted = converted;
      } else {
        node.action = Action::Wrap;
        node.bestDelta = 1;
        node.bestConverted = 0;
      }
    }

    if (nodes[0].action == Action::Wrap) {
      return nullptr;
    }
    if (parentEliminatesWrap && nodes[0].bestDelta > 0) {
      return nullptr;
    }

    // Step 3: Apply the selected actions top-down, stopping at Wrap nodes so
    // their i64 children remain untouched.
    Builder builder(*getModule());
    SmallVector<Index, 16> applyStack;
    applyStack.push_back(0);
    while (!applyStack.empty()) {
      Index idx = applyStack.back();
      applyStack.pop_back();
      auto& node = nodes[idx];
      switch (node.action) {
        case Action::Wrap: {
          *node.currp = builder.makeUnary(WrapInt64, *node.currp);
          continue;
        }
        case Action::Const: {
          if (auto* c = (*node.currp)->dynCast<Const>()) {
            c->value = Literal(node.constVal);
            c->type = Type::i32;
          } else {
            *node.currp = builder.makeConst(Literal(node.constVal));
          }
          break;
        }
        case Action::Skip: {
          if (node.numChildren == 0) {
            // ExtendSInt32 / ExtendUInt32: child is already i32.
            *node.currp = (*node.currp)->cast<Unary>()->value;
          } else {
            assert(node.numChildren == 1);
            auto& child = nodes[node.firstChild];
            *node.currp = *child.currp;
            child.currp = node.currp;
          }
          break;
        }
        case Action::Unary: {
          auto* unary = (*node.currp)->cast<Unary>();
          unary->op = node.unaryOp;
          unary->type = Type::i32;
          break;
        }
        case Action::Binary: {
          auto* binary = (*node.currp)->cast<Binary>();
          binary->op = node.binaryOp;
          binary->type = Type::i32;
          break;
        }
        case Action::ShrS31: {
          auto* binary = (*node.currp)->cast<Binary>();
          binary->op = ShrSInt32;
          binary->type = Type::i32;
          auto* c = binary->right->cast<Const>();
          c->value = Literal(int32_t(31));
          c->type = Type::i32;
          break;
        }
        case Action::Load: {
          auto* load = (*node.currp)->cast<Load>();
          if (load->bytes == 8) {
            load->bytes = 4;
            if (load->align > 4) {
              load->align = 4;
            }
          }
          if (load->bytes == 4) {
            load->signed_ = false;
          }
          load->type = Type::i32;
          break;
        }
        case Action::ArrayLoad: {
          auto* load = (*node.currp)->cast<ArrayLoad>();
          if (load->bytes == 8) {
            load->bytes = 4;
            if (load->align > 4) {
              load->align = 4;
            }
          }
          if (load->bytes == 4) {
            load->signed_ = false;
          }
          load->type = Type::i32;
          break;
        }
        case Action::SIMDExtract: {
          auto* extract = (*node.currp)->cast<SIMDExtract>();
          extract->op = ExtractLaneVecI32x4;
          extract->index *= 2;
          extract->type = Type::i32;
          break;
        }
        case Action::Block: {
          auto* block = (*node.currp)->cast<Block>();
          block->type = Type::i32;
          if (block->name.is()) {
            auto it = namedBlocks->breaks.find(block->name);
            if (it != namedBlocks->breaks.end()) {
              for (auto* br : it->second) {
                if (br->type == Type::i64) {
                  br->type = Type::i32;
                }
              }
            }
          }
          break;
        }
        case Action::SetTypeI32: {
          (*node.currp)->type = Type::i32;
          break;
        }
      }
      for (Index c = 0; c < node.numChildren; c++) {
        applyStack.push_back(node.firstChild + c);
      }
    }

    return wrap->value;
  }
};

} // anonymous namespace

Pass* createNarrowI64Pass() { return new NarrowI64(); }

} // namespace wasm
