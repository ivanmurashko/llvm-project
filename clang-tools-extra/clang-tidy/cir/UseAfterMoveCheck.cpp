//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UseAfterMoveCheck.h"
#include "../ClangTidyCheck.h"
#include "../ClangTidyDiagnosticConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ParentMapContext.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/SourceManager.h"
#include "clang/CIR/CIRGenerator.h"
#include "clang/CIR/Dialect/Analysis/CIRUseAfterMoveAnalysis.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/JSON.h"
#include <optional>

namespace clang::tidy::cir_check {

namespace {

/// Find the full-expression containing E. An initializer shared by several
/// expressions or belonging to a structured binding has no unique owner.
const Expr *getFullExpr(const Expr *E, ASTContext &AST) {
  while (true) {
    DynTypedNodeList Parents = AST.getParents(*E);
    if (Parents.size() == 1)
      if (const auto *Var = Parents[0].get<VarDecl>())
        Parents = AST.getParents(*Var);
    if (Parents.empty() || Parents[0].get<BindingDecl>() ||
        (Parents.size() != 1 && !Parents[0].get<InitListExpr>()))
      return nullptr;
    const auto *Parent = Parents[0].get<Expr>();
    if (!Parent)
      return E;
    E = Parent;
  }
}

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

static bool isMapOrSetInsert(const CallArgument &A,
                             const CXXMethodDecl &Method) {
  if (!A.Param || !A.Arg || !Method.getIdentifier() ||
      (Method.getName() != "emplace" && Method.getName() != "insert"))
    return false;
  const CXXRecordDecl *Class = Method.getParent();
  if (!Class->isInStdNamespace() || !Class->getIdentifier() ||
      !llvm::is_contained(
          {"map", "set", "unordered_map", "unordered_set", "multimap",
           "multiset", "unordered_multimap", "unordered_multiset", "flat_map",
           "flat_set", "flat_multimap", "flat_multiset"},
          Class->getName()))
    return false;
  const auto *Call = dyn_cast<CallExpr>(A.Arg->IgnoreParenImpCasts());
  const FunctionDecl *Callee = Call ? Call->getDirectCallee() : nullptr;
  return Callee && Callee->isInStdNamespace() && Callee->getIdentifier() &&
         Callee->getName() == "move";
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
static bool isMove(const CallArgument &A, bool mapSetInsertMoves) {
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
    return (mapSetInsertMoves && isMapOrSetInsert(A, *Method)) ||
           !mayNotInsert(A, *Method);
  return !A.Callee->isInStdNamespace() || !Name->isStr("forward_as_tuple");
}

static bool reinitializes(const CallArgument &A, const CXXMethodDecl &Method,
                          bool namedRefills) {
  if (Method.getOverloadedOperator() == OO_Equal ||
      Method.hasAttr<ReinitializesAttr>())
    return true;
  const CXXRecordDecl *Record = A.Arg ? getStandardClass(A.Arg) : nullptr;
  if (!Method.getIdentifier())
    return false;
  if (namedRefills && llvm::is_contained({"clear", "assign", "reset"},
                                         Method.getName()))
    return true;
  if (!Record)
    return false;
  if (Method.getName() == "reset")
    return llvm::is_contained(
        {"unique_ptr", "shared_ptr", "weak_ptr", "optional", "any"},
        Record->getName());
  if (Method.getName() == "clear" || Method.getName() == "assign")
    return llvm::is_contained(
        {"basic_string", "vector", "deque", "forward_list", "list", "set",
         "map", "multiset", "multimap", "unordered_set", "unordered_map",
         "unordered_multiset", "unordered_multimap"},
        Record->getName());
  return false;
}

/// What a call does with the object that it receives as `A`. Dereferencing
/// the object reads it, even through a non-const operator. A call that takes
/// the object as const also reads it, but only dereferencing a smart pointer
/// relies on its value, and some calls only read what the standard specifies
/// about an object of a standard type after a move. Any other call can modify
/// the object.
static cir::CallArgumentEffect classify(const CallArgument &A,
                                        bool nonConstMemberUses,
                                        bool mapSetInsertMoves,
                                        bool namedRefills) {
  if (isMove(A, mapSetInsertMoves))
    return cir::CallArgumentEffect::Consume;
  const bool SmartPointer = A.Arg && isStandardSmartPointer(A.Arg);
  if (const auto *Method = dyn_cast_or_null<CXXMethodDecl>(A.Callee);
      A.IsObject && Method) {
    const OverloadedOperatorKind Op = Method->getOverloadedOperator();
    if (Op == OO_Arrow || (Op == OO_Star && Method->getNumParams() == 0))
      return cir::CallArgumentEffect::Read;
    if (Method->isConst() ||
        (nonConstMemberUses && !reinitializes(A, *Method, namedRefills)))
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

/// Whether one loop contains both the move and the use.
static bool shareLoop(cir::CallOp Move, mlir::Operation *Use) {
  for (mlir::Operation *Parent = Move->getParentOp(); Parent;
       Parent = Parent->getParentOp())
    if (mlir::isa<cir::LoopOpInterface>(Parent) && Parent->isAncestor(Use))
      return true;
  return false;
}

static mlir::FileLineColLoc getFileLocation(mlir::Location Loc) {
  if (auto Fused = mlir::dyn_cast<mlir::FusedLoc>(Loc))
    for (mlir::Location Part : Fused.getLocations())
      if (auto File = getFileLocation(Part))
        return File;
  return mlir::dyn_cast<mlir::FileLineColLoc>(Loc);
}

static SourceLocation getSourceLocation(mlir::Location Loc,
                                        const SourceManager &SM) {
  auto File = getFileLocation(Loc);
  if (!File)
    return {};
  auto Entry = SM.getFileManager().getFileRef(File.getFilename().getValue());
  if (!Entry) {
    llvm::consumeError(Entry.takeError());
    return {};
  }
  return SM.translateFileLineCol(&Entry->getFileEntry(), File.getLine(),
                                 File.getColumn());
}

// A get_member carries the field declaration's location. Its first user
// that actually consumes the address carries the location of the expression.
static SourceLocation getMemberUseLocation(mlir::Value Address,
                                           const SourceManager &SM,
                                           const cir::CIRGenerator &Generator) {
  SourceLocation First;
  for (mlir::Operation *User : Address.getUsers()) {
    SourceLocation Loc;
    if (mlir::isa<cir::GetMemberOp, cir::CastOp, cir::BaseClassAddrOp>(User))
      Loc = getMemberUseLocation(User->getResult(0), SM, Generator);
    else if (const Expr *E = Generator.getSourceExpr(User))
      Loc = E->getBeginLoc();
    else
      Loc = getSourceLocation(User->getLoc(), SM);
    if (Loc.isValid() && (First.isInvalid() ||
                         SM.isBeforeInTranslationUnit(Loc, First)))
      First = Loc;
  }
  return First;
}

static void appendLocation(llvm::json::Array &Identity, mlir::Location Loc) {
  if (auto Opaque = mlir::dyn_cast<mlir::OpaqueLoc>(Loc))
    Loc = Opaque.getFallbackLocation();
  if (auto File = getFileLocation(Loc)) {
    Identity.push_back(File.getFilename().getValue());
    Identity.push_back(File.getLine());
    Identity.push_back(File.getColumn());
  } else {
    Identity.push_back(nullptr);
    Identity.push_back(nullptr);
    Identity.push_back(nullptr);
  }
}

static std::string objectTag(const cir::CIRGenerator &Generator,
                             const SourceManager &SM,
                             const cir::UseAfterMoveFinding &Finding,
                             mlir::Operation *Use) {
  auto Func = Use->getParentOfType<cir::FuncOp>();
  cir::AllocaOp Variable = Finding.variable;
  llvm::json::Array Identity;
  appendLocation(Identity, Func.getLoc());
  const Decl *D = Generator.getSourceDecl(Variable);
  const auto Loc = D ? SM.getPresumedLoc(D->getLocation()) : PresumedLoc();
  if (Loc.isValid()) {
    Identity.push_back(Loc.getFilename());
    Identity.push_back(Loc.getLine());
    Identity.push_back(Loc.getColumn());
  } else {
    appendLocation(Identity, Variable.getLoc());
  }
  Identity.push_back(Variable.getName());
  if (Finding.memberIndex)
    Identity.push_back(*Finding.memberIndex);
  else
    Identity.push_back(nullptr);
  return llvm::formatv(" [object {0}]", llvm::json::Value(std::move(Identity)))
      .str();
}

static constexpr llvm::StringLiteral CheckName = "cir-use-after-move";

static void runAnalysis(const cir::CIRGenerator &Generator, ASTContext &AST,
                        ClangTidyContext &Context,
                        cir::UseAfterMoveOptions AnalysisOptions,
                        bool NonConstMemberUses, bool MapSetInsertMoves,
                        StringRef Step = {}, bool NamedRefills = false,
                        bool ReportObjects = false) {
  const SourceManager &SM = AST.getSourceManager();
  const std::string Tag = Step.empty() ? "" : (" [step " + Step + "]").str();
  cir::analyzeUseAfterMove(
      Generator.getModule(),
      [&](const cir::UseAfterMoveFinding &Finding) {
        auto Member = Finding.memberAccess;
        cir::CallOp UseCall = Finding.use.call;
        CallArgument Use;
        const Expr *UseExpr = nullptr;
        SourceRange UseRange;
        SourceLocation UseLoc;
        if (Member) {
          UseLoc = getMemberUseLocation(Member.getResult(), SM, Generator);
        } else {
          Use = getCallArgument(Generator, Finding.use);
          if (!Use.Arg)
            return false;
          // A smart pointer is null after a move: copying or moving it again
          // does not rely on what it pointed to.
          if (Finding.kind != cir::UseAfterMoveKind::Call &&
              ((!Use.Param && !Use.IsObject) || isStandardSmartPointer(Use.Arg)))
            return false;
          UseExpr = getFullExpr(Use.Call, AST);
          if (!UseExpr)
            return false;
          const Expr *UseArg = Use.Arg->IgnoreParenImpCasts();
          UseLoc = UseArg->getExprLoc();
          UseRange = UseArg->getSourceRange();
        }
        if (UseLoc.isInvalid())
          return false;

        struct Move {
          const Expr *Arg;
          bool InEarlierIteration;
        };
        SmallVector<Move, 1> Moves;
        for (const cir::UseAfterMoveEvent &Event : Finding.moves) {
          const CallArgument M = getCallArgument(Generator, Event);
          // A member function with a `&&` qualifier often moves only a part
          // of its object, like a getter that moves a member out of it, so
          // calling a different one is not a second move.
          if (!isMove(M, MapSetInsertMoves) ||
              (M.IsObject && Use.IsObject &&
               Finding.kind == cir::UseAfterMoveKind::Move &&
               M.Callee->getCanonicalDecl() != Use.Callee->getCanonicalDecl())) {
            if (AnalysisOptions.anyPath)
              continue;
            return false;
          }
          const bool SameCall = Event.call == Finding.use.call;
          const Expr *MoveExpr = getFullExpr(M.Call, AST);
          if (!MoveExpr || (MoveExpr == UseExpr && !SameCall) ||
              (Member &&
               SM.isPointWithin(UseLoc, SM.getExpansionLoc(MoveExpr->getBeginLoc()),
                                SM.getExpansionLoc(MoveExpr->getEndLoc())))) {
            if (AnalysisOptions.anyPath)
              continue;
            return false;
          }
          const Expr *MoveArg = M.Arg->IgnoreParenImpCasts();
          // A macro whose body both moves and uses leaves nothing to fix at
          // the place where it is used, unlike code passed to it as arguments.
          if (!Member && !SameCall && SM.isMacroBodyExpansion(M.Call->getExprLoc()) &&
              SM.isMacroBodyExpansion(Use.Call->getExprLoc()) &&
              SM.getExpansionLoc(M.Call->getExprLoc()) ==
                  SM.getExpansionLoc(Use.Call->getExprLoc())) {
            if (AnalysisOptions.anyPath)
              continue;
            return false;
          }
          mlir::Operation *UseOp = Member ? Member.getOperation()
                                         : UseCall.getOperation();
          Moves.push_back(
              {MoveArg, (Event.fromEarlierIteration || SameCall) &&
                            shareLoop(Event.call, UseOp)});
        }
        if (Moves.empty())
          return false;
        llvm::sort(Moves, [&](const Move &A, const Move &B) {
          return SM.isBeforeInTranslationUnit(A.Arg->getExprLoc(),
                                              B.Arg->getExprLoc());
        });
        // The note can be in the main file even if the use is in a system
        // header, and would then let the warning through.
        if (!Context.getOptions().SystemHeaders.value_or(false) &&
            (SM.isInSystemHeader(UseLoc) || SM.isInSystemMacro(UseLoc)))
          return false;

        static constexpr llvm::StringLiteral Messages[] = {
            "copy of a moved-from object", "move from a moved-from object",
            "use of a moved-from object"};
        {
          auto Diagnostic = Context.diag(CheckName, UseLoc, "%0%1");
          std::string Suffix = Tag;
          if (ReportObjects)
            Suffix += objectTag(Generator, SM, Finding,
                                Member ? Member.getOperation()
                                       : UseCall.getOperation());
          Diagnostic << Messages[static_cast<unsigned>(Finding.kind)] << Suffix;
          if (UseRange.isValid())
            Diagnostic << UseRange;
        }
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
        return classify(getCallArgument(Generator, {Call, Argument}),
                        NonConstMemberUses, MapSetInsertMoves, NamedRefills);
      },
      [&](cir::AllocaOp Alloca) { return Generator.getSourceDecl(Alloca); },
      AnalysisOptions);
}

void checkUseAfterMove(const cir::CIRGenerator &Generator, ASTContext &AST,
                       ClangTidyContext &Context) {
  ClangTidyCheck::OptionsView Options(CheckName,
                                      Context.getOptions().CheckOptions,
                                      &Context);
  // Replay the two original policies to count objects on identical inputs.
  // The other two runs apply both refinements.
  if (Options.get("ExperimentRefinements", false)) {
    for (bool Refined : {false, true})
      for (bool AnyPath : {true, false}) {
        cir::UseAfterMoveOptions AnalysisOptions;
        AnalysisOptions.followSwitch = true;
        AnalysisOptions.anyPath = AnyPath;
        AnalysisOptions.memberUses = true;
        AnalysisOptions.wholeObjectMemberUses = Refined;
        const StringRef Step = Refined ? (AnyPath ? "refined-any" : "refined-every")
                                       : (AnyPath ? "original-any" : "original-every");
        runAnalysis(Generator, AST, Context, AnalysisOptions, true, true, Step,
                    Refined, /*ReportObjects=*/true);
      }
    return;
  }

  if (!Options.get("ExperimentMatrix", false)) {
    cir::UseAfterMoveOptions AnalysisOptions;
    AnalysisOptions.followSwitch = Options.get("FollowSwitch", false);
    AnalysisOptions.anyPath = Options.get("AnyPath", false);
    AnalysisOptions.memberUses = Options.get("MemberUses", false);
    AnalysisOptions.wholeObjectMemberUses =
        Options.get("WholeObjectMemberUses", false);
    runAnalysis(Generator, AST, Context, AnalysisOptions,
                Options.get("NonConstMemberUses", false),
                Options.get("MapSetInsertMoves", false), {},
                Options.get("NamedRefills", false));
    return;
  }

  constexpr struct {
    StringRef Name;
    unsigned Mask;
  } Steps[] = {{"0", 0}, {"1", 1}, {"1+2", 3}, {"1+2+3", 7},
               {"1+2+3+4", 15}, {"1+2+3+4+5", 31}, {"1+3+4+5", 29}};
  llvm::DenseSet<mlir::Operation *> EmbeddedCases;
  auto ReportEmbeddedCase = [&](cir::FuncOp Func) {
    if (!EmbeddedCases.insert(Func).second)
      return;
    if (auto File = getFileLocation(Func.getLoc()))
      llvm::errs() << "CIR experiment embedded-case fallback: "
                   << File.getFilename().getValue() << ':' << File.getLine()
                   << ':' << File.getColumn() << '\n';
  };
  for (auto [Name, Mask] : Steps) {
    cir::UseAfterMoveOptions AnalysisOptions;
    AnalysisOptions.followSwitch = Mask & 1;
    AnalysisOptions.anyPath = Mask & 2;
    AnalysisOptions.memberUses = Mask & 4;
    AnalysisOptions.reportEmbeddedCase = ReportEmbeddedCase;
    runAnalysis(Generator, AST, Context, AnalysisOptions, Mask & 8, Mask & 16,
                Name);
  }
}

} // namespace clang::tidy::cir_check
