//===--- FunctionBodyReferences.cpp - Dump per-body name references -------===//
//
// This source file is part of the Swift.org open source project
//
// Copyright (c) 2026 Apple Inc. and the Swift project authors
// Licensed under Apache License v2.0 with Runtime Library Exception
//
// See https://swift.org/LICENSE.txt for license information
// See https://swift.org/CONTRIBUTORS.txt for the list of Swift project authors
//
//===----------------------------------------------------------------------===//
//
// Implements -dump-function-body-references: for each function body that was
// type-checked, writes the name references the request evaluator recorded
// while type-checking it, including those of the requests it evaluated or
// replayed (signatures of the declarations it used, and so on).
//
// This is an experiment towards fine-grained caching: the references of a
// body, fingerprinted with the declarations they can resolve to, form part of
// a cache key for the results of type-checking and compiling the body.
//
// Type checking doesn't record everything a body's code depends on: SILGen
// also depends on the layout of the types the body handles (the convention
// `self` is passed with, the stored properties an initializer initializes,
// whether a class is final). So when SIL is generated, the nominal types that
// each body's SIL uses, of this module and of imported modules that aren't
// resilient, are written as `layout` references too.
//
//===----------------------------------------------------------------------===//

#include "FunctionBodyReferences.h"
#include "swift/AST/ASTContext.h"
#include "swift/AST/ASTMangler.h"
#include "swift/AST/ASTWalker.h"
#include "swift/AST/ActorIsolation.h"
#include "swift/AST/Decl.h"
#include "swift/AST/DiagnosticsCommon.h"
#include "swift/AST/SourceFile.h"
#include "swift/AST/StorageImpl.h"
#include "swift/AST/TypeCheckRequests.h"
#include "swift/Basic/Range.h"
#include "swift/Basic/SourceManager.h"
#include "swift/Frontend/Frontend.h"
#include "swift/Parse/Lexer.h"
#include "swift/SIL/SILDeclRef.h"
#include "swift/SIL/SILFunction.h"
#include "swift/SIL/SILModule.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"
#include <mutex>

using namespace swift;

namespace {

using Reference = evaluator::DependencyCollector::Reference;

/// The nominal types of the main module that each function's SIL uses, by
/// the function whose body the SIL is from.
using LayoutReferences =
    llvm::DenseMap<const AbstractFunctionDecl *,
                   llvm::SetVector<const NominalTypeDecl *>>;

/// The layout references collected after SILGen, per ASTContext until they
/// are written: several compiler instances can run in one process.
struct PendingLayoutReferences {
  std::mutex mutex;
  llvm::DenseMap<const ASTContext *, LayoutReferences> byContext;

  static PendingLayoutReferences &get() {
    static PendingLayoutReferences pending;
    return pending;
  }

  void add(const ASTContext &ctx, LayoutReferences &&references) {
    std::lock_guard<std::mutex> lock(mutex);
    auto &existing = byContext[&ctx];
    for (auto &entry : references)
      existing[entry.first].insert(entry.second.begin(), entry.second.end());
  }

  LayoutReferences take(const ASTContext &ctx) {
    std::lock_guard<std::mutex> lock(mutex);
    auto found = byContext.find(&ctx);
    if (found == byContext.end())
      return LayoutReferences();
    LayoutReferences references = std::move(found->second);
    byContext.erase(found);
    return references;
  }
};

/// The source positions a body's code contains, unlike its debug info, which
/// can be generated separately:
/// - magic identifier literals (`#line`, `#file`, ...), written in the body or
///   as caller-side default arguments of its calls (as in `precondition`);
/// - the file, line, and column SILGen passes to the runtime for traps: force
///   unwraps (also implicit, of implicitly unwrapped optionals), `try!`,
///   editor placeholders, and the executor checks of actor-isolated code
///   (assumed for every isolated function and closure).
class PositionFinder : public ASTWalker {
public:
  llvm::SmallSetVector<StringRef, 4> kinds;

  void addTrapLocation() {
    kinds.insert("#file");
    kinds.insert("#line");
    kinds.insert("#column");
  }

  MacroWalking getMacroWalkingBehavior() const override {
    return MacroWalking::Expansion;
  }

  PreWalkResult<Expr *> walkToExprPre(Expr *E) override {
    if (auto *magic = dyn_cast<MagicIdentifierLiteralExpr>(E))
      kinds.insert(MagicIdentifierLiteralExpr::getKindString(magic->getKind()));
    if (auto *defaultArg = dyn_cast<DefaultArgumentExpr>(E))
      if (defaultArg->isCallerSide())
        if (auto *expr = defaultArg->getCallerSideDefaultExpr())
          expr->walk(*this);
    if (isa<ForceValueExpr>(E) || isa<ForceTryExpr>(E) ||
        isa<EditorPlaceholderExpr>(E))
      addTrapLocation();
    if (auto *closure = dyn_cast<AbstractClosureExpr>(E))
      if (closure->getActorIsolation().isActorIsolated())
        addTrapLocation();
    return Action::Continue(E);
  }
};

/// The function declaration whose body \p DC is in: the outermost function
/// that isn't local.
const AbstractFunctionDecl *owningFunction(const DeclContext *DC) {
  const AbstractFunctionDecl *owner = nullptr;
  for (; DC; DC = DC->getParent()) {
    if (auto *AFD = dyn_cast<AbstractFunctionDecl>(DC)) {
      owner = AFD;
      if (!AFD->getDeclContext()->isLocalContext())
        break;
    }
  }
  return owner;
}

class FunctionBodyReferenceDumper {
  ASTContext &Ctx;
  SourceManager &SM;
  llvm::json::OStream &J;
  Mangle::ASTMangler Mangler;
  const LayoutReferences &Layout;

public:
  FunctionBodyReferenceDumper(ASTContext &ctx, llvm::json::OStream &j,
                              const LayoutReferences &layout)
      : Ctx(ctx), SM(ctx.SourceMgr), J(j), Mangler(ctx), Layout(layout) {}

  /// Writes the units of \p SF, the functions and accessors that were
  /// written in its buffer.
  void dumpFile(SourceFile &SF) {
    for (auto *D : SF.getTopLevelDecls())
      visit(D, SF.getBufferID());
  }

private:
  void visit(Decl *D, unsigned bufferID) {
    if (D->isImplicit() || !isInBuffer(D->getStartLoc(), bufferID))
      return;

    if (auto *storage = dyn_cast<AbstractStorageDecl>(D)) {
      for (auto *accessor : storage->getAllAccessors())
        if (!accessor->isImplicit() &&
            isInBuffer(accessor->getStartLoc(), bufferID))
          dumpFunction(accessor, bufferID);
    } else if (auto *AFD = dyn_cast<AbstractFunctionDecl>(D)) {
      dumpFunction(AFD, bufferID);
    }

    if (auto *IDC = dyn_cast<IterableDeclContext>(D))
      for (auto *member : IDC->getParsedMembers())
        visit(member, bufferID);
  }

  bool isInBuffer(SourceLoc loc, unsigned bufferID) {
    return loc.isValid() && SM.findBufferContainingLoc(loc) == bufferID;
  }

  /// The name of \p nominal, qualified by its enclosing types.
  static std::string qualifiedName(const NominalTypeDecl *nominal) {
    std::string name = nominal->getName().str().str();
    for (auto *DC = nominal->getDeclContext(); DC; DC = DC->getParent()) {
      auto *parent = DC->getSelfNominalTypeDecl();
      if (!parent || DC->isLocalContext())
        break;
      name = parent->getName().str().str() + "." + name;
    }
    return name;
  }

  /// Writes where \p loc is, as a buffer identifier and an offset.
  void writeLocation(SourceLoc loc) {
    if (loc.isInvalid())
      return;
    unsigned bufferID = SM.findBufferContainingLoc(loc);
    J.attribute("file", SM.getIdentifierForBuffer(bufferID));
    J.attribute("offset", SM.getLocOffsetInBuffer(loc, bufferID));
  }

  void writeSubject(const DeclContext *DC) {
    J.attributeObject("subject", [&] {
      auto *nominal = DC->getSelfNominalTypeDecl();
      if (!nominal) {
        J.attribute("unknown", true);
        return;
      }
      J.attribute("module", nominal->getParentModule()->getName().str());
      J.attribute("type", qualifiedName(nominal));
      if (nominal->getDeclContext()->isLocalContext())
        J.attribute("local", true);
      if (nominal->getDeclContext()->getParentSourceFile())
        writeLocation(nominal->getLoc());
      if (auto *ext = dyn_cast<ExtensionDecl>(DC)) {
        J.attributeObject("extension", [&] { writeLocation(ext->getLoc()); });
      }
    });
  }

  /// A key ordering references by everything that is written for them.
  std::string sortKey(const Reference &ref) {
    std::string key;
    llvm::raw_string_ostream os(key);
    os << unsigned(ref.kind) << '\0' << ref.name.userFacingName() << '\0';
    if (ref.subject) {
      if (auto *nominal = ref.subject->getSelfNominalTypeDecl())
        os << nominal->getParentModule()->getName() << '\0'
           << qualifiedName(nominal) << '\0';
      if (auto *ext = dyn_cast<ExtensionDecl>(ref.subject)) {
        SourceLoc loc = ext->getLoc();
        if (loc.isValid()) {
          unsigned bufferID = SM.findBufferContainingLoc(loc);
          os << SM.getIdentifierForBuffer(bufferID) << '\0'
             << SM.getLocOffsetInBuffer(loc, bufferID);
        }
      }
    }
    return key;
  }

  void writeReference(const Reference &ref) {
    using Kind = Reference::Kind;
    StringRef kind;
    switch (ref.kind) {
    case Kind::Empty:
    case Kind::Tombstone:
      return;
    case Kind::UsedMember:
      kind = "usedMember";
      break;
    case Kind::PotentialMember:
      kind = "potentialMember";
      break;
    case Kind::TopLevel:
      kind = "topLevel";
      break;
    case Kind::Dynamic:
      kind = "dynamic";
      break;
    }
    J.object([&] {
      J.attribute("kind", kind);
      if (!ref.name.empty())
        J.attribute("name", ref.name.userFacingName());
      if (ref.subject)
        writeSubject(ref.subject);
    });
  }

  /// The SIL entry points of \p AFD, which own the SIL functions of its body
  /// and of the closures in it.
  static SmallVector<SILDeclRef, 2> entryPoints(AbstractFunctionDecl *AFD) {
    using Kind = SILDeclRef::Kind;
    if (isa<ConstructorDecl>(AFD))
      return {SILDeclRef(AFD, Kind::Allocator),
              SILDeclRef(AFD, Kind::Initializer)};
    if (isa<DestructorDecl>(AFD))
      return {SILDeclRef(AFD, Kind::Deallocator),
              SILDeclRef(AFD, Kind::Destroyer)};
    return {SILDeclRef(AFD, Kind::Func)};
  }

  void dumpFunction(AbstractFunctionDecl *AFD, unsigned bufferID) {
    if (!AFD->isBodyTypeChecked())
      return;

    std::string name;
    {
      llvm::raw_string_ostream os(name);
      if (auto *accessor = dyn_cast<AccessorDecl>(AFD)) {
        accessor->getStorage()->getName().print(os);
        os << "." << getAccessorLabel(accessor->getAccessorKind());
      } else {
        AFD->getName().print(os);
      }
    }

    auto range = Lexer::getCharSourceRangeFromSourceRange(
        SM, AFD->getSourceRangeIncludingAttrs());

    J.object([&] {
      J.attribute("name", name);
      J.attribute("kind", Decl::getKindName(AFD->getKind()));
      if (auto *nominal = AFD->getDeclContext()->getSelfNominalTypeDecl())
        J.attribute("context", qualifiedName(nominal));
      J.attribute("file", SM.getIdentifierForBuffer(bufferID));
      J.attributeArray("range", [&] {
        J.value(SM.getLocOffsetInBuffer(range.getStart(), bufferID));
        J.value(SM.getLocOffsetInBuffer(range.getEnd(), bufferID));
      });
      if (!isa<AccessorDecl>(AFD))
        J.attribute("mangled", Mangler.mangleAnyDecl(AFD, /*addPrefix=*/true));
      J.attributeArray("silNames", [&] {
        for (auto entry : entryPoints(AFD))
          J.value(entry.mangle());
      });
      if (auto *body = AFD->getBody(/*canSynthesize=*/false)) {
        PositionFinder finder;
        if (getActorIsolation(AFD).isActorIsolated())
          finder.addTrapLocation();
        body->walk(finder);
        if (!finder.kinds.empty())
          J.attributeArray("embedsPosition", [&] {
            for (auto kind : finder.kinds)
              J.value(kind);
          });
      }

      SmallVector<Reference, 16> references;
      Ctx.evaluator.enumerateReferencesForRequest(
          TypeCheckFunctionBodyRequest{AFD},
          [&](const Reference &ref) { references.push_back(ref); });

      // Sort the references, so that the output doesn't depend on the order
      // in which they were recorded.
      SmallVector<std::pair<std::string, unsigned>, 16> order;
      for (unsigned i : indices(references))
        order.push_back({sortKey(references[i]), i});
      llvm::sort(order);
      J.attributeArray("references", [&] {
        for (auto &entry : order)
          writeReference(references[entry.second]);

        // The types the body's SIL uses, if SIL was generated.
        auto found = Layout.find(AFD);
        if (found == Layout.end())
          return;
        SmallVector<std::pair<std::string, const NominalTypeDecl *>, 8> types;
        for (auto *nominal : found->second)
          types.push_back({qualifiedName(nominal), nominal});
        llvm::sort(types, [](const auto &a, const auto &b) {
          return a.first < b.first;
        });
        for (auto &type : types) {
          J.object([&] {
            J.attribute("kind", "layout");
            writeSubject(type.second);
          });
        }
      });
    });
  }
};

} // end anonymous namespace

void swift::collectFunctionBodySILReferencesIfNeeded(CompilerInstance &Instance,
                                                     SILModule &SM) {
  if (Instance.getInvocation()
          .getFrontendOptions()
          .FunctionBodyReferencesPath.empty())
    return;

  ModuleDecl *mainModule = Instance.getMainModule();
  LayoutReferences collected;
  for (SILFunction &F : SM) {
    if (F.isExternalDeclaration())
      continue;
    auto *owner = owningFunction(F.getDeclContext());
    if (!owner)
      continue;
    auto &types = collected[owner];
    // Types of this module, and of imported modules whose layout code can
    // depend on: not resilient ones, whose values are handled through their
    // metadata.
    auto addType = [&](SILType type) {
      type.getASTType().visit([&](Type t) {
        auto *nominal = t->getAnyNominal();
        if (!nominal)
          return;
        auto *module = nominal->getParentModule();
        if (module == mainModule || !module->isResilient())
          types.insert(nominal);
      });
    };
    for (auto &block : F) {
      for (auto *argument : block.getArguments())
        addType(argument->getType());
      for (auto &inst : block) {
        for (auto result : inst.getResults())
          addType(result->getType());
        for (auto &operand : inst.getAllOperands())
          addType(operand.get()->getType());
      }
    }
  }
  PendingLayoutReferences::get().add(Instance.getASTContext(),
                                     std::move(collected));
}

void swift::dumpFunctionBodyReferencesIfNeeded(CompilerInstance &Instance) {
  StringRef path =
      Instance.getInvocation().getFrontendOptions().FunctionBodyReferencesPath;
  if (path.empty())
    return;

  auto &ctx = Instance.getASTContext();
  std::error_code EC;
  llvm::raw_fd_ostream os(path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    ctx.Diags.diagnose(SourceLoc(), diag::error_opening_output, path,
                       EC.message());
    return;
  }

  SmallVector<SourceFile *, 8> files;
  if (!Instance.getPrimarySourceFiles().empty()) {
    files.append(Instance.getPrimarySourceFiles().begin(),
                 Instance.getPrimarySourceFiles().end());
  } else {
    for (auto *file : Instance.getMainModule()->getFiles())
      if (auto *SF = dyn_cast<SourceFile>(file))
        files.push_back(SF);
  }

  // Written once: take this context's references, so they don't outlive it.
  LayoutReferences layout = PendingLayoutReferences::get().take(ctx);

  llvm::json::OStream J(os, /*IndentSize=*/1);
  J.object([&] {
    J.attribute("version", 1);
    J.attribute("module", Instance.getMainModule()->getName().str());
    J.attributeArray("functions", [&] {
      FunctionBodyReferenceDumper dumper(ctx, J, layout);
      for (auto *SF : files)
        dumper.dumpFile(*SF);
    });
  });
  os << "\n";
}
