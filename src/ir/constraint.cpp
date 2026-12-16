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

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <variant>

#include "ir/constraint.h"
#include "ir/find_all.h"
#include "ir/gc-type-utils.h"
#include "ir/local-utils.h"
#include "ir/properties.h"
#include "wasm.h"

namespace wasm::constraint {

namespace {

// A relational comparison operator represented as a 3-bit mask over the
// trichotomy {LT, EQ, GT}, together with whether the comparison uses signed
// order, unsigned order, or is order-independent (Eq / Ne).
enum : uint8_t { RelLT = 1, RelEQ = 2, RelGT = 4 };

struct RelOp {
  enum Order { Any, Signed, Unsigned } order;
  uint8_t mask;
};

constexpr std::pair<Abstract::Op, RelOp> RelOps[] = {
  {Abstract::Eq, {RelOp::Any, RelEQ}},
  {Abstract::Ne, {RelOp::Any, RelLT | RelGT}},
  {Abstract::LtS, {RelOp::Signed, RelLT}},
  {Abstract::LeS, {RelOp::Signed, RelLT | RelEQ}},
  {Abstract::GtS, {RelOp::Signed, RelGT}},
  {Abstract::GeS, {RelOp::Signed, RelGT | RelEQ}},
  {Abstract::LtU, {RelOp::Unsigned, RelLT}},
  {Abstract::LeU, {RelOp::Unsigned, RelLT | RelEQ}},
  {Abstract::GtU, {RelOp::Unsigned, RelGT}},
  {Abstract::GeU, {RelOp::Unsigned, RelGT | RelEQ}},
};

std::optional<RelOp> getRelOp(Abstract::Op op) {
  for (auto [relOp, info] : RelOps) {
    if (relOp == op) {
      return info;
    }
  }
  return {};
}

std::optional<Abstract::Op> makeRelOp(RelOp::Order order, uint8_t mask) {
  for (auto [op, info] : RelOps) {
    if (info.mask == mask &&
        (info.order == RelOp::Any || info.order == order)) {
      return op;
    }
  }
  return {};
}

std::optional<RelOp::Order> mergeOrder(RelOp::Order a, RelOp::Order b) {
  if (a == b || b == RelOp::Any) {
    return a;
  }
  if (a == RelOp::Any) {
    return b;
  }
  return {};
}

// Combine two relational ops on the same term using AND (isAnd == true) or OR
// (isAnd == false), returning an equivalent single op if one exists.
std::optional<Abstract::Op>
combineRelOps(Abstract::Op aOp, Abstract::Op bOp, bool isAnd) {
  auto a = getRelOp(aOp);
  auto b = getRelOp(bOp);
  if (!a || !b) {
    return {};
  }
  auto order = mergeOrder(a->order, b->order);
  if (!order) {
    return {};
  }
  return makeRelOp(*order, isAnd ? (a->mask & b->mask) : (a->mask | b->mask));
}

// A strict integer inequality against any value proves a non-overflow bound
// (e.g. x <_s y => x <_s MAX_INT, x >_u y => x >_u 0).
std::optional<Literal> getStrictInequalityBound(Abstract::Op op, Type type) {
  using namespace Abstract;
  switch (op) {
    case LtS:
      return Literal::makeSignedMax(type);
    case GtS:
      return Literal::makeSignedMin(type);
    case LtU:
      return Literal::makeUnsignedMax(type);
    case GtU:
      return Literal::makeZero(type);
    default:
      return {};
  }
}

uint64_t getIntMask(Type type) {
  return type == Type::i32 ? std::numeric_limits<uint32_t>::max()
                           : std::numeric_limits<uint64_t>::max();
}

Literal makeIntLiteral(uint64_t val, Type type) {
  return type == Type::i32 ? Literal(uint32_t(val)) : Literal(val);
}

// A cyclic interval on W-bit unsigned integers (with bitmask |mask| = 2^W - 1),
// representing Empty, Full, or a proper non-empty interval [lo, hi] wrapping
// modulo 2^W (where ((hi + 1) & mask) != lo).
//
// Every integer relational constraint (Eq, Ne, Lt/Le/Gt/Ge signed or unsigned)
// maps directly to a single CyclicSpan.
struct CyclicSpan {
  enum Kind { Empty, Full, Range } kind = Empty;
  uint64_t lo = 0;
  uint64_t hi = 0;
  uint64_t mask = 0;

  static CyclicSpan makeEmpty(uint64_t mask) { return {Empty, 0, 0, mask}; }
  static CyclicSpan makeFull(uint64_t mask) { return {Full, 0, 0, mask}; }
  static CyclicSpan makeRange(uint64_t lo, uint64_t hi, uint64_t mask) {
    lo &= mask;
    hi &= mask;
    if (((hi + 1) & mask) == lo) {
      return makeFull(mask);
    }
    return {Range, lo, hi, mask};
  }

  CyclicSpan invert() const {
    if (kind == Empty) {
      return makeFull(mask);
    }
    if (kind == Full) {
      return makeEmpty(mask);
    }
    return makeRange(hi + 1, lo - 1, mask);
  }

  bool contains(uint64_t x) const {
    if (kind != Range) {
      return kind == Full;
    }
    return ((x - lo) & mask) <= ((hi - lo) & mask);
  }

  bool contains(const CyclicSpan& other) const {
    if (other.kind == Empty || kind == Full) {
      return true;
    }
    if (kind == Empty || other.kind == Full) {
      return false;
    }
    uint64_t len = (hi - lo) & mask;
    uint64_t otherLen = (other.hi - other.lo) & mask;
    uint64_t off = (other.lo - lo) & mask;
    return off <= len && otherLen <= len - off;
  }

  bool hasOverlap(const CyclicSpan& other) const {
    return !invert().contains(other);
  }

  // Return the exact union if it is a single CyclicSpan, or nullopt if there
  // are two disjoint components.
  std::optional<CyclicSpan> exactUnion(const CyclicSpan& other) const {
    if (contains(other)) {
      return *this;
    }
    if (other.contains(*this)) {
      return other;
    }
    bool aReachesB = contains(other.lo) || ((hi + 1) & mask) == other.lo;
    bool bReachesA = other.contains(lo) || ((other.hi + 1) & mask) == lo;
    if (aReachesB && bReachesA) {
      return makeFull(mask);
    }
    if (aReachesB) {
      return makeRange(lo, other.hi, mask);
    }
    if (bReachesA) {
      return makeRange(other.lo, hi, mask);
    }
    return {};
  }

  // Return the exact intersection if it is a single CyclicSpan (via De Morgan).
  std::optional<CyclicSpan> exactIntersection(const CyclicSpan& other) const {
    if (auto u = invert().exactUnion(other.invert())) {
      return u->invert();
    }
    return {};
  }

  SpansU2 toSpans() const {
    if (kind == Empty) {
      return SpansU2{};
    }
    if (kind == Full) {
      return SpansU2{{0, mask}};
    }
    if (lo <= hi) {
      return SpansU2{{lo, hi}};
    }
    return SpansU2{{0, hi}, {lo, mask}};
  }

  // Convert a proper Range back into an equivalent single Constraint, if one
  // exists. Prefer |preferred| when both signed and unsigned representations
  // are exact (i.e. [0, maxSigned] or [minSigned, mask]).
  std::optional<Constraint> toConstraint(Type type,
                                         RelOp::Order preferred) const {
    using namespace Abstract;
    if (kind != Range) {
      return {};
    }
    auto lit = [&](uint64_t v) { return makeIntLiteral(v, type); };
    if (lo == hi) {
      return Constraint{Eq, {lit(lo)}};
    }

    for (bool isSigned :
         {preferred != RelOp::Unsigned, preferred == RelOp::Unsigned}) {
      uint64_t domMax = isSigned ? (mask >> 1) : mask;
      uint64_t domMin = isSigned ? domMax + 1 : 0;
      if (hi == domMax) {
        return Constraint{isSigned ? GeS : GeU, {lit(lo)}};
      }
      if (lo == domMin) {
        return Constraint{isSigned ? LeS : LeU, {lit(hi)}};
      }
    }

    if (((hi + 2) & mask) == lo) {
      return Constraint{Ne, {lit((hi + 1) & mask)}};
    }
    return {};
  }
};

std::optional<CyclicSpan>
getCyclicSpan(const Constraint& c, std::optional<Type> type, bool exact) {
  auto rel = getRelOp(c.op);
  if (!rel) {
    return {};
  }

  auto* cc = std::get_if<Literal>(&c.term);
  if (cc) {
    assert(!type || *type == cc->type);
    type = cc->type;
  }
  if (!type || !type->isInteger()) {
    return {};
  }

  uint64_t x;
  if (cc) {
    x = cc->getUnsigned();
  } else {
    if (exact) {
      return {};
    }
    auto bound = getStrictInequalityBound(c.op, *type);
    if (!bound) {
      return {};
    }
    x = bound->getUnsigned();
  }

  uint64_t mask = getIntMask(*type);
  uint64_t maxSigned = mask >> 1;
  uint64_t domMin = rel->order == RelOp::Signed ? maxSigned + 1 : 0;

  // Compute Eq / Lt / Le directly; Ne / Ge / Gt are their complements.
  bool negate = (rel->mask & RelGT) != 0;
  uint8_t m = negate ? (~rel->mask & 7) : rel->mask;
  CyclicSpan span =
    m == RelEQ   ? CyclicSpan::makeRange(x, x, mask)
    : m == RelLT ? (x == domMin ? CyclicSpan::makeEmpty(mask)
                                : CyclicSpan::makeRange(domMin, x - 1, mask))
                 : CyclicSpan::makeRange(domMin, x, mask);
  return negate ? span.invert() : span;
}

Result TrueFalse(bool x) { return x ? True : False; }

Result invertResult(Result r) {
  return r == True ? False : r == False ? True : Unknown;
}

// Evaluate whether a => b, where a and b are TypeTest / NotTypeTest operations
// on reference types.
Result
provesTypePair(Abstract::Op aOp, Type aType, Abstract::Op bOp, Type bType) {
  assert((aOp == Abstract::TypeTest || aOp == Abstract::NotTypeTest) &&
         (bOp == Abstract::TypeTest || bOp == Abstract::NotTypeTest));
  assert(aType.isRef() && bType.isRef());

  if (bOp == Abstract::NotTypeTest) {
    return invertResult(provesTypePair(aOp, aType, Abstract::TypeTest, bType));
  }

  if (aOp == Abstract::TypeTest) {
    if (Type::isSubType(aType, bType)) {
      return True;
    }
    auto glb = Type::getGreatestLowerBound(aType, bType);
    if (glb == Type::unreachable ||
        GCTypeUtils::isTriviallyUninhabitable(glb)) {
      return False;
    }
  } else if (Type::isSubType(bType, aType)) {
    // !matches(x, aType) and bType <: aType implies !matches(x, bType).
    return False;
  }

  return Unknown;
}

// Evaluate whether a => b, where a and b are operations on identical terms.
Result provesTermEqualPair(Abstract::Op aOp, Abstract::Op bOp) {
  auto a = getRelOp(aOp);
  auto b = getRelOp(bOp);
  if (!a || !b || !mergeOrder(a->order, b->order)) {
    return Unknown;
  }
  if ((a->mask & ~b->mask) == 0) {
    return True;
  }
  if ((a->mask & b->mask) == 0) {
    return False;
  }
  return Unknown;
}

// Core comparison of two constraints: whether a => b.
Result provesPair(const Constraint& a, const Constraint& b) {
  if (a == b) {
    return True;
  }
  if (a == b.negate()) {
    return False;
  }

  if (auto* aType = std::get_if<Type>(&a.term)) {
    if (auto* bType = std::get_if<Type>(&b.term)) {
      return provesTypePair(a.op, *aType, b.op, *bType);
    }
  }

  auto* aConstant = std::get_if<Literal>(&a.term);
  auto* bConstant = std::get_if<Literal>(&b.term);

  // If at least one constraint has a constant, we know the type. Integer
  // constraints are handled uniformly via CyclicSpan; non-integer constants
  // (floats, references) only support Eq and Ne.
  if (aConstant || bConstant) {
    auto type = aConstant ? aConstant->type : bConstant->type;
    if (type.isInteger()) {
      // A constraint's "proven" span is a superset of its satisfying values
      // (c => proven(c)), whereas its "exact" span is the exact set
      // (c <=> exact(c)), which may not exist when comparing against a local.
      //
      //  * a => b (True):   a => proven(a) => exact(b) => b
      //  * a => !b (False): a => proven(a) => !proven(b) => !b
      if (auto aProven = getCyclicSpan(a, type, false)) {
        if (aProven->kind == CyclicSpan::Empty) {
          return True;
        }
        if (auto bExact = getCyclicSpan(b, type, true);
            bExact && bExact->contains(*aProven)) {
          return True;
        }
        if (auto bProven = getCyclicSpan(b, type, false);
            bProven && !bProven->hasOverlap(*aProven)) {
          return False;
        }
      }
    } else if (aConstant && bConstant &&
               (a.op == Abstract::Eq || a.op == Abstract::Ne) &&
               (b.op == Abstract::Eq || b.op == Abstract::Ne)) {
      bool equal = aConstant->eq(*bConstant).getInteger() != 0;
      if (a.op == Abstract::Eq) {
        return TrueFalse(equal == (b.op == Abstract::Eq));
      }
      if (equal) {
        return TrueFalse(b.op == Abstract::Ne);
      }
    }
  }

  if (a.term == b.term) {
    return provesTermEqualPair(a.op, b.op);
  }

  return Unknown;
}

// Combine a pair of constraints with AND (isAnd == true) or OR
// (isAnd == false), returning a single equivalent constraint if one exists.
std::optional<Constraint>
combinePair(const Constraint& a, const Constraint& b, bool isAnd) {
  // If a => b, then (a && b) === a and (a || b) === b.
  if (provesPair(a, b) == True) {
    return isAnd ? a : b;
  }
  if (provesPair(b, a) == True) {
    return isAnd ? b : a;
  }

  if (a.term == b.term) {
    if (auto op = combineRelOps(a.op, b.op, isAnd)) {
      return Constraint{*op, a.term};
    }
  }

  // Exact intersection (AND) or union (OR) of two integer constant constraints
  // via CyclicSpan (e.g. x == C || x >= C+1 === x >= C, or
  // x > 4 && x < 6 === x == 5).
  auto* ac = std::get_if<Literal>(&a.term);
  auto* bc = std::get_if<Literal>(&b.term);
  if (ac && bc && ac->type == bc->type && ac->type.isInteger()) {
    auto aSpan = getCyclicSpan(a, ac->type, true);
    auto bSpan = getCyclicSpan(b, ac->type, true);
    if (aSpan && bSpan) {
      if (auto merged = isAnd ? aSpan->exactIntersection(*bSpan)
                              : aSpan->exactUnion(*bSpan)) {
        auto preferred = RelOp::Any;
        if (auto aRel = getRelOp(a.op), bRel = getRelOp(b.op); aRel && bRel) {
          preferred = mergeOrder(aRel->order, bRel->order).value_or(RelOp::Any);
        }
        return merged->toConstraint(ac->type, preferred);
      }
    }
  }

  return {};
}

bool isImmediateContradiction(const Constraint& c) {
  if (auto* t = std::get_if<Type>(&c.term)) {
    return c.op == Abstract::TypeTest &&
           GCTypeUtils::isTriviallyUninhabitable(*t);
  }
  if (auto span = getCyclicSpan(c, {}, true)) {
    return span->kind == CyclicSpan::Empty;
  }
  return false;
}

template<typename Range, typename PrintFn>
std::ostream&
printList(std::ostream& o, const char* prefix, const Range& r, PrintFn print) {
  o << prefix << '{';
  bool first = true;
  for (const auto& item : r) {
    if (!first) {
      o << ", ";
    }
    first = false;
    print(item);
  }
  return o << '}';
}

} // anonymous namespace

std::optional<SpansU2> Constraint::getSpans(std::optional<Type> type) const {
  if (auto span = getCyclicSpan(*this, type, true)) {
    return span->toSpans();
  }
  return {};
}

std::optional<SpansU2>
Constraint::getProvenSpans(std::optional<Type> type) const {
  if (auto span = getCyclicSpan(*this, type, false)) {
    return span->toSpans();
  }
  return {};
}

Result AndedConstraintSet::proves(const Constraint& condition) const {
  if (provesEverything()) {
    return True;
  }

  // Sometimes a single constraint is enough to determine the condition.
  for (auto& c : *this) {
    auto result = provesPair(c, condition);
    if (result != Unknown) {
      return result;
    }
  }

  // With multiple constraints and a known integer type, intersect all proven
  // spans to check whether they jointly determine |condition|. Each CyclicSpan
  // removes at most one contiguous gap, so intersecting up to MaxConstraints
  // spans produces at most MaxConstraints + 1 disjoint linear spans.
  if (size() > 1) {
    std::optional<Type> type;
    if (auto* cc = std::get_if<Literal>(&condition.term)) {
      type = cc->type;
    } else {
      for (auto& c : *this) {
        if (auto* cc = std::get_if<Literal>(&c.term)) {
          type = cc->type;
          break;
        }
      }
    }
    if (type && type->isInteger()) {
      uint64_t mask = getIntMask(*type);
      Spans<uint64_t, MaxConstraints + 1> combined{{0, mask}};
      for (auto& c : *this) {
        if (auto span = getCyclicSpan(c, type, false)) {
          Spans<uint64_t, MaxConstraints + 1> next;
          for (auto& sa : combined) {
            for (auto& sb : span->toSpans()) {
              if (auto inter = sa.intersection(sb); !inter.isEmpty()) {
                next.push_back(inter);
              }
            }
          }
          combined = next;
        }
      }

      if (combined.empty()) {
        return True;
      }

      auto asCyclic = [&](const Span<uint64_t>& s) {
        return CyclicSpan::makeRange(s.min, s.max, mask);
      };
      if (auto condExact = getCyclicSpan(condition, type, true);
          condExact &&
          std::all_of(combined.begin(), combined.end(), [&](const auto& s) {
            return condExact->contains(asCyclic(s));
          })) {
        return True;
      }
      if (auto condProven = getCyclicSpan(condition, type, false);
          condProven &&
          std::none_of(combined.begin(), combined.end(), [&](const auto& s) {
            return condProven->hasOverlap(asCyclic(s));
          })) {
        return False;
      }
    }
  }

  return Unknown;
}

Result AndedConstraintSet::proves(const AndedConstraintSet& other) const {
  if (provesEverything()) {
    return True;
  }
  if (other.provesEverything()) {
    return False;
  }

  bool hasUnknown = false;
  for (auto& c : other) {
    auto result = proves(c);
    if (result == False) {
      return False;
    }
    if (result == Unknown) {
      hasUnknown = true;
    }
  }
  return hasUnknown ? Unknown : True;
}

void AndedConstraintSet::approximateAnd(const Constraint& c) {
  if (provesEverything()) {
    return;
  }

  if (isImmediateContradiction(c)) {
    setProvesEverything();
    return;
  }

  auto result = proves(c);
  if (result == True) {
    return;
  }
  if (result == False) {
    setProvesEverything();
    return;
  }

  for (auto iter = begin(); iter != end(); ++iter) {
    // Some ANDed constraints fuse together into a single constraint. Erase the
    // old one and re-add the fused result so it can fuse further or detect
    // contradictions against remaining constraints.
    if (auto fused = combinePair(*iter, c, /*isAnd=*/true)) {
      erase(iter);
      approximateAnd(*fused);
      return;
    }
  }

  if (size() < MaxConstraints) {
    insert(std::upper_bound(begin(), end(), c), c);
  }
}

bool AndedConstraintSet::approximateOr(const AndedConstraintSet& other) {
  if (other.provesEverything()) {
    return false;
  }
  if (provesEverything()) {
    *this = other;
    return true;
  }

  // If one side already implies the other, the weaker side is the OR result.
  if (other.proves(*this) == True) {
    return false;
  }
  if (proves(other) == True) {
    *this = other;
    return true;
  }

  // Distribute OR over AND: (A & B) | (C & D) == (A|C) & (B|C) & (A|D) & (B|D).
  auto result = AndedConstraintSet::makeProvesNothing();
  for (auto& ac : *this) {
    for (auto& bc : other) {
      if (auto combined = combinePair(ac, bc, /*isAnd=*/false)) {
        result.approximateAnd(*combined);
      }
    }
  }
  auto changed = (result != *this);
  *this = result;
  return changed;
}

namespace {

// Tracks local reads and writes in execution order to detect interference
// between local.gets and local.tees. A read followed by a write to the same
// local (e.g. `(i32.eq (local.get $x) (local.tee $x ..))`) means the earlier
// read observed the old value, so we cannot parse the expression as a
// constraint on $x.
struct LocalOperations {
  SmallVector<Index, 4> reads;
  bool interference = false;

  void noteRead(Index index) {
    if (std::find(reads.begin(), reads.end(), index) == reads.end()) {
      reads.push_back(index);
    }
  }

  void noteSet(LocalSet* set) {
    if (std::find(reads.begin(), reads.end(), set->index) != reads.end()) {
      interference = true;
    }
    // A tee writes and also yields its value (acting as a read for any later
    // writes to the same local).
    if (set->isTee()) {
      noteRead(set->index);
    }
  }

  void parse(Expression* curr) {
    if (auto* get = curr->dynCast<LocalGet>()) {
      noteRead(get->index);
      return;
    }
    if (auto* set = curr->dynCast<LocalSet>()) {
      assert(set->isTee());
      // Ignore unreachable tees, matching LocalUtils::getLocal.
      if (set->type == Type::unreachable) {
        curr = set->value;
      }
    }
    for (auto* nested : FindAll<LocalSet>(curr).list) {
      noteSet(nested);
    }
  }
};

// A parsed constraint on a local, together with whether it is exact
// (input <=> constraint) or only proven (input => constraint).
struct ParsedLocalConstraint {
  LocalConstraint constraint;
  enum Kind { Exact, Proven } kind;
};

// Parse a single local constraint from |curr|. On success, all local operations
// in |curr| are recorded into |localOperations| in execution order. On failure
// (nullopt), |localOperations| is left untouched.
std::optional<ParsedLocalConstraint>
localConstraintParseInternal(Expression* curr,
                             LocalOperations& localOperations,
                             ParsedLocalConstraint::Kind allowed) {
  auto parseEqZArgument =
    [&](Expression* value) -> std::optional<ParsedLocalConstraint> {
    // Only exact constraints can be negated.
    if (auto parsed = localConstraintParseInternal(
          value, localOperations, ParsedLocalConstraint::Exact)) {
      return ParsedLocalConstraint{parsed->constraint.negate(),
                                   ParsedLocalConstraint::Exact};
    }
    if (auto local = LocalUtils::getLocal(value)) {
      localOperations.parse(value);
      return ParsedLocalConstraint{
        LocalConstraint{
          *local, Constraint{Abstract::Eq, {Literal::makeZero(value->type)}}},
        ParsedLocalConstraint::Exact};
    }
    return {};
  };

  if (auto* u = curr->dynCast<Unary>()) {
    if (Abstract::getUnary(u->value->type, Abstract::EqZ) == u->op) {
      return parseEqZArgument(u->value);
    }
    return {};
  }

  if (auto* refIsNull = curr->dynCast<RefIsNull>()) {
    return parseEqZArgument(refIsNull->value);
  }

  auto parseBinaryArguments =
    [&](Abstract::Op op,
        Expression* left,
        Expression* right) -> std::optional<ParsedLocalConstraint> {
    auto leftLocal = LocalUtils::getLocal(left);
    auto rightLocal = LocalUtils::getLocal(right);
    std::optional<Term> rightTerm;
    if (rightLocal) {
      rightTerm = Term{*rightLocal};
    } else if (Properties::isSingleConstantExpression(right)) {
      rightTerm = Term{Properties::getLiteral(right)};
    }

    std::optional<ParsedLocalConstraint> result;
    if (leftLocal && rightTerm) {
      result = ParsedLocalConstraint{
        LocalConstraint{*leftLocal, Constraint{op, *rightTerm}},
        ParsedLocalConstraint::Exact};
    } else if (allowed == ParsedLocalConstraint::Proven &&
               (leftLocal || rightLocal) && left->type.isInteger() &&
               left->type == right->type) {
      auto local = leftLocal ? *leftLocal : *rightLocal;
      auto boundOp = leftLocal ? op : Abstract::flipRelational(op);
      if (auto bound = getStrictInequalityBound(boundOp, left->type)) {
        result = ParsedLocalConstraint{
          LocalConstraint{local, Constraint{boundOp, {*bound}}},
          ParsedLocalConstraint::Proven};
      }
    }
    if (result) {
      localOperations.parse(left);
      localOperations.parse(right);
    }
    return result;
  };

  if (auto* binary = curr->dynCast<Binary>()) {
    for (auto [op, _] : RelOps) {
      if (Abstract::getBinary(binary->left->type, op) == binary->op) {
        return parseBinaryArguments(op, binary->left, binary->right);
      }
    }
    return {};
  }

  if (auto* refEq = curr->dynCast<RefEq>()) {
    return parseBinaryArguments(Abstract::Eq, refEq->left, refEq->right);
  }

  if (auto* refTest = curr->dynCast<RefTest>()) {
    if (auto local = LocalUtils::getLocal(refTest->ref)) {
      localOperations.parse(refTest->ref);
      return ParsedLocalConstraint{
        LocalConstraint{*local,
                        Constraint{Abstract::TypeTest, {refTest->castType}}},
        ParsedLocalConstraint::Exact};
    }
    return {};
  }

  return {};
}

} // anonymous namespace

std::optional<LocalConstraint> LocalConstraint::parse(Expression* curr) {
  LocalOperations localOperations;
  auto ret = localConstraintParseInternal(
    curr, localOperations, ParsedLocalConstraint::Exact);
  if (!ret || localOperations.interference) {
    return {};
  }
  return ret->constraint;
}

ParsedAndedConstraints ParsedAndedConstraints::parse(Expression* curr) {
  using namespace Match;

  ParsedAndedConstraints ret;
  LocalOperations localOperations;

  SmallVector<Expression*, 4> work{curr};
  while (!work.empty()) {
    auto* curr = work.back();
    work.pop_back();

    Binary* b;
    if (matches(curr, binary(&b, Abstract::And, any(), any()))) {
      // Push in reverse order so we process in natural execution order.
      work.push_back(b->right);
      work.push_back(b->left);
      continue;
    }

    if (auto parsed = localConstraintParseInternal(
          curr, localOperations, ParsedLocalConstraint::Proven)) {
      ret.push_back(parsed->constraint);
      if (parsed->kind == ParsedLocalConstraint::Proven) {
        ret.hasUnknown = true;
      }
      continue;
    }

    localOperations.parse(curr);
    ret.hasUnknown = true;
  }

  if (localOperations.interference) {
    return {};
  }
  return ret;
}

ParsedAndedConstraints
ParsedAndedConstraints::parseCondition(Expression* curr) {
  // A get or tee by itself is a check for not being null/zero.
  if (auto local = LocalUtils::getLocal(curr)) {
    return {LocalConstraint{
      *local, Constraint{Abstract::Ne, {Literal::makeZero(curr->type)}}}};
  }
  return parse(curr);
}

void ParsedAndedConstraints::negate() {
  if (empty()) {
    return;
  }
  // Negating A & B & C gives !A | !B | !C, which we can represent when all
  // constraints are exact and talk about the same local.
  auto local = (*this)[0].local;
  if (hasUnknown || std::any_of(begin() + 1, end(), [&](const auto& p) {
        return p.local != local;
      })) {
    clear();
    return;
  }

  for (auto& pair : *this) {
    pair.constraint = pair.constraint.negate();
  }
  if (size() == 1) {
    return;
  }

  AndedConstraintSet anded;
  anded.set((*this)[0].constraint);
  for (Index i = 1; i < size(); i++) {
    anded.approximateOr({(*this)[i].constraint});
    if (anded.provesNothing()) {
      clear();
      return;
    }
  }

  clear();
  for (auto& c : anded) {
    emplace_back(local, c);
  }
}

void LocalConstraint::flip() {
  auto other = std::get<Index>(constraint.term);
  constraint.term = Term{local};
  local = other;
  constraint.op = Abstract::flipRelational(constraint.op);
}

void BasicBlockConstraintMap::set(Index index, const Constraint& c) {
  set(index, AndedConstraintSet{c});
}

void BasicBlockConstraintMap::set(Index index,
                                  const AndedConstraintSet& constraints) {
  setProvesNothing(index);
  for (auto& c : constraints) {
    approximateAnd(index, c);
  }
}

void BasicBlockConstraintMap::set(Index index, Expression* value) {
  using namespace Match;
  using namespace Abstract;

  assert(!unreachable);

  // x = C.
  if (Properties::isSingleConstantExpression(value)) {
    set(index, Constraint{Eq, {Properties::getLiteral(value)}});
    return;
  }

  // x = y.
  if (auto other = LocalUtils::getLocal(value)) {
    if (*other != index) {
      set(index, Constraint{Eq, {*other}});
    }
    return;
  }

  // x = y + 1.
  Index y;
  if (matches(value, binary(Add, local(&y), ival(1)))) {
    const auto old = get(y);
    auto next = AndedConstraintSet::makeProvesNothing();

    for (auto& c : old) {
      auto* N = std::get_if<Literal>(&c.term);
      auto rel = getRelOp(c.op);
      if (!N || !rel) {
        continue;
      }

      auto type = N->type;
      auto one = Literal::makeOne(type);
      bool isSigned = rel->order == RelOp::Signed;
      auto maxLit = isSigned ? Literal::makeSignedMax(type)
                             : Literal::makeUnsignedMax(type);

      if (rel->mask == RelEQ) {
        // x == N, x++  =>  x == N+1.
        next.approximateAnd({Eq, {N->add(one)}});
      } else if (rel->mask == RelLT ||
                 (rel->mask == (RelLT | RelEQ) && *N != maxLit)) {
        // x < N, x++ => x <= N;  x <= N, x++ => x <= N+1 (if no overflow).
        // For unsigned, no overflow also proves x >u 0.
        auto bound = rel->mask == RelLT ? *N : N->add(one);
        next.approximateAnd({isSigned ? LeS : LeU, {bound}});
        if (!isSigned) {
          next.approximateAnd({GtU, {Literal::makeZero(type)}});
        }
      } else if ((rel->mask == (RelGT | RelEQ) ||
                  (rel->mask == RelGT && *N != maxLit)) &&
                 old.proves({isSigned ? LtS : LtU, {maxLit}}) == True) {
        // x >= N, x++ => x > N;  x > N, x++ => x > N+1 (if no overflow).
        auto bound = rel->mask == RelGT ? N->add(one) : *N;
        next.approximateAnd({isSigned ? GtS : GtU, {bound}});
      }
    }

    set(index, next);
    return;
  }

  setProvesNothing(index);
}

void BasicBlockConstraintMap::setProvesNothing(Index index) {
  assert(!unreachable);
  eraseStaleRefs(index);
  map.erase(index);
}

bool BasicBlockConstraintMap::approximateOr(
  const BasicBlockConstraintMap& other) {
  if (other.unreachable) {
    return false;
  }
  if (unreachable) {
    *this = other;
    return true;
  }

  // Both maps are sorted by local Index. Intersect in place: for us to prove
  // something, there must have been an entry in both original maps.
  bool changed = false;
  auto oldSize = map.size();
  map.intersectAndFilter(other.map, [&](auto& self, const auto& other) {
    changed |= self.value.approximateOr(other.value);
    assert(!self.value.provesEverything());
    return !self.value.provesNothing();
  });
  if (map.size() != oldSize) {
    changed = true;
  }

  if (map.empty()) {
    refs.clear();
  }

  return changed;
}

void BasicBlockConstraintMap::approximateAndInternal(Index index,
                                                     const Constraint& c,
                                                     bool flip,
                                                     bool isCopy) {
  if (unreachable) {
    return;
  }

  auto setUnreachable = [&]() {
    unreachable = true;
    map.clear();
    refs.clear();
  };

  Constraint actual = c;
  if (flip) {
    LocalConstraint flipped{index, c};
    flipped.flip();
    index = flipped.local;
    actual = flipped.constraint;
  }

  if (auto* other = std::get_if<Index>(&actual.term)) {
    if (*other == index) {
      // Never store self-constraints (x == x, etc., which can happen due to
      // copying/flipping), but do detect contradictory ones (x > x, x != x).
      if (provesTermEqualPair(Abstract::Eq, actual.op) == False) {
        setUnreachable();
      }
      return;
    }

    // If the other local is a known constant, propagate it (e.g. y < x with
    // x == 42 becomes y < 42).
    if (auto iter = map.find(*other); iter != map.end()) {
      if (auto lit = iter->value.getLiteral()) {
        actual.term = Term{*lit};
      }
    }
  }

  auto& indexConstraints =
    map.insert({index, AndedConstraintSet::makeProvesNothing()}).value;
  indexConstraints.approximateAnd(actual);

  if (indexConstraints.provesEverything()) {
    setUnreachable();
    return;
  }

  assert(!indexConstraints.provesNothing());
  noteRefs(index, actual);

  // If this is not the flipped version and refers to a local, add the flipped
  // constraint too.
  if (!flip && std::holds_alternative<Index>(actual.term)) {
    approximateAndInternal(index, actual, true, isCopy);
    if (unreachable) {
      return;
    }
  }

  // If this constraint is "== x", copy x's constraints onto us.
  if (!isCopy && actual.op == Abstract::Eq) {
    if (auto* other = std::get_if<Index>(&actual.term)) {
      for (auto& otherC : get(*other)) {
        approximateAndInternal(index, otherC, false, true);
        if (unreachable) {
          return;
        }
      }
    }
  }
}

Result BasicBlockConstraintMap::proves(LocalConstraint condition) const {
  if (auto* other = std::get_if<Index>(&condition.constraint.term)) {
    if (*other == condition.local) {
      // Comparing a local to itself does not require the map.
      return provesTermEqualPair(Abstract::Eq, condition.constraint.op);
    }
    if (auto iter = map.find(*other); iter != map.end()) {
      if (auto lit = iter->value.getLiteral()) {
        condition.constraint.term = Term{*lit};
      }
    }
  }

  if (auto iter = map.find(condition.local); iter != map.end()) {
    return iter->value.proves(condition.constraint);
  }
  return Unknown;
}

void BasicBlockConstraintMap::noteRefs(Index index, const Constraint& c) {
  if (auto* i = std::get_if<Index>(&c.term)) {
    refs.insert({*i, {}}).value.insert(index);
  }
}

void BasicBlockConstraintMap::eraseStaleRefs(Index index) {
  auto iter = refs.find(index);
  if (iter == refs.end()) {
    return;
  }

  auto refIndexes = std::move(iter->value);
  refs.erase(iter);

  for (auto refIndex : refIndexes) {
    if (auto iter = map.find(refIndex); iter != map.end()) {
      auto& refConstraints = iter->value;
      std::erase_if(refConstraints, [&](const auto& c) {
        auto* i = std::get_if<Index>(&c.term);
        return i && *i == index;
      });
      if (refConstraints.empty()) {
        map.erase(iter);
      }
    }
  }
}

std::ostream& operator<<(std::ostream& o, const Constraint& c) {
  o << "Constraint{" << c.op << ", ";
  std::visit(
    [&]<typename T>(const T& arg) {
      if constexpr (std::is_same_v<T, Index>) {
        o << '$';
      }
      o << arg;
    },
    c.term);
  return o << '}';
}

std::ostream& operator<<(std::ostream& o, const LocalConstraint& c) {
  return o << "LocalConstraint{$" << c.local << ", " << c.constraint << '}';
}

std::ostream& operator<<(std::ostream& o, const AndedConstraintSet& set) {
  if (set.provesEverything()) {
    return o << "AndedConstraintSet(contradiction)";
  }
  return printList(
    o, "AndedConstraintSet", set, [&](const Constraint& c) { o << c; });
}

std::ostream& operator<<(std::ostream& o, const BasicBlockConstraintMap& map) {
  if (map.unreachable) {
    return o << "BasicBlockConstraintMap(unreachable)";
  }
  return printList(
    o, "BasicBlockConstraintMap", map.map, [&](const auto& entry) {
      o << entry.index << ": " << entry.value;
    });
}

// TODO in this branch: verify no speed regression

} // namespace wasm::constraint
