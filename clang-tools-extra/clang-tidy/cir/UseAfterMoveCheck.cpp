//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UseAfterMoveCheck.h"
#include "../ClangTidyDiagnosticConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/SourceManager.h"
#include "clang/CIR/CIRGenerator.h"
#include "clang/CIR/Dialect/Analysis/CIRUseAfterMoveAnalysis.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringSwitch.h"
#include <optional>

namespace clang::tidy::cir_check {

namespace {

/// Numbers the full-expressions of a function in the order in which they are
/// evaluated, but for jumps and later iterations of loops, and maps each call
/// to the number of its full-expression. C++ sequences full-expressions, so
/// calls with different numbers are sequenced, and a call can only reach a
/// call with a smaller number, or itself, through a loop.
class StatementOrder {
public:
  explicit StatementOrder(const FunctionDecl &Function) {
    // The initializers of a constructor run in the order they are listed.
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(&Function))
      for (const CXXCtorInitializer *Init : Ctor->inits())
        indexExpr(Init->getInit(), ++Number);
    indexStmt(Function.getBody());
  }

  /// The number of the full-expression of `Call`, a CXXConstructExpr or a
  /// CallExpr, or 0 if there is none, e.g. in a default argument.
  unsigned lookup(const Expr *Call) const { return Numbers.lookup(Call); }

private:
  void indexStmt(const Stmt *S) {
    if (!S)
      return;
    if (const auto *E = dyn_cast<Expr>(S)) {
      indexExpr(E, ++Number);
      return;
    }
    if (const auto *Decls = dyn_cast<DeclStmt>(S)) {
      // Each declarator is initialized by a full-expression of its own.
      for (const Decl *D : Decls->decls())
        if (const auto *Var = dyn_cast<VarDecl>(D);
            Var && Var->hasLocalStorage())
          indexExpr(Var->getInit(), ++Number);
      return;
    }
    // The increment of a loop is evaluated after its body.
    if (const auto *For = dyn_cast<ForStmt>(S)) {
      const Stmt *Parts[] = {For->getInit(),
                             For->getConditionVariableDeclStmt(),
                             For->getCond(), For->getBody(), For->getInc()};
      for (const Stmt *Part : Parts)
        indexStmt(Part);
      return;
    }
    if (const auto *For = dyn_cast<CXXForRangeStmt>(S)) {
      const Stmt *Parts[] = {For->getInit(),      For->getRangeStmt(),
                             For->getBeginStmt(), For->getEndStmt(),
                             For->getCond(),      For->getLoopVarStmt(),
                             For->getBody(),      For->getInc()};
      for (const Stmt *Part : Parts)
        indexStmt(Part);
      return;
    }
    for (const Stmt *Child : S->children())
      indexStmt(Child);
  }

  void indexExpr(const Expr *E, unsigned Number) {
    // A default argument or member initializer is shared by all the places
    // that use it.
    if (!E || isa<CXXDefaultArgExpr, CXXDefaultInitExpr>(E))
      return;
    if (isa<CXXConstructExpr, CallExpr>(E)) {
      auto [It, Inserted] = Numbers.try_emplace(E, Number);
      if (!Inserted && It->second != Number)
        It->second = 0;
    }
    // The body of a lambda or of a statement expression is not an expression,
    // so its statements are not numbered as part of this one.
    for (const Stmt *Child : E->children())
      if (const auto *ChildExpr = dyn_cast_or_null<Expr>(Child))
        indexExpr(ChildExpr, Number);
  }

  unsigned Number = 0;
  llvm::DenseMap<const Expr *, unsigned> Numbers;
};

/// An argument of a call, counted as the analysis counts them: the object of
/// a member function call, or the object that a constructor initializes,
/// comes first.
struct CallArgument {
  /// The CXXConstructExpr or CallExpr of the call.
  const Expr *Call = nullptr;
  const FunctionDecl *Callee = nullptr;
  /// The argument, or null for the object that a constructor initializes.
  const Expr *Arg = nullptr;
  /// The parameter that the argument initializes, if any.
  const ParmVarDecl *Param = nullptr;
  /// Whether the argument is the object of a member function call.
  bool IsObject = false;
};

} // namespace

/// Map `Event` back to the AST. Return no argument if CIRGen did not emit the
/// call with an operand for each argument, e.g. for a constructor that takes
/// a VTT.
static CallArgument getCallArgument(const cir::CIRGenerator &Generator,
                                    const cir::UseAfterMoveEvent &Event) {
  const Expr *E = Generator.getSourceExpr(Event.call);
  const FunctionDecl *Callee = nullptr;
  const Expr *Object = nullptr;
  ArrayRef<const Expr *> Args;
  // The number of operands before the first of `Args`, and before the
  // operand of the first parameter.
  unsigned ArgsBegin = 0, ParamsBegin = 0;
  if (const auto *Construct = dyn_cast_or_null<CXXConstructExpr>(E)) {
    Callee = Construct->getConstructor();
    Args = {Construct->getArgs(), Construct->getNumArgs()};
    ArgsBegin = ParamsBegin = 1;
  } else if (const auto *Member = dyn_cast_or_null<CXXMemberCallExpr>(E)) {
    Callee = Member->getMethodDecl();
    Object = Member->getImplicitObjectArgument();
    Args = {Member->getArgs(), Member->getNumArgs()};
    ArgsBegin = ParamsBegin = 1;
  } else if (const auto *Call = dyn_cast_or_null<CallExpr>(E)) {
    Callee = Call->getDirectCallee();
    Args = {Call->getArgs(), Call->getNumArgs()};
    // A member operator receives its object as its first argument.
    if (const auto *Method = dyn_cast_or_null<CXXMethodDecl>(Callee))
      ParamsBegin = Method->isImplicitObjectMemberFunction();
  }
  const unsigned Index = Event.argument;
  cir::CallOp CallOp = Event.call;
  if (!E || CallOp.getArgOperands().size() != ArgsBegin + Args.size())
    return {};
  CallArgument Result{E, Callee,
                      Index < ArgsBegin ? Object : Args[Index - ArgsBegin]};
  Result.IsObject = Callee && Index < ParamsBegin && !isa<CXXConstructExpr>(E);
  if (Callee && Index >= ParamsBegin &&
      Index - ParamsBegin < Callee->getNumParams())
    Result.Param = Callee->getParamDecl(Index - ParamsBegin);
  return Result;
}

/// The class in `std` of the object that `Arg` passes, or points to, as the
/// object of a member function call with `->` does. The object of a call to
/// an inherited member function is converted to its base class, in which
/// libstdc++ declares the members of `std::shared_ptr`, for example.
static const CXXRecordDecl *getStandardClass(const Expr *Arg) {
  QualType Type = Arg->IgnoreParenImpCasts()->getType();
  if (Type->isPointerType())
    Type = Type->getPointeeType();
  const CXXRecordDecl *Record = Type->getAsCXXRecordDecl();
  return Record && Record->isInStdNamespace() && Record->getIdentifier()
             ? Record
             : nullptr;
}

/// Whether `Arg` is, or points to, an object that is null after a move, as
/// the standard smart pointers are, so that only dereferencing one relies on
/// its value.
static bool isStandardSmartPointer(const Expr *Arg) {
  const CXXRecordDecl *Record = getStandardClass(Arg);
  return Record && llvm::is_contained({"unique_ptr", "shared_ptr", "weak_ptr"},
                                      Record->getName());
}

/// Whether a call only reads what the standard specifies about the moved-from
/// object that it receives as `A`, like whether a `std::optional` holds a
/// value, which comparing it with `std::nullopt` also reads, or whether a
/// `std::thread` is joinable.
static bool readsSpecifiedState(const CallArgument &A) {
  const CXXRecordDecl *Record = A.Arg ? getStandardClass(A.Arg) : nullptr;
  if (!Record || !A.Callee)
    return false;
  const auto *Method = dyn_cast<CXXMethodDecl>(A.Callee);
  if (!A.IsObject || !Method)
    return Record->getName() == "optional" &&
           A.Callee->isOverloadedOperator() &&
           llvm::any_of(A.Callee->parameters(), [](const ParmVarDecl *Param) {
             const CXXRecordDecl *Type =
                 Param->getType().getNonReferenceType()->getAsCXXRecordDecl();
             return Type && Type->isInStdNamespace() && Type->getIdentifier() &&
                    Type->getName() == "nullopt_t";
           });
  const auto *Conversion = dyn_cast<CXXConversionDecl>(Method);
  const bool ToBool =
      Conversion && Conversion->getConversionType()->isBooleanType();
  const StringRef Name =
      Method->getIdentifier() ? Method->getName() : StringRef();
  return llvm::StringSwitch<bool>(Record->getName())
      .Case("optional", ToBool || Name == "has_value")
      .Case("variant", Name == "index" || Name == "valueless_by_exception")
      .Cases({"unique_lock", "shared_lock"},
             ToBool || Name == "owns_lock" || Name == "mutex")
      .Cases({"thread", "jthread"}, Name == "joinable" || Name == "get_id")
      .Cases({"future", "shared_future", "packaged_task"}, Name == "valid")
      .Default(false);
}

/// Whether `A` passes on the value category of a forwarding reference with
/// `std::forward`, to a function other than a move constructor or a move
/// assignment, which only the callee knows whether it moves from.
static bool isForward(const CallArgument &A) {
  const auto *Call = dyn_cast<CallExpr>(A.Arg->IgnoreParenImpCasts());
  const FunctionDecl *Callee = Call ? Call->getDirectCallee() : nullptr;
  const auto *Ctor = dyn_cast<CXXConstructorDecl>(A.Callee);
  const auto *Method = dyn_cast<CXXMethodDecl>(A.Callee);
  return Callee && Callee->isInStdNamespace() && Callee->getIdentifier() &&
         Callee->getName() == "forward" &&
         !(Ctor && Ctor->isMoveConstructor()) &&
         !(Method && Method->isMoveAssignmentOperator());
}

/// Find a named member type such as the `value_type` of a container.
static QualType getMemberType(const CXXRecordDecl &Class, StringRef Name) {
  ASTContext &Context = Class.getASTContext();
  for (const NamedDecl *D : Class.lookup(&Context.Idents.get(Name)))
    if (const auto *Alias = dyn_cast<TypedefNameDecl>(D))
      return Alias->getUnderlyingType();
  return {};
}

static bool isMemberType(const CXXRecordDecl &Class, StringRef Name,
                         QualType Type) {
  QualType Member = getMemberType(Class, Name);
  return !Member.isNull() &&
         ASTContext::hasSameUnqualifiedType(Member, Type.getNonReferenceType());
}

/// Whether `Method` may leave the object that it receives as `A` unchanged,
/// as a member of a map or a set with unique keys does if it holds an element
/// with the same key. The other standard containers always insert, and
/// `insert_or_assign` assigns the mapped value if it does not insert it, but
/// only an element of the type of the argument moves from it: an element
/// like a `std::string_view` only borrows a `std::string`. For other classes,
/// only the name of the member tells.
static bool mayNotInsert(const CallArgument &A, const CXXMethodDecl &Method) {
  const StringRef Name = Method.getName();
  const CXXRecordDecl &Class = *Method.getParent();
  if (Name == "emplace_back" || Name == "emplace_front") {
    QualType ValueType = getMemberType(Class, "value_type");
    return !ValueType.isNull() &&
           ValueType.isTriviallyCopyableType(Class.getASTContext());
  }
  if (!llvm::is_contained({"insert", "emplace", "emplace_hint", "try_emplace",
                           "insert_or_assign"},
                          Name))
    return false;
  if (!Class.isInStdNamespace() || !Class.getIdentifier())
    return true;
  if (Name == "insert_or_assign" && A.Param &&
      A.Param == Method.parameters().back())
    return !isMemberType(Class, "mapped_type", A.Param->getType());
  if (llvm::is_contained({"map", "set", "unordered_map", "unordered_set",
                          "flat_map", "flat_set"},
                         Class.getName()))
    return true;
  return !A.Param || !isMemberType(Class, "value_type", A.Param->getType());
}

/// Whether a call moves from the object that it receives as `A`, by binding
/// it to a non-const rvalue reference to a class, which includes calling a
/// member function with a `&&` qualifier on the object. Some functions pass
/// the reference on instead, like `std::get`, which returns it, or
/// `std::forward_as_tuple`, but a move assignment moves even if it returns an
/// rvalue reference. The object of an assignment is its destination, even
/// with a `&&` qualifier. An argument that `std::forward` passes on is only
/// moved from by a move constructor or a move assignment. A move leaves an
/// object of a trivially copyable class, like a `std::string_view`, unchanged.
static bool isMove(const CallArgument &A) {
  const auto *Method = dyn_cast_or_null<CXXMethodDecl>(A.Callee);
  QualType Type;
  if (A.Param)
    Type = A.Param->getType();
  else if (A.IsObject && Method)
    Type = Method->getFunctionObjectParameterReferenceType();
  if (Type.isNull() || !A.Arg || isForward(A) ||
      (A.IsObject && A.Callee->getOverloadedOperator() == OO_Equal) ||
      !Type->isRValueReferenceType() ||
      Type.getNonReferenceType().isConstQualified() ||
      !Type.getNonReferenceType()->isRecordType() ||
      Type.getNonReferenceType().isTriviallyCopyableType(
          A.Callee->getASTContext()) ||
      (A.Callee->getReturnType()->isRValueReferenceType() &&
       !(Method && Method->isMoveAssignmentOperator())) ||
      A.Callee->getOverloadedOperator() == OO_Subscript)
    return false;
  const IdentifierInfo *Name = A.Callee->getIdentifier();
  if (!Name)
    return true;
  if (Method)
    return !mayNotInsert(A, *Method);
  return !A.Callee->isInStdNamespace() || !Name->isStr("forward_as_tuple");
}

/// What a call does with the object that it receives as `A`. Dereferencing
/// the object reads it, even through a non-const operator. A call that takes
/// the object as const also reads it, but only dereferencing a smart pointer
/// relies on its value, and some calls only read what the standard specifies
/// about an object of a standard type after a move. Any other call can modify
/// the object.
static cir::CallArgumentEffect classify(const CallArgument &A) {
  if (isMove(A))
    return cir::CallArgumentEffect::Consume;
  const bool SmartPointer = A.Arg && isStandardSmartPointer(A.Arg);
  if (const auto *Method = dyn_cast_or_null<CXXMethodDecl>(A.Callee);
      A.IsObject && Method) {
    const OverloadedOperatorKind Op = Method->getOverloadedOperator();
    if (Op == OO_Arrow || (Op == OO_Star && Method->getNumParams() == 0))
      return cir::CallArgumentEffect::Read;
    if (Method->isConst())
      return (SmartPointer && Op != OO_Subscript) || readsSpecifiedState(A)
                 ? cir::CallArgumentEffect::Inspect
                 : cir::CallArgumentEffect::Read;
  }
  const QualType Pointee =
      A.Param ? A.Param->getType()->getPointeeType() : QualType();
  if (Pointee.isNull() || !Pointee.isConstQualified())
    return cir::CallArgumentEffect::Modify;
  return SmartPointer || readsSpecifiedState(A)
             ? cir::CallArgumentEffect::Inspect
             : cir::CallArgumentEffect::Read;
}

static bool shareLoop(cir::CallOp Move, cir::CallOp Use) {
  for (mlir::Operation *Parent = Move->getParentOp(); Parent;
       Parent = Parent->getParentOp())
    if (mlir::isa<cir::LoopOpInterface>(Parent) && Parent->isAncestor(Use))
      return true;
  return false;
}

void checkUseAfterMove(const cir::CIRGenerator &Generator, ASTContext &AST,
                       ClangTidyContext &Context) {
  static constexpr llvm::StringLiteral CheckName = "cir-use-after-move";
  const SourceManager &SM = AST.getSourceManager();
  cir::FuncOp CurrentFunction;
  std::optional<StatementOrder> Order;

  cir::analyzeUseAfterMove(
      Generator.getModule(),
      [&](const cir::UseAfterMoveFinding &Finding) {
        const CallArgument Use = getCallArgument(Generator, Finding.use);
        if (!Use.Arg)
          return false;
        // A smart pointer is null after a move: copying or moving it again
        // does not rely on what it pointed to.
        if (Finding.kind != cir::UseAfterMoveKind::Call &&
            ((!Use.Param && !Use.IsObject) || isStandardSmartPointer(Use.Arg)))
          return false;

        // The findings in a function are reported one after the other. Only
        // number the statements of the functions that have one.
        auto Function = Finding.use.call->getParentOfType<cir::FuncOp>();
        if (Function != CurrentFunction) {
          CurrentFunction = Function;
          Order.reset();
          if (const auto *FD = dyn_cast_or_null<FunctionDecl>(
                  Generator.getDeclForMangledName(Function.getSymName())))
            Order.emplace(*FD);
        }
        if (!Order)
          return false;
        const Expr *UseArg = Use.Arg->IgnoreParenImpCasts();
        const SourceLocation UseLoc = UseArg->getExprLoc();
        const unsigned UseNumber = Order->lookup(Use.Call);
        if (UseLoc.isInvalid() || !UseNumber)
          return false;

        // The analysis knows the order in which CIRGen emitted the calls.
        // Only report them if C++ sequences each move before the use. A call
        // that moves from the object it uses did so in an earlier iteration.
        struct Move {
          unsigned Number;
          bool InEarlierIteration;
          const Expr *Arg;
        };
        SmallVector<Move, 1> Moves;
        for (const cir::UseAfterMoveEvent &Event : Finding.moves) {
          const CallArgument M = getCallArgument(Generator, Event);
          // A member function with a `&&` qualifier often moves only a part
          // of its object, like a getter that moves a member out of it, so
          // calling a different one is not a second move.
          if (!isMove(M) ||
              (M.IsObject && Use.IsObject &&
               Finding.kind == cir::UseAfterMoveKind::Move &&
               M.Callee->getCanonicalDecl() != Use.Callee->getCanonicalDecl()))
            return false;
          const unsigned MoveNumber = Order->lookup(M.Call);
          const bool SameCall = Event.call == Finding.use.call;
          if (!MoveNumber || (MoveNumber == UseNumber && !SameCall))
            return false;
          const Expr *MoveArg = M.Arg->IgnoreParenImpCasts();
          // A macro whose body both moves and uses leaves nothing to fix at
          // the place where it is used, unlike code passed to it as arguments.
          if (!SameCall && SM.isMacroBodyExpansion(M.Call->getExprLoc()) &&
              SM.isMacroBodyExpansion(Use.Call->getExprLoc()) &&
              SM.getExpansionLoc(M.Call->getExprLoc()) ==
                  SM.getExpansionLoc(Use.Call->getExprLoc()))
            return false;
          Moves.push_back({MoveNumber,
                           (Event.fromEarlierIteration || SameCall ||
                            MoveNumber > UseNumber) &&
                               shareLoop(Event.call, Finding.use.call),
                           MoveArg});
        }
        llvm::sort(Moves, [](const Move &A, const Move &B) {
          return A.Number < B.Number;
        });
        // The note can be in the main file even if the use is in a system
        // header, and would then let the warning through.
        if (!Context.getOptions().SystemHeaders.value_or(false) &&
            (SM.isInSystemHeader(UseLoc) || SM.isInSystemMacro(UseLoc)))
          return false;

        static constexpr llvm::StringLiteral Messages[] = {
            "copy of a moved-from object", "move from a moved-from object",
            "use of a moved-from object"};
        Context.diag(CheckName, UseLoc,
                     Messages[static_cast<unsigned>(Finding.kind)])
            << UseArg->getSourceRange();
        for (const Move &M : Moves)
          if (M.Arg->getExprLoc().isValid())
            Context.diag(CheckName, M.Arg->getExprLoc(),
                         M.InEarlierIteration
                             ? "object moved from here in an earlier "
                               "iteration of the loop"
                             : "object moved from here",
                         DiagnosticIDs::Note)
                << M.Arg->getSourceRange();
        return true;
      },
      [&](cir::CallOp Call, unsigned Argument) {
        return classify(getCallArgument(Generator, {Call, Argument}));
      },
      [&](cir::AllocaOp Alloca) { return Generator.getSourceDecl(Alloca); });
}

} // namespace clang::tidy::cir_check
