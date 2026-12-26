//===- CIRUseAfterMoveAnalysis.cpp - Uses of moved-from objects -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/CIR/Dialect/Analysis/CIRUseAfterMoveAnalysis.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/SymbolTable.h"
#include "clang/CIR/Interfaces/CIRLoopOpInterface.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/SaveAndRestore.h"

using namespace cir;

namespace {

/// An object the analysis can name: a local variable, or a direct data member
/// of one. Equal member indices only denote the same object within the same
/// variable.
struct Object {
  cir::AllocaOp variable;
  std::optional<unsigned> memberIndex;

  explicit operator bool() const { return static_cast<bool>(variable); }
  /// The address of `variable`, which keys what is known about it.
  mlir::Value address() const { return variable->getResult(0); }
  mlir::Type declaredType() {
    mlir::Type type = variable.getAllocaType();
    if (auto pointer = mlir::dyn_cast<cir::PointerType>(type))
      type = pointer.getPointee();
    return memberIndex
               ? mlir::cast<cir::RecordType>(type).getMembers()[*memberIndex]
               : type;
  }
  bool operator==(const Object &other) const {
    return variable == other.variable && memberIndex == other.memberIndex;
  }
  bool operator!=(const Object &other) const { return !(*this == other); }

  /// Whether this object and `other` can share storage: a variable overlaps
  /// its members, but two different members of a struct don't overlap.
  bool overlaps(const Object &other) const {
    return variable == other.variable && (!memberIndex || !other.memberIndex ||
                                          memberIndex == other.memberIndex);
  }
};

/// The moves that may have left an object moved-from: every path to the
/// current point went through one of them, and nothing changed the object
/// since.
using Moves = llvm::SmallVector<UseAfterMoveEvent, 1>;

/// The moves from a variable and its members, keyed by member index, with
/// none for the whole variable.
using MoveMap = llvm::SmallDenseMap<std::optional<unsigned>, Moves, 2>;

using ReferenceStores = llvm::DenseMap<mlir::Value, mlir::Operation *>;

/// What the analysis knows about the objects of a function at one point.
struct State {
  /// The object that each reference slot, and each pointer loaded from one,
  /// refers to.
  llvm::DenseMap<mlir::Value, Object> bindings;
  /// The variables whose address escaped.
  llvm::DenseSet<mlir::Value> escaped;
  /// The moves from each variable and its members.
  llvm::DenseMap<mlir::Value, MoveMap> moves;

  /// Keep only what also holds in `other`, the state at the same point on
  /// other paths. Return whether this state changed.
  bool meet(const State &other);
  /// Forget the values defined in `op`: they do not exist after it, and the
  /// next iteration of a loop defines new ones.
  void dropValuesOf(mlir::Operation *op, const ReferenceStores &stores);
};

} // namespace

bool State::meet(const State &other) {
  const size_t numEscaped = escaped.size(), numBindings = bindings.size();
  escaped.insert(other.escaped.begin(), other.escaped.end());
  // A value bound to different objects on different paths could refer to
  // either of them.
  for (const auto &[value, object] : other.bindings)
    if (bindings.lookup(value) != object)
      escaped.insert(object.address());
  bindings.remove_if([&](const auto &entry) {
    if (other.bindings.lookup(entry.first) == entry.second)
      return false;
    escaped.insert(entry.second.address());
    return true;
  });
  bool changed = escaped.size() != numEscaped || bindings.size() != numBindings;
  // An object stays moved-from if it is on every path, by any of their moves.
  moves.remove_if([&](auto &entry) {
    auto it = other.moves.find(entry.first);
    if (it == other.moves.end() || escaped.contains(entry.first))
      return changed = true;
    entry.second.remove_if([&](auto &member) {
      auto otherCalls = it->second.find(member.first);
      if (otherCalls == it->second.end())
        return changed = true;
      for (const UseAfterMoveEvent &move : otherCalls->second) {
        auto sameCall = llvm::find_if(
            member.second, [&](const auto &event) { return event == move; });
        if (sameCall == member.second.end()) {
          member.second.push_back(move);
          changed = true;
        } else if (move.fromEarlierIteration &&
                   !sameCall->fromEarlierIteration) {
          sameCall->fromEarlierIteration = true;
          changed = true;
        }
      }
      return false;
    });
    return entry.second.empty();
  });
  return changed;
}

void State::dropValuesOf(mlir::Operation *op, const ReferenceStores &stores) {
  auto isDefinedIn = [&](mlir::Value value) {
    return op->isAncestor(value.getParentRegion()->getParentOp());
  };
  bindings.remove_if([&](const auto &entry) {
    if (isDefinedIn(entry.first) || isDefinedIn(entry.second.address()))
      return true;
    // A reference declared inside the region can have its slot allocated
    // outside it. Its binding begins at its one store.
    mlir::Operation *store = stores.lookup(entry.first);
    return store && op->isAncestor(store);
  });
  escaped.remove_if(isDefinedIn);
  moves.remove_if([&](const auto &entry) { return isDefinedIn(entry.first); });
}

/// Add `other`, the state at a point on other paths, to `paths`, the state at
/// the same point on the paths followed so far, if any.
static void join(std::optional<State> &paths, State other) {
  if (paths)
    paths->meet(other);
  else
    paths = std::move(other);
}

/// Whether `slot` holds a C++ reference the analysis can follow. CIRGen emits
/// a local reference as a constant pointer variable, which is stored to once
/// when the reference is bound. Any other use of the slot could change what
/// it points to without the analysis noticing.
static bool isReferenceSlot(cir::AllocaOp slot) {
  if (!slot || slot.isDynamic() || !slot.isPointerType() || !slot.getConstant())
    return false;
  unsigned stores = 0;
  for (mlir::Operation *user : slot->getUsers()) {
    if (auto store = mlir::dyn_cast<cir::StoreOp>(user)) {
      // Storing the address of the slot itself would let it escape.
      if (store.getAddr() != slot.getAddr() || store.isVolatileOrAtomic() ||
          ++stores > 1)
        return false;
    } else if (auto load = mlir::dyn_cast<cir::LoadOp>(user)) {
      if (load.isVolatileOrAtomic())
        return false;
    } else if (!mlir::isa<cir::LifetimeStartOp, cir::LifetimeEndOp>(user)) {
      return false;
    }
  }
  return stores == 1;
}

static cir::RecordType getRecordPointee(mlir::Value value);
static bool containsRecord(mlir::Type type, cir::RecordType target);

/// The offset and the type of the base class subobject that `address` points
/// to, if it points to one.
static std::optional<std::pair<uint64_t, mlir::Type>>
getBase(mlir::Value address) {
  std::optional<std::pair<uint64_t, mlir::Type>> base;
  while (auto op = address.getDefiningOp<cir::BaseClassAddrOp>()) {
    base = {op.getOffset().getZExtValue() + (base ? base->first : 0),
            base ? base->second : op.getType()};
    address = op.getSrcAddr();
  }
  return base;
}

/// Whether `move` and `use` can involve the same part of an object. The
/// whole object overlaps its base class subobjects, but two different base
/// class subobjects don't overlap, as in the move constructor of a class with
/// two base classes, even at the same offset, like an empty base class.
static bool overlap(UseAfterMoveEvent move, UseAfterMoveEvent use) {
  auto moved = getBase(move.call.getArgOperand(move.argument));
  auto used = getBase(use.call.getArgOperand(use.argument));
  return !moved || !used || moved == used;
}

/// Whether nothing reads the result of `call`. CIRGen keeps the value of a
/// full-expression with cleanups in a temporary across the cleanups, even if
/// the value is discarded.
static bool isResultUnused(cir::CallOp call) {
  return llvm::all_of(call->getUsers(), [&](mlir::Operation *user) {
    auto store = mlir::dyn_cast<cir::StoreOp>(user);
    auto slot = store && store.getValue() == call->getResult(0)
                    ? store.getAddr().getDefiningOp<cir::AllocaOp>()
                    : cir::AllocaOp();
    return slot && llvm::all_of(slot->getUsers(), [&](mlir::Operation *use) {
             auto load = mlir::dyn_cast<cir::LoadOp>(use);
             return use == store || (load && load->use_empty());
           });
  });
}

/// Whether `op` contains a break or a continue that leaves it.
static bool jumpsOut(mlir::Operation *op) {
  return op
      ->walk([&](mlir::Operation *jump) {
        if (!mlir::isa<cir::BreakOp, cir::ContinueOp>(jump))
          return mlir::WalkResult::advance();
        // A break leaves the innermost loop or switch, and a continue the
        // innermost loop.
        mlir::Operation *target = jump->getParentOp();
        while (target && !mlir::isa<cir::LoopOpInterface>(target) &&
               !(mlir::isa<cir::BreakOp>(jump) &&
                 mlir::isa<cir::SwitchOp>(target)))
          target = target->getParentOp();
        return target && op->isAncestor(target) ? mlir::WalkResult::advance()
                                                : mlir::WalkResult::interrupt();
      })
      .wasInterrupted();
}

/// Whether `op` contains a return, or a break or a continue that leaves it.
static bool leavesEarly(mlir::Operation *op) {
  return jumpsOut(op) || op->walk([](cir::ReturnOp) {
                             return mlir::WalkResult::interrupt();
                           }).wasInterrupted();
}

/// Whether `op` can throw: a throw, a call that is not nothrow, a dynamic_cast
/// to a reference, an array new or delete, or an exception's destruction.
static bool mayThrow(mlir::Operation &op) {
  if (auto call = mlir::dyn_cast<cir::CallOp>(op))
    return !call.getNothrow();
  if (auto cast = mlir::dyn_cast<cir::DynamicCastOp>(op))
    return cast.isRefCast();
  return mlir::isa<cir::ThrowOp, cir::NewArrayOp, cir::DeleteArrayOp,
                   cir::EndCatchOp>(op);
}

/// The constant value of the condition of a loop, as in `while (true)`.
static std::optional<bool> getConstantCondition(mlir::Region &cond) {
  auto condition =
      mlir::dyn_cast<cir::ConditionOp>(cond.back().getTerminator());
  if (!condition)
    return std::nullopt;
  mlir::Value value = condition.getCondition();
  if (auto cast = value.getDefiningOp<cir::CastOp>();
      cast && cast.getKind() == cir::CastKind::int_to_bool)
    value = cast.getSrc();
  auto constant = value.getDefiningOp<cir::ConstantOp>();
  if (!constant)
    return std::nullopt;
  if (auto boolean = mlir::dyn_cast<cir::BoolAttr>(constant.getValue()))
    return boolean.getValue();
  if (auto integer = mlir::dyn_cast<cir::IntAttr>(constant.getValue()))
    return !integer.getValue().isZero();
  return std::nullopt;
}

namespace {

/// How control leaves a region.
enum class Exit {
  /// Control falls through the end of the region, in the current state.
  FallThrough,
  /// No path falls through: they return, break, continue or call a function
  /// that does not return.
  Ends,
  /// Control can take a path that the analysis does not follow.
  Unknown,
};

/// The states at the breaks and continues of an iteration of a loop.
struct Jumps {
  std::optional<State> breaks, continues;
};

/// Follows the paths through one function from its start, and reports the
/// uses of objects that were moved from on every path to them.
class FunctionAnalysis {
public:
  FunctionAnalysis(const mlir::SymbolTable &symbols,
                   llvm::function_ref<bool(const UseAfterMoveFinding &)> report,
                   ClassifyCallArgument classify,
                   llvm::function_ref<bool(cir::AllocaOp)> isDeclaredVariable)
      : symbols(symbols), report(report), classify(classify),
        isDeclaredVariable(isDeclaredVariable) {}

  /// Follow the paths through `region` from the current state, which becomes
  /// the state of the paths that fall through it.
  Exit walk(mlir::Region &region);

private:
  /// Follow `op`. Return how control leaves it.
  Exit walkOp(mlir::Operation &op);
  /// Follow `op`, which runs either `first` or `second`, and join the paths
  /// through them.
  Exit visitBranches(mlir::Operation *op, mlir::Region &first,
                     mlir::Region &second);
  Exit visitLoop(cir::LoopOpInterface loop);
  /// Follow the body of `op`, and the handlers that catch what it throws.
  Exit visitTry(cir::TryOp op);
  /// An exception can be thrown in state `paths`.
  void addThrow(State paths);
  /// Give up following `op` from `entry`, and continue after it with what
  /// the code of `op` cannot change.
  Exit skip(mlir::Operation *op, State entry);
  /// The code of `region` can change the objects it uses that are defined
  /// outside `boundary`.
  void havoc(mlir::Region &region, mlir::Operation *boundary);

  Object identifyVariable(mlir::Value address) const;
  Object identify(mlir::Value address) const;
  // Each root is either reachable through the address or only a source used
  // to compute it. Return whether all roots are local.
  using Roots = llvm::SmallDenseMap<mlir::Value, bool, 4>;
  bool collectRoots(mlir::Value address, Roots &roots, bool reachable = true,
                    bool forEscape = false) const;
  mlir::Type declaredType(mlir::Value address) const;
  CallArgumentEffect argumentEffect(cir::CallOp call, unsigned index) const {
    return classify ? classify(call, index) : CallArgumentEffect::Modify;
  }
  /// Keep the binding of a loaded address until its last use in its block.
  mlir::Operation *lastPointerUse(mlir::Value value);
  /// Forget the moves from the objects named by a reference slot that `op`
  /// can modify through an address with the same roots.
  void forgetAliases(mlir::Operation &op);

  /// Drop the moves recorded for `object`, and for whatever overlaps it,
  /// because something may have written to it.
  void forget(Object object);
  /// Remember that the reference slot or loaded pointer `value` refers to
  /// `object`.
  void bind(mlir::Value value, Object object, cir::StoreOp store = {});
  /// The lifetime of the object at `address` ends: drop what is known about
  /// it, including the references bound to it.
  void retire(mlir::Value address);
  /// `address` is used in a way the analysis does not model. Stop tracking
  /// the variable that contains the object, since it can be modified behind
  /// the analysis' back from now on.
  void escape(mlir::Value address, bool followCall = false);

  const Moves *findMoves(Object object) const;
  /// Report `use` if `object` is moved-from. Return whether to forget it.
  bool reportUse(Object object, UseAfterMoveEvent use, UseAfterMoveKind kind);
  /// Record that `move` moved from `source` into `destination`.
  void recordMove(Object source, UseAfterMoveEvent move, Object destination);
  /// `call` receives the objects that its arguments from `first` on refer
  /// to. A constructor can keep their addresses in the object it constructs,
  /// e.g. a stream that writes to a string.
  void useArguments(cir::CallOp call, unsigned first, bool keepsAddresses);
  bool keepsResultAddress(mlir::Value address) const;
  void visitCall(cir::CallOp call);
  void visit(mlir::Operation &op);

  const mlir::SymbolTable &symbols;
  llvm::function_ref<bool(const UseAfterMoveFinding &)> report;
  ClassifyCallArgument classify;
  llvm::function_ref<bool(cir::AllocaOp)> isDeclaredVariable;
  State state;
  /// The jumps out of the iteration of the innermost loop being followed.
  Jumps *jumps = nullptr;
  /// The states in which the body of the innermost try being followed can
  /// throw.
  std::optional<State> *throws = nullptr;
  /// Whether to report findings. A loop turns this off while it looks for
  /// the state in which its later iterations start.
  bool reporting = true;
  /// The uses already reported, since a loop can follow them again.
  llvm::DenseSet<std::pair<mlir::Operation *, unsigned>> reported;
  /// The roots of the objects named by each reference slot.
  llvm::DenseMap<mlir::Value, Roots> referentRoots;
  /// The operations followed so far, and how many to follow at most.
  unsigned steps = 0;
  ReferenceStores referenceStores;
  llvm::DenseMap<mlir::Value, mlir::Operation *> lastPointerUses;
  llvm::DenseMap<mlir::Operation *, llvm::SmallVector<mlir::Value, 1>>
      endBindings;
  static constexpr unsigned maxSteps = 1000000;
};

} // namespace

Exit FunctionAnalysis::walk(mlir::Region &region) {
  if (region.empty())
    return Exit::FallThrough;
  // Control enters a region through its first block, which CIRGen ends with
  // a terminator where control stops falling through, e.g. after a call that
  // does not return. The code after it, if any, is in another block, which
  // nothing reaches. A throw expression branches to a block of its own.
  llvm::SmallPtrSet<mlir::Block *, 2> visited;
  for (mlir::Block *block = &region.front(); visited.insert(block).second;) {
    mlir::Block *next = nullptr;
    for (mlir::Operation &op : *block) {
      auto br = mlir::dyn_cast<cir::BrOp>(op);
      if (br && br.getDestOperands().empty() &&
          br.getDest()->getSinglePredecessor() == block) {
        next = br.getDest();
        break;
      }
      Exit exit = walkOp(op);
      auto expired = endBindings.find(&op);
      if (expired != endBindings.end())
        for (mlir::Value value : expired->second)
          state.bindings.erase(value);
      if (exit != Exit::FallThrough ||
          op.hasTrait<mlir::OpTrait::IsTerminator>())
        return exit;
    }
    if (!next)
      return Exit::FallThrough;
    block = next;
  }
  return Exit::Unknown;
}

Exit FunctionAnalysis::walkOp(mlir::Operation &op) {
  if (auto scope = mlir::dyn_cast<cir::ScopeOp>(op))
    return walk(scope.getScopeRegion());
  if (auto scope = mlir::dyn_cast<cir::CleanupScopeOp>(op)) {
    // A cleanup that only runs while an exception unwinds is not on the
    // path. The jumps out of the body run it too, but it only destroys
    // objects of the body, which the jumps forget anyway. It can still throw.
    const bool normal = scope.getCleanupKindAttr().isNormal();
    // In a try, a jump out of the body runs the cleanup too, which can throw
    // after anything that the body did. Only that needs the state before it.
    std::optional<State> entry;
    if (normal && throws && leavesEarly(&op))
      entry = state;
    Exit body = walk(scope.getBodyRegion());
    if (!normal)
      return body;
    if (entry && body != Exit::Unknown) {
      State end = std::exchange(state, std::move(*entry));
      havoc(scope.getBodyRegion(), &op);
      walk(scope.getCleanupRegion());
      state = std::move(end);
    }
    return body == Exit::FallThrough ? walk(scope.getCleanupRegion()) : body;
  }
  if (auto ifOp = mlir::dyn_cast<cir::IfOp>(op))
    return visitBranches(&op, ifOp.getThenRegion(), ifOp.getElseRegion());
  // The conditional operator, and the logical operators.
  if (auto ternary = mlir::dyn_cast<cir::TernaryOp>(op))
    return visitBranches(&op, ternary.getTrueRegion(),
                         ternary.getFalseRegion());
  if (auto loop = mlir::dyn_cast<cir::LoopOpInterface>(op))
    return visitLoop(loop);
  if (auto tryOp = mlir::dyn_cast<cir::TryOp>(op))
    return visitTry(tryOp);
  if (mlir::isa<cir::YieldOp>(op)) {
    // The parent operation can make a yielded address its result.
    for (mlir::Value value : op.getOperands())
      escape(value);
    return Exit::FallThrough;
  }
  if (mlir::isa<cir::ConditionOp>(op))
    return Exit::FallThrough;
  if (mlir::isa<cir::BreakOp, cir::ContinueOp>(op)) {
    if (!jumps)
      return Exit::Unknown;
    join(mlir::isa<cir::BreakOp>(op) ? jumps->breaks : jumps->continues, state);
    return Exit::Ends;
  }
  if (mlir::isa<cir::ReturnOp, cir::UnreachableOp, cir::TrapOp>(op))
    return Exit::Ends;
  // Each loop follows its body a few times, so the work grows exponentially
  // with the depth of nested loops. Give up on the rest of a function that
  // takes too long.
  if (++steps > maxSteps)
    return Exit::Unknown;
  if (op.getNumRegions())
    return skip(&op, state);
  if (op.hasTrait<mlir::OpTrait::IsTerminator>())
    return Exit::Unknown;
  std::optional<State> before;
  if (throws && mayThrow(op))
    before = state;
  visit(op);
  // A call that throws can have done any part of what it does.
  if (before) {
    before->meet(state);
    addThrow(std::move(*before));
  }
  return Exit::FallThrough;
}

Exit FunctionAnalysis::visitBranches(mlir::Operation *op, mlir::Region &first,
                                     mlir::Region &second) {
  State entry = state;
  Exit thenExit = walk(first);
  State thenState = std::exchange(state, entry);
  Exit elseExit = walk(second);
  if (thenExit == Exit::Unknown || elseExit == Exit::Unknown)
    return skip(op, std::move(entry));
  // The values of the branches do not exist after `op`.
  thenState.dropValuesOf(op, referenceStores);
  state.dropValuesOf(op, referenceStores);
  if (thenExit == Exit::Ends)
    return elseExit;
  if (elseExit == Exit::Ends)
    state = std::move(thenState);
  else
    state.meet(thenState);
  return Exit::FallThrough;
}

Exit FunctionAnalysis::visitLoop(cir::LoopOpInterface loop) {
  mlir::Operation *op = loop.getOperation();
  mlir::Region *cleanup = loop.maybeGetCleanup();
  // A throwing cleanup can run on an early exit too, including one whose
  // state we do not carry to the loop latch.
  if (throws && cleanup &&
      cleanup
          ->walk([](mlir::Operation *inner) {
            return mayThrow(*inner) ? mlir::WalkResult::interrupt()
                                    : mlir::WalkResult::advance();
          })
          .wasInterrupted()) {
    const State before = state;
    for (mlir::Region &region : op->getRegions())
      havoc(region, op);
    addThrow(std::exchange(state, before));
  }
  if (cleanup && !loop.maybeGetCleanupKind().isNormal())
    cleanup = nullptr;
  const State entry = state;
  const std::optional<bool> condition = getConstantCondition(loop.getCond());
  const bool isDoWhile = mlir::isa<cir::DoWhileOp>(op);
  std::optional<State> exits;
  bool unknown = false;
  auto finishIteration = [&] {
    if (!cleanup)
      return true;
    Exit exit = walk(*cleanup);
    unknown |= exit == Exit::Unknown;
    return exit == Exit::FallThrough;
  };
  auto addExit = [&](State paths) {
    State saved = std::exchange(state, std::move(paths));
    if (finishIteration()) {
      state.dropValuesOf(op, referenceStores);
      join(exits, std::move(state));
    }
    state = std::move(saved);
  };
  // Follow an iteration from `start`, and return the state at its end if a
  // path continues with another iteration.
  auto iterate = [&](State start) -> std::optional<State> {
    state = std::move(start);
    Jumps iterationJumps;
    llvm::SaveAndRestore saveJumps(jumps, &iterationJumps);
    auto evaluateCondition = [&] {
      Exit cond = walk(loop.getCond());
      unknown |= cond == Exit::Unknown;
      if (cond != Exit::FallThrough)
        return false;
      if (condition != true)
        addExit(state);
      return condition != false;
    };
    if (!isDoWhile && !evaluateCondition())
      return std::nullopt;
    Exit body = walk(loop.getBody());
    // The paths through the part of the body that was skipped are unknown.
    if (body == Exit::Unknown) {
      unknown = true;
      return std::nullopt;
    }
    if (iterationJumps.breaks)
      addExit(std::move(*iterationJumps.breaks));
    if (iterationJumps.continues) {
      if (body == Exit::FallThrough)
        state.meet(*iterationJumps.continues);
      else
        state = std::move(*iterationJumps.continues);
    } else if (body != Exit::FallThrough) {
      return std::nullopt;
    }
    if (mlir::Region *step = loop.maybeGetStep()) {
      Exit stepExit = walk(*step);
      unknown |= stepExit == Exit::Unknown;
      if (stepExit != Exit::FallThrough)
        return std::nullopt;
    }
    if (isDoWhile && !evaluateCondition())
      return std::nullopt;
    if (!finishIteration())
      return std::nullopt;
    State next = std::move(state);
    next.dropValuesOf(op, referenceStores);
    // Without a visible initializer, assume the variable starts each
    // iteration in a new lifetime.
    next.moves.remove_if([](const auto &entry) {
      return !entry.first.template getDefiningOp<cir::AllocaOp>().getInit();
    });
    for (auto &variable : next.moves)
      for (auto &member : variable.second)
        for (UseAfterMoveEvent &move : member.second)
          move.fromEarlierIteration |= op->isAncestor(move.call);
    return next;
  };

  // The first iteration starts from the state before the loop, and the later
  // ones from what holds at the end of every iteration. Find that state
  // without reporting, then report what it reveals.
  std::optional<State> header = iterate(entry);
  if (header && !unknown) {
    bool stable = false;
    {
      llvm::SaveAndRestore silence(reporting, false);
      for (unsigned i = 0; i != 4 && !stable && !unknown; ++i) {
        std::optional<State> next = iterate(*header);
        stable = !next || !header->meet(*next);
      }
    }
    unknown |= !stable;
    if (!unknown)
      iterate(std::move(*header));
  }
  if (unknown)
    return skip(op, entry);
  if (!exits)
    return Exit::Ends;
  state = std::move(*exits);
  return Exit::FallThrough;
}

Exit FunctionAnalysis::visitTry(cir::TryOp op) {
  State entry = state;
  std::optional<State> bodyThrows;
  Exit body;
  {
    llvm::SaveAndRestore saveThrows(throws, &bodyThrows);
    body = walk(op.getTryRegion());
  }
  if (body == Exit::Unknown)
    return skip(op, std::move(entry));
  std::optional<State> exits;
  auto addExit = [&](State paths) {
    paths.dropValuesOf(op, referenceStores);
    join(exits, std::move(paths));
  };
  if (body == Exit::FallThrough)
    addExit(std::move(state));
  // The objects of the body are destroyed before a handler runs. CIRGen wraps
  // the body of a noexcept function in a try with a handler that terminates.
  if (bodyThrows)
    bodyThrows->dropValuesOf(op, referenceStores);
  for (auto [region, handler] :
       llvm::zip(op.getHandlerRegions(), op.getHandlerTypesAttr())) {
    if (!bodyThrows)
      break;
    // An exception that no handler catches unwinds to the enclosing try.
    if (mlir::isa<cir::UnwindAttr>(handler)) {
      addThrow(*bodyThrows);
      continue;
    }
    if (mlir::isa<cir::EhFilterAttr, cir::EhUnexpectedAttr>(handler))
      return skip(op, std::move(entry));
    state = *bodyThrows;
    Exit exit = walk(region);
    if (exit == Exit::Unknown)
      return skip(op, std::move(entry));
    if (exit == Exit::FallThrough)
      addExit(std::move(state));
  }
  if (!exits)
    return Exit::Ends;
  state = std::move(*exits);
  return Exit::FallThrough;
}

void FunctionAnalysis::addThrow(State paths) {
  if (throws)
    join(*throws, std::move(paths));
}

Exit FunctionAnalysis::skip(mlir::Operation *op, State entry) {
  // The jumps out of `op` would reach code with states that are unknown.
  if (jumpsOut(op))
    return Exit::Unknown;
  state = std::move(entry);
  for (mlir::Region &region : op->getRegions())
    havoc(region, op);
  // The code of `op` can throw in any state that it can leave.
  addThrow(state);
  return Exit::FallThrough;
}

void FunctionAnalysis::havoc(mlir::Region &region, mlir::Operation *boundary) {
  region.walk([&](mlir::Operation *op) {
    // Like the walk, forget what `op` can restore through another name.
    forgetAliases(*op);
    for (mlir::Value operand : op->getOperands())
      if (!boundary->isAncestor(operand.getParentRegion()->getParentOp()))
        escape(operand);
  });
}

Object FunctionAnalysis::identifyVariable(mlir::Value address) const {
  if (auto variable = address.getDefiningOp<cir::AllocaOp>()) {
    // CIRGen puts temporaries outside loops and does not mark them `init`.
    // A client can distinguish declarations without that marker from them.
    if (!variable.isDynamic() &&
        mlir::isa<cir::RecordType>(variable.getAllocaType()) &&
        (variable.getInit() ||
         (isDeclaredVariable && isDeclaredVariable(variable))))
      return {variable, std::nullopt};
    return {};
  }
  // A pointer loaded from a reference slot.
  if (address.getDefiningOp<cir::LoadOp>())
    return state.bindings.lookup(address);
  return {};
}

Object FunctionAnalysis::identify(mlir::Value address) const {
  // A base class subobject denotes its object, e.g. to call a member function
  // that the class of the object inherits.
  if (auto base = address.getDefiningOp<cir::BaseClassAddrOp>())
    return identify(base.getSrcAddr());
  auto member = address.getDefiningOp<cir::GetMemberOp>();
  if (!member)
    return identifyVariable(address);
  // Only the data members of a struct are separate objects. The members of
  // a union overlap, and other members of a record can be padding, empty
  // members or bit-field storage. A member of a member is not tracked.
  Object object = identifyVariable(member.getAddr());
  auto record =
      mlir::dyn_cast<cir::StructType>(member.getAddrTy().getPointee());
  if (!object || object.memberIndex || !record ||
      record.getMemberKinds()[member.getIndex()] != cir::RecordMemberKind::Data)
    return {};
  return {object.variable, static_cast<unsigned>(member.getIndex())};
}

mlir::Type FunctionAnalysis::declaredType(mlir::Value address) const {
  if (Object object = identify(address))
    return object.declaredType();
  return getRecordPointee(address);
}

bool FunctionAnalysis::collectRoots(mlir::Value address, Roots &roots,
                                    bool reachable, bool forEscape) const {
  if (Object object = identify(address)) {
    roots[object.address()] |= reachable;
    if (auto it = referentRoots.find(object.address());
        it != referentRoots.end())
      for (auto [root, accessible] : it->second)
        roots[root] |= reachable && accessible;
    return true;
  }
  mlir::Operation *op = address.getDefiningOp();
  if (address.getDefiningOp<cir::AllocaOp>() ||
      (!op &&
       mlir::isa<cir::FuncOp>(address.getParentRegion()->getParentOp()))) {
    roots[address] |= reachable;
    return true;
  }
  if (!op || op->getNumRegions())
    return false;

  bool hasRoot = false, allLocal = true;
  auto call = mlir::dyn_cast<cir::CallOp>(op);
  auto result = call ? getRecordPointee(address) : cir::RecordType();
  if (forEscape && call && !result)
    return false;
  mlir::OperandRange operands =
      call ? call.getArgOperands() : op->getOperands();
  for (auto [index, operand] : llvm::enumerate(operands)) {
    auto ptr = mlir::dyn_cast<cir::PointerType>(operand.getType());
    if (!ptr)
      continue;
    bool canReach = reachable;
    if (result) {
      CallArgumentEffect effect = argumentEffect(call, index);
      if (effect == CallArgumentEffect::Consume)
        continue;
      // Plain scalar pointers, such as string literals, supply no roots.
      mlir::Type pointee = ptr.getPointee();
      while (auto array = mlir::dyn_cast<cir::ArrayType>(pointee))
        pointee = array.getElementType();
      if (mlir::isa<cir::IntType, cir::BoolType, cir::FPTypeInterface>(pointee))
        continue;
      canReach &= effect == CallArgumentEffect::Modify &&
                  containsRecord(declaredType(operand), result);
    }
    hasRoot = true;
    allLocal &= collectRoots(operand, roots, canReach, forEscape);
  }
  return hasRoot && allLocal;
}

mlir::Operation *FunctionAnalysis::lastPointerUse(mlir::Value value) {
  auto cached = lastPointerUses.find(value);
  if (cached != lastPointerUses.end())
    return cached->second;
  mlir::Operation *last = value.getDefiningOp();
  mlir::Block *block = last->getBlock();
  auto include = [&](mlir::Operation *user) {
    if (user)
      user = block->findAncestorOpInBlock(*user);
    if (!user)
      return false;
    if (last->isBeforeInBlock(user))
      last = user;
    return true;
  };
  for (mlir::Operation *user : value.getUsers()) {
    if (!include(user))
      return lastPointerUses[value] = nullptr;
    // Root collection can follow a derived pointer back through its operands.
    if (!user->getNumRegions())
      for (mlir::Value result : user->getResults())
        if (mlir::isa<cir::PointerType>(result.getType()) &&
            !include(lastPointerUse(result)))
          return lastPointerUses[value] = nullptr;
  }
  return lastPointerUses[value] = last;
}

void FunctionAnalysis::forgetAliases(mlir::Operation &op) {
  // There is nothing to forget without a reference or a move.
  if (referentRoots.empty() || state.moves.empty() ||
      !mlir::isa<cir::CallOp, cir::StoreOp, cir::CopyOp, cir::SetBitfieldOp>(
          op))
    return;
  auto writeThrough = [&](mlir::Value operand) {
    if (!mlir::isa<cir::PointerType>(operand.getType()))
      return;
    Object object = identify(operand);
    Roots roots;
    collectRoots(operand, roots);
    for (auto [root, reachable] : roots)
      if (reachable && (!object || root != object.address()))
        state.moves.erase(root);
    for (const auto &[slot, slotRoots] : referentRoots)
      if (!roots.contains(slot) && state.moves.contains(slot) &&
          llvm::any_of(roots, [&slotRoots = slotRoots](const auto &root) {
            return slotRoots.contains(root.first);
          }))
        state.moves.erase(slot);
  };

  if (auto call = mlir::dyn_cast<cir::CallOp>(op)) {
    for (auto [index, argument] : llvm::enumerate(call.getArgOperands())) {
      if (!mlir::isa<cir::PointerType>(argument.getType()))
        continue;
      auto effect = argumentEffect(call, index);
      if (effect == CallArgumentEffect::Modify ||
          effect == CallArgumentEffect::Consume)
        writeThrough(argument);
    }
  } else if (auto store = mlir::dyn_cast<cir::StoreOp>(op)) {
    writeThrough(store.getAddr());
  } else if (auto copy = mlir::dyn_cast<cir::CopyOp>(op)) {
    writeThrough(copy.getDst());
  } else if (auto set = mlir::dyn_cast<cir::SetBitfieldOp>(op)) {
    auto member = set.getAddr().getDefiningOp<cir::GetMemberOp>();
    // The direct write is handled separately, preserving other members.
    writeThrough(member ? member.getAddr() : set.getAddr());
  }
}

void FunctionAnalysis::forget(Object object) {
  if (!object)
    return;
  auto it = state.moves.find(object.address());
  if (it == state.moves.end())
    return;
  if (!object.memberIndex) {
    state.moves.erase(it);
    return;
  }
  // A write to a member also changes the whole variable.
  it->second.erase(std::nullopt);
  it->second.erase(object.memberIndex);
  if (it->second.empty())
    state.moves.erase(it);
}

void FunctionAnalysis::bind(mlir::Value value, Object object,
                            cir::StoreOp store) {
  if (object) {
    state.bindings[value] = object;
    if (store)
      referenceStores.try_emplace(value, store);
  }
}

void FunctionAnalysis::retire(mlir::Value address) {
  Object object = identify(address);
  forget(object);
  // When the slot of a reference ends, only that reference is gone. The
  // pointers already loaded from it stay valid as long as the object.
  state.bindings.erase(address);
  if (object)
    state.bindings.remove_if(
        [&](const auto &entry) { return object.overlaps(entry.second); });
}

void FunctionAnalysis::escape(mlir::Value address, bool followCall) {
  if (!mlir::isa<cir::PointerType>(address.getType()))
    return;
  Roots roots;
  Object object = identify(address);
  if (!object)
    object = state.bindings.lookup(address);
  if (object) {
    roots[object.address()] = true;
    if (auto it = referentRoots.find(object.address());
        it != referentRoots.end())
      roots.insert(it->second.begin(), it->second.end());
  } else if (followCall && address.getDefiningOp<cir::CallOp>()) {
    collectRoots(address, roots, /*reachable=*/true, /*forEscape=*/true);
  }
  for (auto [root, reachable] : roots)
    if (reachable && (referentRoots.contains(root) || identify(root))) {
      state.escaped.insert(root);
      state.moves.erase(root);
    }
}

const Moves *FunctionAnalysis::findMoves(Object object) const {
  auto it = state.moves.find(object.address());
  if (it == state.moves.end())
    return nullptr;
  auto calls = it->second.find(object.memberIndex);
  return calls == it->second.end() ? nullptr : &calls->second;
}

bool FunctionAnalysis::reportUse(Object object, UseAfterMoveEvent use,
                                 UseAfterMoveKind kind) {
  const Moves *moves = findMoves(object);
  if (!moves || !llvm::all_of(*moves, [&](const UseAfterMoveEvent &move) {
        return overlap(move, use);
      }))
    return false;
  if (kind == UseAfterMoveKind::Move &&
      !getBase(use.call.getArgOperand(use.argument)) &&
      llvm::all_of(*moves, [](UseAfterMoveEvent move) {
        return getBase(move.call.getArgOperand(move.argument)).has_value();
      }))
    return false;
  std::pair<mlir::Operation *, unsigned> key{use.call, use.argument};
  if (!reporting || reported.contains(key))
    return true;
  if (!report({llvm::to_vector<2>(*moves), use, kind, object.variable,
               object.memberIndex}))
    return false;
  reported.insert(key);
  return true;
}

void FunctionAnalysis::recordMove(Object source, UseAfterMoveEvent move,
                                  Object destination) {
  forget(source);
  if (!state.escaped.contains(source.address()) &&
      !source.overlaps(destination))
    state.moves[source.address()][source.memberIndex] = {move};
}

static cir::RecordType getRecordPointee(mlir::Value value) {
  auto pointer = mlir::dyn_cast<cir::PointerType>(value.getType());
  return pointer ? mlir::dyn_cast<cir::RecordType>(pointer.getPointee())
                 : cir::RecordType();
}

static llvm::SmallVector<mlir::Type> unpaddedMembers(cir::RecordType record) {
  llvm::SmallVector<mlir::Type> members;
  for (auto [type, kind] :
       llvm::zip_equal(record.getMembers(), record.getMemberKinds()))
    if (kind != cir::RecordMemberKind::Pad)
      members.push_back(type);
  return members;
}

/// A record can contain another record through a member or a base, but
/// never through a pointer. Conservatively allow incomplete layouts.
static bool containsRecord(mlir::Type type, cir::RecordType target) {
  while (auto array = mlir::dyn_cast_if_present<cir::ArrayType>(type))
    type = array.getElementType();
  auto record = mlir::dyn_cast_if_present<cir::RecordType>(type);
  return record &&
         (record == target || record.isIncomplete() || target.isIncomplete() ||
          unpaddedMembers(record) == unpaddedMembers(target) ||
          llvm::any_of(record.getMembers(), [&](mlir::Type member) {
            return containsRecord(member, target);
          }));
}

/// A returned address is kept if it escapes immediate access to the object.
bool FunctionAnalysis::keepsResultAddress(mlir::Value address) const {
  return llvm::any_of(address.getUsers(), [&](mlir::Operation *user) {
    if (auto call = mlir::dyn_cast<cir::CallOp>(user)) {
      mlir::OperandRange args = call.getArgOperands();
      if (!llvm::is_contained(args, address))
        return true;
      auto callee = symbols.lookup<cir::FuncOp>(call.getCallee().value_or(""));
      if (!callee || !callee.isCxxConstructor() ||
          !llvm::is_contained(args.drop_front(), address))
        return false;
      auto kind =
          mlir::cast<cir::CXXCtorAttr>(callee.getFuncInfoAttr()).getCtorKind();
      return kind != cir::CtorKind::Copy && kind != cir::CtorKind::Move;
    }
    if (auto copy = mlir::dyn_cast<cir::CopyOp>(user))
      return copy.getSrc() != address || copy.getDst() == address;
    if (auto store = mlir::dyn_cast<cir::StoreOp>(user)) {
      Roots roots;
      return store.getValue() == address &&
             (address.getDefiningOp<cir::BaseClassAddrOp>() ||
              !isReferenceSlot(
                  store.getAddr().getDefiningOp<cir::AllocaOp>()) ||
              !collectRoots(address, roots));
    }
    if (mlir::isa<cir::GetMemberOp, cir::BaseClassAddrOp>(user))
      return keepsResultAddress(user->getResult(0));
    return !mlir::isa<cir::LoadOp, cir::GetBitfieldOp, cir::SetBitfieldOp>(
        user);
  });
}

void FunctionAnalysis::useArguments(cir::CallOp call, unsigned first,
                                    bool keepsAddresses) {
  mlir::OperandRange args = call.getArgOperands();
  // The call moves from the objects it consumes after it received all of its
  // arguments, so a use of the same call is in a later iteration of a loop.
  // It can also restore them through another argument.
  llvm::SmallVector<std::pair<Object, unsigned>, 1> consumed;
  llvm::SmallVector<Object, 2> modified;
  auto result = call->getNumResults() ? getRecordPointee(call->getResult(0))
                                      : cir::RecordType();
  if (result &&
      (isResultUnused(call) || !keepsResultAddress(call->getResult(0))))
    result = {};
  for (unsigned index = first; index != args.size(); ++index) {
    Object object = identify(args[index]);
    CallArgumentEffect effect = argumentEffect(call, index);
    if (effect == CallArgumentEffect::Consume) {
      if (object) {
        reportUse(object, {call, index}, UseAfterMoveKind::Move);
        consumed.push_back({object, index});
      }
      continue;
    }
    if (object && effect == CallArgumentEffect::Read &&
        reportUse(object, {call, index}, UseAfterMoveKind::Call)) {
      // Only the first use after a move is reported.
      forget(object);
    }
    if (keepsAddresses || (result && effect == CallArgumentEffect::Modify &&
                           containsRecord(declaredType(args[index]), result))) {
      // Only a call that can keep its argument follows an earlier call.
      escape(args[index], /*followCall=*/true);
    } else if (object && effect == CallArgumentEffect::Modify) {
      forget(object);
      modified.push_back(object);
    }
  }
  for (auto [object, index] : consumed)
    if (llvm::none_of(modified, [&, &object = object](const Object &other) {
          return object.overlaps(other);
        }))
      recordMove(object, {call, index}, Object());
}

void FunctionAnalysis::visitCall(cir::CallOp call) {
  mlir::OperandRange args = call.getArgOperands();
  std::optional<llvm::StringRef> name = call.getCallee();
  auto callee = name ? symbols.lookup<cir::FuncOp>(*name) : cir::FuncOp();
  // Only the effects of special members are modeled. Even a special member
  // can return a reference to an operand, so its effects are only modeled
  // when its result is unused. Other calls use the objects whose address
  // they receive, and can modify or consume them.
  if (!callee || args.empty() || !callee.isCXXSpecialMemberFunction() ||
      !isResultUnused(call)) {
    useArguments(call, /*first=*/0, /*keepsAddresses=*/false);
    return;
  }

  mlir::Value destination = args.front();
  if (callee.isCxxDestructor()) {
    retire(destination);
    return;
  }
  if (callee.isCxxSpecialAssignment()) {
    // An assignment reads its source. A move assignment also moves from it.
    // A user-defined assignment operator can modify both of its operands.
    auto assign = mlir::cast<cir::CXXAssignAttr>(callee.getFuncInfoAttr());
    bool isMove = assign.getAssignKind() == cir::AssignKind::Move;
    Object source = args.size() == 2 && !assign.getIsTrivial()
                        ? identify(args[1])
                        : Object();
    Object destinationObject = identify(destination);
    bool accepted = source && reportUse(source, {call, 1},
                                        isMove ? UseAfterMoveKind::Move
                                               : UseAfterMoveKind::Copy);
    forget(destinationObject);
    if (source && isMove)
      recordMove(source, {call, 1}, destinationObject);
    else if (accepted)
      forget(source);
    return;
  }

  // Only the ordinary `(this, source)` operands identify the source of a
  // copy or move. A base object constructor of a class with virtual bases
  // also takes a VTT, and a constructor with default arguments takes more
  // operands. They still construct their destination, which is handled
  // below. A trivial move is a copy, which leaves its source unchanged.
  auto ctor = mlir::cast<cir::CXXCtorAttr>(callee.getFuncInfoAttr());
  const cir::CtorKind kind = ctor.getCtorKind();
  Object source =
      args.size() == 2 && !ctor.getIsTrivial() &&
              (kind == cir::CtorKind::Copy || kind == cir::CtorKind::Move)
          ? identify(args[1])
          : Object();
  if (source && kind == cir::CtorKind::Copy &&
      reportUse(source, {call, 1}, UseAfterMoveKind::Copy)) {
    // A copy constructor can modify its source, e.g. a mutable member of it,
    // so another copy needs another move to be reported.
    forget(source);
  }

  // The source is read before the destination is constructed. Constructing
  // an object in storage that held a moved-from object starts a new object.
  Object destinationObject = identify(destination);
  retire(destination);
  if (source && kind == cir::CtorKind::Move) {
    reportUse(source, {call, 1}, UseAfterMoveKind::Move);
    recordMove(source, {call, 1}, destinationObject);
    return;
  }
  if (source)
    return;
  if (!ctor.getIsTrivial()) {
    useArguments(call, /*first=*/1, /*keepsAddresses=*/true);
    return;
  }
  for (mlir::Value arg : args.drop_front())
    escape(arg);
}

/// A projected address does not escape when it is only read, including
/// through further projections. A direct bit-field write is also modelled
/// when the analysis can name the containing struct.
static bool hasOnlyLocalMemberAccesses(mlir::Value address,
                                       bool allowBitfieldWrite = false) {
  return llvm::all_of(address.getUsers(), [&](mlir::Operation *user) {
    if (auto member = mlir::dyn_cast<cir::GetMemberOp>(user))
      return hasOnlyLocalMemberAccesses(member.getResult());
    return mlir::isa<cir::LoadOp, cir::GetBitfieldOp>(user) ||
           (allowBitfieldWrite && mlir::isa<cir::SetBitfieldOp>(user));
  });
}

void FunctionAnalysis::visit(mlir::Operation &op) {
  forgetAliases(op);
  if (auto call = mlir::dyn_cast<cir::CallOp>(op)) {
    visitCall(call);
  } else if (auto construct = mlir::dyn_cast<cir::ConstructCatchParamOp>(op)) {
    retire(construct.getParamAddr());
  } else if (auto init = mlir::dyn_cast<cir::InitCatchParamOp>(op)) {
    retire(init.getParamAddr());
  } else if (mlir::isa<cir::LifetimeStartOp, cir::LifetimeEndOp>(op)) {
    // Either marker ends what the analysis knows about the storage. A new
    // lifetime does not inherit the moves from the previous one.
    retire(op.getOperand(0));
  } else if (auto store = mlir::dyn_cast<cir::StoreOp>(op)) {
    forget(identify(store.getAddr()));
    auto slot = store.getAddr().getDefiningOp<cir::AllocaOp>();
    mlir::Value value = store.getValue();
    // A reference to a base class subobject only denotes a part of the
    // object, at an offset the binding does not keep.
    if (!isReferenceSlot(slot) || value.getDefiningOp<cir::BaseClassAddrOp>()) {
      escape(value);
    } else if (Object object = identify(value)) {
      bind(store.getAddr(), object, store);
    } else if (getRecordPointee(value)) {
      // A reference to an object that the analysis cannot name otherwise,
      // like a reference parameter or the element of a range-based for loop,
      // names it by its slot only if all its roots are local. CIRGen allocates
      // the slot outside of a loop, and binding it again in the next iteration
      // refers to another object.
      Object referent{slot, std::nullopt};
      forget(referent);
      Roots roots;
      if (collectRoots(value, roots)) {
        bind(store.getAddr(), referent, store);
        referentRoots[store.getAddr()] = std::move(roots);
      }
    }
  } else if (auto load = mlir::dyn_cast<cir::LoadOp>(op)) {
    // Bind the loaded pointer now: the end of the reference slot does not
    // change the value it already loaded.
    if (Object object = state.bindings.lookup(load.getAddr());
        object && load.getAddr().getDefiningOp<cir::AllocaOp>()) {
      mlir::Value result = load.getResult();
      bind(result, object);
      if (mlir::Operation *last = lastPointerUse(result)) {
        auto &bindings = endBindings[last];
        if (!llvm::is_contained(bindings, result))
          bindings.push_back(result);
      }
    }
  } else if (auto copy = mlir::dyn_cast<cir::CopyOp>(op)) {
    // A trivial copy says nothing about the value category of its source.
    forget(identify(copy.getDst()));
  } else if (auto set = mlir::dyn_cast<cir::SetBitfieldOp>(op)) {
    auto member = set.getAddr().getDefiningOp<cir::GetMemberOp>();
    if (!member ||
        !mlir::isa<cir::StructType>(member.getAddrTy().getPointee())) {
      escape(set.getAddr());
      return;
    }
    Object object = identify(member.getAddr());
    if (!object)
      return;
    if (object.memberIndex) {
      forget(object);
    } else if (auto it = state.moves.find(object.address());
               it != state.moves.end()) {
      // The bit-field write changes the whole object, but no tracked member.
      it->second.erase(std::nullopt);
      if (it->second.empty())
        state.moves.erase(it);
    }
  } else if (auto member = mlir::dyn_cast<cir::GetMemberOp>(op)) {
    bool canWriteBitfield =
        mlir::isa<cir::StructType>(member.getAddrTy().getPointee()) &&
        identify(member.getAddr());
    if (!identify(member.getResult()) &&
        !hasOnlyLocalMemberAccesses(member.getResult(), canWriteBitfield))
      escape(member.getAddr());
  } else if (!mlir::isa<cir::AllocaOp, cir::BaseClassAddrOp, cir::GetBitfieldOp,
                        cir::VTableGetVPtrOp>(op)) {
    // This includes casts, even at offset zero: they never denote the same
    // object as the whole variable.
    for (mlir::Value operand : op.getOperands())
      escape(operand);
  }
}

void cir::analyzeUseAfterMove(
    mlir::ModuleOp module,
    llvm::function_ref<bool(const UseAfterMoveFinding &)> report,
    ClassifyCallArgument classify,
    llvm::function_ref<bool(cir::AllocaOp)> isDeclaredVariable) {
  const mlir::SymbolTable symbols(module);
  for (auto func : module.getOps<cir::FuncOp>()) {
    // A goto can reach a label from anywhere in the function.
    if (func.isDeclaration() ||
        func.walk([](cir::LabelOp) { return mlir::WalkResult::interrupt(); })
            .wasInterrupted())
      continue;
    FunctionAnalysis(symbols, report, classify, isDeclaredVariable)
        .walk(func.getBody());
  }
}
