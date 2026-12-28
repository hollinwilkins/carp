// carp-plugin: the device pass of carpcc (docs/planning/milestone2.md, 4.1;
// docs/research/r10-single-source.md). Built on koicc's architecture: carp.h
// turns carp's keywords into annotate() attributes under __CARP_DEVICE__,
// this plugin reads them, checks the device rules, and writes
//   dev=FILE   the source with host-only definitions blanked (line numbers
//              kept), then the tiles' stage table and main();
//   host=FILE  BlackParrot's stage table, a file that #includes the source;
//   callgraph=FILE  "stage NAME", "call CALLER CALLEE" and "deep CALLER FN"
//              (FN run by carp_deep_call) lines for device
//              code, which carpcc combines with GCC's -fstack-usage.
//
//   clang --target=riscv32-unknown-elf -D__CARP_DEVICE__ -fsyntax-only \
//     -fplugin=carp-plugin.so -Xclang -plugin -Xclang carp \
//     -Xclang -plugin-arg-carp -Xclang dev=foo.carp.dev.c \
//     -Xclang -plugin-arg-carp -Xclang host=foo.carp.host.c foo.c
//
// Without dev=/host= it only checks (useful with -Xclang -verify).
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/Attr.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendPluginRegistry.h"
#include "clang/Lex/Lexer.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace clang;

namespace {

bool hasAnnotation(const Decl *D, StringRef Name) {
  for (const Decl *R : D->redecls())
    for (auto *A : R->specific_attrs<AnnotateAttr>())
      if (A->getAnnotation() == Name) return true;
  return false;
}

// What one function body refers to.
struct Uses {
  std::vector<std::pair<const FunctionDecl *, SourceLocation>> calls;   // direct references
  std::vector<std::pair<const FunctionDecl *, SourceLocation>> deep;    // run by carp_deep_call
  std::vector<std::pair<const VarDecl *, SourceLocation>> globals;      // file-scope variables
  std::vector<SourceLocation> indirect;                                 // calls through pointers
  std::vector<std::pair<QualType, SourceLocation>> slow;                // double / 64-bit arithmetic
};

struct BodyVisitor : RecursiveASTVisitor<BodyVisitor> {
  Uses &U;
  ASTContext &Ctx;
  std::set<const DeclRefExpr *> deepRefs;   // carp_deep_call's fn arguments
  BodyVisitor(Uses &U, ASTContext &Ctx) : U(U), Ctx(Ctx) {}
  bool VisitDeclRefExpr(DeclRefExpr *E) {
    if (auto *F = dyn_cast<FunctionDecl>(E->getDecl()))
      (deepRefs.count(E) ? U.deep : U.calls).push_back({F->getCanonicalDecl(), E->getLocation()});
    else if (auto *V = dyn_cast<VarDecl>(E->getDecl()))
      if (V->hasGlobalStorage() && !V->isStaticLocal())
        U.globals.push_back({V->getCanonicalDecl(), E->getLocation()});
    return true;
  }
  bool VisitCallExpr(CallExpr *C) {
    if (!C->getDirectCallee()) U.indirect.push_back(C->getBeginLoc());
    // carp_deep_call(fn, ...): fn runs on another stack (a DRAM one on the
    // tiles), so the stack check counts it apart from its caller
    else if (C->getDirectCallee()->getName() == "carp_deep_call" && C->getNumArgs() > 0)
      if (auto *R = dyn_cast<DeclRefExpr>(C->getArg(0)->IgnoreParenCasts())) deepRefs.insert(R);
    return true;
  }
  bool VisitBinaryOperator(BinaryOperator *B) {
    QualType T = B->getType();
    if ((B->isMultiplicativeOp() || B->isAdditiveOp()) && !T->isDependentType())
      if (T->isSpecificBuiltinType(BuiltinType::Double) ||
          (T->isIntegerType() && Ctx.getTypeSize(T) == 64))
        U.slow.push_back({T, B->getOperatorLoc()});
    return true;
  }
};

class Consumer : public ASTConsumer {
  std::string DevOut, HostOut, GraphOut;
  DiagnosticsEngine &D;
  unsigned ERecursion, EIndirect, EHostCall, EGlobal, ESignature, ELayout, WSlow, NCycle, NField;

public:
  Consumer(CompilerInstance &CI, std::string Dev, std::string Host, std::string Graph)
      : DevOut(std::move(Dev)), HostOut(std::move(Host)), GraphOut(std::move(Graph)), D(CI.getDiagnostics()) {
    ERecursion = D.getCustomDiagID(DiagnosticsEngine::Error,
        "carp: device code may not be recursive: '%0' can reach itself (tile stacks share 4 KB)");
    EIndirect = D.getCustomDiagID(DiagnosticsEngine::Error,
        "carp: device code may not call through a function pointer");
    EHostCall = D.getCustomDiagID(DiagnosticsEngine::Error,
        "carp: device code calls '%0', which is host-only (__host__)");
    EGlobal = D.getCustomDiagID(DiagnosticsEngine::Error,
        "carp: device code uses the mutable global '%0'; tiles each have their own copy, so mark it "
        "__device__ if that is intended, or make it const");
    ESignature = D.getCustomDiagID(DiagnosticsEngine::Error,
        "carp: a __stage__ function must be 'void %0(State *state, carp_io *io)' (a blocking stage) "
        "or 'carp_status %0(State *state, carp_io *io)' (a step function)");
    ELayout = D.getCustomDiagID(DiagnosticsEngine::Error,
        "carp: State type %0 of stage '%1' differs between BlackParrot (RV64) and the tiles (RV32): "
        "%2");
    WSlow = D.getCustomDiagID(DiagnosticsEngine::Warning,
        "carp: %0 arithmetic in device code is done in software on the tiles (RV32IMAF)");
    NCycle = D.getCustomDiagID(DiagnosticsEngine::Note, "carp: '%0' is called here");
    NField = D.getCustomDiagID(DiagnosticsEngine::Note, "carp: field declared here");
  }

  void HandleTranslationUnit(ASTContext &Ctx) override {
    SourceManager &SM = Ctx.getSourceManager();
    // Every function definition and its uses; the stages in source order.
    std::map<const FunctionDecl *, Uses> uses;
    std::map<const FunctionDecl *, const FunctionDecl *> defOf;   // canonical -> definition
    std::vector<const FunctionDecl *> stages;
    std::vector<const VarDecl *> mainVars;
    std::vector<const FunctionDecl *> mainDefs;
    for (Decl *TD : Ctx.getTranslationUnitDecl()->decls()) {
      if (auto *F = dyn_cast<FunctionDecl>(TD)) {
        if (!F->doesThisDeclarationHaveABody()) continue;
        Uses &U = uses[F->getCanonicalDecl()];
        BodyVisitor(U, Ctx).TraverseStmt(F->getBody());
        defOf[F->getCanonicalDecl()] = F;
        bool inMain = SM.isInMainFile(SM.getExpansionLoc(F->getBeginLoc()));
        if (inMain) mainDefs.push_back(F);
        if (hasAnnotation(F, "carp_stage")) stages.push_back(F);
      } else if (auto *V = dyn_cast<VarDecl>(TD)) {
        if (SM.isInMainFile(SM.getExpansionLoc(V->getBeginLoc()))) mainVars.push_back(V);
      }
    }

    // Device code: everything reachable from a stage.
    llvm::SetVector<const FunctionDecl *> device;
    for (auto *S : stages) device.insert(S->getCanonicalDecl());
    for (size_t i = 0; i < device.size(); ++i) {
      auto It = uses.find(device[i]);
      if (It == uses.end()) continue;
      for (auto &[F, L] : It->second.calls) device.insert(F);
      for (auto &[F, L] : It->second.deep) device.insert(F);
    }

    checkStages(Ctx, stages);
    checkDevice(Ctx, device, uses, defOf);
    if (D.hasErrorOccurred()) return;
    if (!DevOut.empty()) writeDev(Ctx, device, uses, mainDefs, mainVars, stages);
    if (!HostOut.empty()) writeHost(Ctx, stages);
    if (!GraphOut.empty()) {
      std::error_code EC;
      llvm::raw_fd_ostream OS(GraphOut, EC);
      for (auto *S : stages) {
        OS << "stage " << S->getName() << "\n";
        if (S->getReturnType()->isVoidType()) OS << "coro " << S->getName() << "\n";   // a blocking stage
      }
      for (auto *F : device) {
        auto It = uses.find(F);
        if (It == uses.end()) continue;
        std::set<std::string> seen;
        for (auto &[C, L] : It->second.calls)
          if (seen.insert(C->getName().str()).second) OS << "call " << F->getName() << " " << C->getName() << "\n";
        for (auto &[C, L] : It->second.deep) OS << "deep " << F->getName() << " " << C->getName() << "\n";
      }
    }
  }

private:
  void checkStages(ASTContext &Ctx, const std::vector<const FunctionDecl *> &stages) {
    for (auto *S : stages) {
      bool ok = S->getNumParams() == 2 && S->getParamDecl(0)->getType()->isPointerType() &&
                S->getParamDecl(1)->getType()->isPointerType();
      if (ok) {
        QualType IoT = S->getParamDecl(1)->getType()->getPointeeType().getUnqualifiedType();
        ok = IoT.getAsString().find("carp_io") != std::string::npos;
        std::string R = S->getReturnType().getAsString();
        ok = ok && (S->getReturnType()->isVoidType() || R.find("carp_status") != std::string::npos);
      }
      if (!ok) {
        D.Report(S->getLocation(), ESignature) << S->getName();
        continue;
      }
      QualType ST = S->getParamDecl(0)->getType()->getPointeeType();
      if (ST->isVoidType()) continue;
      std::string Why;
      SourceLocation FieldLoc;
      if (!portable(Ctx, ST, Why, FieldLoc)) {
        D.Report(S->getParamDecl(0)->getLocation(), ELayout) << ST.getUnqualifiedType() << S->getName() << Why;
        if (FieldLoc.isValid()) D.Report(FieldLoc, NField);
      }
    }
  }

  // Same size and alignment in LP64 and ILP32F.
  bool portable(ASTContext &Ctx, QualType T, std::string &Why, SourceLocation &Loc) {
    // Typedefs whose width follows the pointer size: on RV32 size_t is
    // unsigned int, so the canonical type alone doesn't show it.
    for (QualType U = T; const TypedefType *TT = U->getAs<TypedefType>();
         U = TT->getDecl()->getUnderlyingType()) {
      StringRef N = TT->getDecl()->getName();
      if (N == "size_t" || N == "ssize_t" || N == "ptrdiff_t" || N == "intptr_t" || N == "uintptr_t") {
        Why = ("it holds a " + N + ", whose size differs (use int32_t or int64_t)").str();
        return false;
      }
    }
    T = T.getCanonicalType();
    if (T->isPointerType() || T->isBlockPointerType()) { Why = "it holds a pointer (use carp_dptr)"; return false; }
    if (auto *A = Ctx.getAsArrayType(T)) return portable(Ctx, A->getElementType(), Why, Loc);
    if (auto *B = T->getAs<BuiltinType>()) {
      switch (B->getKind()) {
      case BuiltinType::Long: case BuiltinType::ULong:
        Why = "it holds a long or size_t (use int32_t or int64_t)"; return false;
      case BuiltinType::LongDouble: Why = "it holds a long double"; return false;
      default: return true;
      }
    }
    if (T->isEnumeralType()) return true;
    if (auto *RT = T->getAs<RecordType>()) {
      for (const FieldDecl *F : RT->getDecl()->fields()) {
        if (F->isBitField()) { Why = "it has a bit-field"; Loc = F->getLocation(); return false; }
        if (!portable(Ctx, F->getType(), Why, Loc)) { if (Loc.isInvalid()) Loc = F->getLocation(); return false; }
      }
      return true;
    }
    Why = "unsupported field type";
    return false;
  }

  void checkDevice(ASTContext &Ctx, const llvm::SetVector<const FunctionDecl *> &device,
                   std::map<const FunctionDecl *, Uses> &uses,
                   std::map<const FunctionDecl *, const FunctionDecl *> &defOf) {
    SourceManager &SM = Ctx.getSourceManager();
    for (auto *F : device) {
      auto It = uses.find(F);
      if (It == uses.end()) continue;
      const FunctionDecl *Def = defOf[F];
      // Checks apply to the user's code; carp's own headers are trusted.
      bool user = Def && SM.isInMainFile(SM.getExpansionLoc(Def->getBeginLoc()));
      if (!user) continue;
      Uses &U = It->second;
      for (auto L : U.indirect) D.Report(L, EIndirect);
      for (auto &[C, L] : U.calls)
        if (hasAnnotation(C, "carp_host")) D.Report(L, EHostCall) << C->getName();
      for (auto &[V, L] : U.globals)
        if (!V->getType().isConstQualified() && !hasAnnotation(V, "carp_device") &&
            SM.isInMainFile(SM.getExpansionLoc(V->getLocation())))
          D.Report(L, EGlobal) << V->getName();
      for (auto &[T, L] : U.slow)
        D.Report(L, WSlow) << (T->isSpecificBuiltinType(BuiltinType::Double) ? "double" : "64-bit integer");
    }
    // Recursion: a cycle through device functions (DFS with colors).
    std::map<const FunctionDecl *, int> color;
    std::vector<const FunctionDecl *> stack;
    std::function<bool(const FunctionDecl *)> dfs = [&](const FunctionDecl *F) -> bool {
      color[F] = 1;
      stack.push_back(F);
      auto It = uses.find(F);
      if (It != uses.end())
        for (auto &[C, L] : It->second.calls) {
          if (!device.count(C)) continue;
          if (color[C] == 1) {
            D.Report(L, ERecursion) << C->getName();
            return true;
          }
          if (color[C] == 0 && dfs(C)) return true;
        }
      stack.pop_back();
      color[F] = 2;
      return false;
    };
    for (auto *F : device)
      if (color[F] == 0 && dfs(F)) break;
  }

  // [begin, end) file offsets of a declaration in the main file, through its
  // terminating ';' for variables.
  bool range(ASTContext &Ctx, const Decl *Dl, unsigned &B, unsigned &E, bool semi) {
    SourceManager &SM = Ctx.getSourceManager();
    SourceLocation Bl = SM.getExpansionLoc(Dl->getBeginLoc());
    SourceLocation El = SM.getExpansionRange(Dl->getEndLoc()).getEnd();
    El = Lexer::getLocForEndOfToken(El, 0, SM, Ctx.getLangOpts());
    if (!SM.isInMainFile(Bl) || !SM.isInMainFile(El)) return false;
    B = SM.getFileOffset(Bl);
    E = SM.getFileOffset(El);
    if (semi) {
      StringRef Buf = SM.getBufferData(SM.getMainFileID());
      size_t P = Buf.find(';', E);
      if (P == StringRef::npos) return false;
      E = P + 1;
    }
    return true;
  }

  void writeDev(ASTContext &Ctx, const llvm::SetVector<const FunctionDecl *> &device,
                std::map<const FunctionDecl *, Uses> &uses, const std::vector<const FunctionDecl *> &mainDefs,
                const std::vector<const VarDecl *> &mainVars, const std::vector<const FunctionDecl *> &stages) {
    SourceManager &SM = Ctx.getSourceManager();
    std::string Text = SM.getBufferData(SM.getMainFileID()).str();
    auto blank = [&](unsigned B, unsigned E) {
      for (unsigned i = B; i < E && i < Text.size(); ++i)
        if (Text[i] != '\n') Text[i] = ' ';
    };
    // Host-only function definitions.
    for (auto *F : mainDefs) {
      if (device.count(F->getCanonicalDecl())) continue;
      unsigned B, E;
      if (range(Ctx, F, B, E, false)) blank(B, E);
    }
    // Globals no device function uses. Declarations that share a statement
    // (int a, b;) are blanked only if all of them are unused.
    std::set<const VarDecl *> used;
    for (auto *F : device) {
      auto It = uses.find(F);
      if (It != uses.end())
        for (auto &[V, L] : It->second.globals) used.insert(V);
    }
    std::map<unsigned, std::pair<unsigned, bool>> stmts;   // begin -> (end, any used)
    for (auto *V : mainVars) {
      unsigned B, E;
      if (!range(Ctx, V, B, E, true)) continue;
      auto &S = stmts[B];
      S.first = std::max(S.first, E);
      S.second = S.second || used.count(V->getCanonicalDecl());
    }
    for (auto &[B, S] : stmts)
      if (!S.second) blank(B, S.first);

    std::string MainName = SM.getFileEntryRefForID(SM.getMainFileID())->getName().str();
    SmallString<256> Abs(MainName);
    llvm::sys::fs::make_absolute(Abs);
    std::error_code EC;
    llvm::raw_fd_ostream OS(DevOut, EC);
    if (EC) { llvm::errs() << "carp-plugin: " << DevOut << ": " << EC.message() << "\n"; return; }
    OS << "#line 1 \"" << Abs << "\"\n" << Text;
    if (!Text.empty() && Text.back() != '\n') OS << "\n";
    OS << "\n/* carp-plugin: the stage table and the tiles' main() */\n";
    OS << "carp_step_fn const carp__kinds[] = {";
    for (auto *S : stages) OS << " (carp_step_fn)" << S->getName() << ",";
    if (stages.empty()) OS << " 0";
    OS << " };\nconst int carp__n_kinds = " << stages.size() << ";\n";
    // Under cuda-lite (carpcc --hb) the runtime owns main; carp_cuda.c's
    // carp_kernel reads the table instead.
    OS << "#ifndef CARP_NO_MAIN\n"
          "int main(void) { return carp_device_main(carp__kinds, carp__n_kinds); }\n"
          "#endif\n";
  }

  void writeHost(ASTContext &Ctx, const std::vector<const FunctionDecl *> &stages) {
    SourceManager &SM = Ctx.getSourceManager();
    std::string MainName = SM.getFileEntryRefForID(SM.getMainFileID())->getName().str();
    SmallString<256> Abs(MainName);
    llvm::sys::fs::make_absolute(Abs);
    std::error_code EC;
    llvm::raw_fd_ostream OS(HostOut, EC);
    if (EC) { llvm::errs() << "carp-plugin: " << HostOut << ": " << EC.message() << "\n"; return; }
    PrintingPolicy PP(Ctx.getLangOpts());
    OS << "/* carp-plugin: BlackParrot's stage table for " << Abs << " */\n";
    OS << "#include \"" << Abs << "\"\n";
    OS << "const carp_kind_info carp__host_kinds[] = {\n";
    for (auto *S : stages) {
      QualType ST = S->getParamDecl(0)->getType()->getPointeeType();
      std::string Size = ST->isVoidType() ? "0xffffffffu" : "sizeof(" + ST.getUnqualifiedType().getAsString(PP) + ")";
      const char *Coro = S->getReturnType()->isVoidType() ? "1" : "0";   // a blocking stage
      OS << "    { (carp_any_fn)" << S->getName() << ", \"" << S->getName() << "\", " << Size << ", " << Coro << " },\n";
    }
    if (stages.empty()) OS << "    { 0, 0, 0, 0 },\n";
    OS << "};\nconst int carp__n_kinds = " << stages.size() << ";\n";
  }
};

class Action : public PluginASTAction {
  std::string Dev, Host, Graph;

protected:
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI, StringRef) override {
    return std::make_unique<Consumer>(CI, Dev, Host, Graph);
  }
  bool ParseArgs(const CompilerInstance &, const std::vector<std::string> &Args) override {
    for (auto &A : Args) {
      StringRef S(A);
      if (S.consume_front("dev=")) Dev = S.str();
      else if (S.consume_front("host=")) Host = S.str();
      else if (S.consume_front("callgraph=")) Graph = S.str();
    }
    return true;
  }
  ActionType getActionType() override { return ReplaceAction; }
};

FrontendPluginRegistry::Add<Action> P("carp", "carp device pass");
} // namespace
