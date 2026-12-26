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

} // namespace

void checkUseAfterMove(const cir::CIRGenerator &Generator, ASTContext &AST,
                       ClangTidyContext &Context) {
  static constexpr llvm::StringLiteral CheckName = "cir-use-after-move";
  const SourceManager &SM = AST.getSourceManager();
  cir::FuncOp CurrentFunction;
  std::optional<StatementOrder> Order;

  cir::analyzeUseAfterMove(
      Generator.getModule(), [&](const cir::UseAfterMoveFinding &Finding) {
        const auto *Move = dyn_cast_or_null<CXXConstructExpr>(
            Generator.getSourceExpr(Finding.move));
        const auto *Copy = dyn_cast_or_null<CXXConstructExpr>(
            Generator.getSourceExpr(Finding.use));
        if (!Move || !Copy || !Move->getConstructor()->isMoveConstructor() ||
            !Copy->getConstructor()->isCopyConstructor() ||
            Move->getNumArgs() != 1 || Copy->getNumArgs() != 1)
          return false;

        // The findings in a function are reported one after the other. Only
        // number the statements of the functions that have one.
        auto Function = Finding.use->getParentOfType<cir::FuncOp>();
        if (Function != CurrentFunction) {
          CurrentFunction = Function;
          Order.reset();
          if (const auto *FD = dyn_cast_or_null<FunctionDecl>(
                  Generator.getDeclForMangledName(Function.getSymName())))
            Order.emplace(*FD);
        }
        // The analysis knows the order in which CIRGen emitted the calls.
        // Only report them if C++ sequences them in that order.
        const unsigned MoveNumber = Order ? Order->lookup(Move) : 0;
        if (!MoveNumber || MoveNumber >= Order->lookup(Copy))
          return false;

        const Expr *MoveArg = Move->getArg(0)->IgnoreParenImpCasts();
        const Expr *CopyArg = Copy->getArg(0)->IgnoreParenImpCasts();
        const SourceLocation MoveLoc = MoveArg->getExprLoc();
        const SourceLocation CopyLoc = CopyArg->getExprLoc();
        if (CopyLoc.isInvalid())
          return false;
        // A macro whose body both moves and copies leaves nothing to fix at
        // the place where it is used, unlike code passed to it as arguments.
        if (SM.isMacroBodyExpansion(Move->getExprLoc()) &&
            SM.isMacroBodyExpansion(Copy->getExprLoc()) &&
            SM.getExpansionLoc(Move->getExprLoc()) ==
                SM.getExpansionLoc(Copy->getExprLoc()))
          return false;
        // The note can be in the main file even if the copy is in a system
        // header, and would then let the warning through.
        if (!Context.getOptions().SystemHeaders.value_or(false) &&
            (SM.isInSystemHeader(CopyLoc) || SM.isInSystemMacro(CopyLoc)))
          return false;

        Context.diag(CheckName, CopyLoc, "copy of a moved-from object")
            << CopyArg->getSourceRange();
        if (MoveLoc.isValid())
          Context.diag(CheckName, MoveLoc, "object moved from here",
                       DiagnosticIDs::Note)
              << MoveArg->getSourceRange();
        return true;
      });
}

} // namespace clang::tidy::cir_check
