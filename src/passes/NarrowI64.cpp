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

#include <ir/bits.h>
#include <pass.h>
#include <support/small_vector.h>
#include <wasm-builder.h>
#include <wasm-traversal.h>
#include <wasm.h>

namespace wasm {

namespace {

struct NarrowI64 : public WalkerPass<ExpressionStackWalker<NarrowI64>> {
  bool isFunctionParallel() override { return true; }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<NarrowI64>();
  }

  void doWalkFunction(Function* func) {
    scannedLocals = false;
    localInfo.infos.clear();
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
  Bits::LocalInfo localInfo;
  Bits::Provider bits{&localInfo};
  bool scannedLocals = false;

  void ensureLocalInfo() {
    if (!scannedLocals) {
      localInfo.scan(getFunction(), *getModule(), getPassOptions());
      scannedLocals = true;
    }
  }

  // Given an i32.wrap_i64 operation, see if we can eliminate it or push it
  // down past 64-bit operations so that as much math as possible runs in 32
  // bits, e.g.:
  //
  //  int32_t(int64_t(x))               => x                 (extend, then wrap)
  //  int32_t(int64_t(x) + int64_t(10)) => x + int32_t(10)            (also add)
  //  int32_t(y + int64_t(10))          => int32_t(y) + int32_t(10)
  //
  // We run a bottom-up cost-based DP over the expression tree so we convert
  // subtrees whenever doing so does not increase the instruction count, and
  // wrap remaining i64 leaves.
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

    enum class Action : uint8_t {
      Wrap,
      Const,
      Skip,
      Binary,
    };

    struct Node {
      Expression** currp = nullptr;
      Action action = Action::Wrap;
      union {
        int32_t constVal = 0;
        BinaryOp binaryOp;
      };
      Index firstChild = 0;
      Index numChildren = 0;
      int selfDelta = 0;
      int selfConverted = 0;
      int bestDelta = 1;
      int bestConverted = 0;

      Node() = default;
      explicit Node(Expression** currp) : currp(currp) {}
    };

    SmallVector<Node, 16> nodes;
    nodes.emplace_back(&wrap->value);

    // Step 1: Expand nodes top-down (BFS order). Because children of node i
    // are appended contiguously after i, indices [firstChild, firstChild +
    // numChildren) are all > i, so reverse iteration is valid bottom-up order.
    for (Index i = 0; i < nodes.size(); i++) {
      auto* currp = nodes[i].currp;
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
          default:
            break;
        }
      } else if (auto* binary = curr->dynCast<Binary>()) {
        auto convertBinary = [&](BinaryOp op) {
          Index first = nodes.size();
          nodes.emplace_back(&binary->left);
          nodes.emplace_back(&binary->right);
          nodes[i].binaryOp = op;
          finish(Action::Binary, 0, 1, first, 2);
        };

        switch (binary->op) {
          case AddInt64:
            convertBinary(AddInt32);
            break;
          case SubInt64:
            convertBinary(SubInt32);
            break;
          case MulInt64:
            convertBinary(MulInt32);
            break;
          default:
            break;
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
      if (delta < 1 || (delta == 1 && converted > 0)) {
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
          auto* c = (*node.currp)->cast<Const>();
          c->value = Literal(node.constVal);
          c->type = Type::i32;
          break;
        }
        case Action::Skip: {
          // ExtendSInt32 / ExtendUInt32: child is already i32.
          *node.currp = (*node.currp)->cast<Unary>()->value;
          break;
        }
        case Action::Binary: {
          auto* binary = (*node.currp)->cast<Binary>();
          binary->op = node.binaryOp;
          binary->type = Type::i32;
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
