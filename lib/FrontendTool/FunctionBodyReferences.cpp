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
// replayed (signatures of the declarations it used, and so on). As JSON, or,
// to a `.fgctrace` file, in a compact binary form with everything interned.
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
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/raw_ostream.h"
#include <map>
#include <mutex>
#include <optional>
#include <tuple>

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

/// The functions declared in a body (local functions, and the methods and
/// accessors of local types), whose bodies can be type-checked by requests of
/// their own rather than as part of the enclosing body's.
class NestedFunctionFinder : public ASTWalker {
public:
  llvm::SmallVector<AbstractFunctionDecl *, 4> functions;

  MacroWalking getMacroWalkingBehavior() const override {
    return MacroWalking::Expansion;
  }

  PreWalkAction walkToDeclPre(Decl *D) override {
    if (auto *AFD = dyn_cast<AbstractFunctionDecl>(D))
      functions.push_back(AFD);
    return Action::Continue();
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

/// Where something is: a buffer identifier and an offset.
struct LocationRecord {
  std::string file;
  unsigned offset = 0;
  bool operator<(const LocationRecord &other) const {
    return std::tie(file, offset) < std::tie(other.file, other.offset);
  }
};

/// A reference's subject: a nominal type, or a context that isn't one.
struct SubjectRecord {
  bool unknown = false;
  bool local = false;
  std::string module;
  std::string type;
  std::optional<LocationRecord> location;
  std::optional<LocationRecord> extension;

  auto tie() const {
    return std::tie(unknown, local, module, type, location, extension);
  }
  bool operator<(const SubjectRecord &other) const {
    return tie() < other.tie();
  }
};

struct ReferenceRecord {
  StringRef kind;
  std::string name;
  std::optional<SubjectRecord> subject;

  bool operator<(const ReferenceRecord &other) const {
    return std::tie(kind, name, subject) <
           std::tie(other.kind, other.name, other.subject);
  }
};

/// A function body (a unit) and its references.
struct FunctionRecord {
  std::string name;
  StringRef kind;
  std::string context;
  std::string file;
  unsigned start = 0, end = 0;
  std::string mangled;
  SmallVector<std::string, 2> silNames;
  SmallVector<StringRef, 2> embedsPosition;
  std::vector<ReferenceRecord> references;
};

/// Collects the units of source files and their references.
class FunctionBodyReferenceCollector {
  ASTContext &Ctx;
  SourceManager &SM;
  Mangle::ASTMangler Mangler;
  const LayoutReferences &Layout;

public:
  std::vector<FunctionRecord> functions;

  FunctionBodyReferenceCollector(ASTContext &ctx,
                                 const LayoutReferences &layout)
      : Ctx(ctx), SM(ctx.SourceMgr), Mangler(ctx), Layout(layout) {}

  /// Collects the units of \p SF, the functions and accessors that were
  /// written in its buffer.
  void collectFile(SourceFile &SF) {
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
          collectFunction(accessor, bufferID);
    } else if (auto *AFD = dyn_cast<AbstractFunctionDecl>(D)) {
      collectFunction(AFD, bufferID);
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

  std::optional<LocationRecord> location(SourceLoc loc) {
    if (loc.isInvalid())
      return std::nullopt;
    unsigned bufferID = SM.findBufferContainingLoc(loc);
    return LocationRecord{SM.getIdentifierForBuffer(bufferID).str(),
                          SM.getLocOffsetInBuffer(loc, bufferID)};
  }

  SubjectRecord subject(const DeclContext *DC) {
    SubjectRecord subject;
    auto *nominal = DC->getSelfNominalTypeDecl();
    if (!nominal) {
      subject.unknown = true;
      return subject;
    }
    subject.module = nominal->getParentModule()->getName().str().str();
    subject.type = qualifiedName(nominal);
    subject.local = nominal->getDeclContext()->isLocalContext();
    if (nominal->getDeclContext()->getParentSourceFile())
      subject.location = location(nominal->getLoc());
    if (auto *ext = dyn_cast<ExtensionDecl>(DC))
      subject.extension = location(ext->getLoc());
    return subject;
  }

  std::optional<ReferenceRecord> reference(const Reference &ref) {
    using Kind = Reference::Kind;
    ReferenceRecord record;
    switch (ref.kind) {
    case Kind::Empty:
    case Kind::Tombstone:
      return std::nullopt;
    case Kind::UsedMember:
      record.kind = "usedMember";
      break;
    case Kind::PotentialMember:
      record.kind = "potentialMember";
      break;
    case Kind::TopLevel:
      record.kind = "topLevel";
      break;
    case Kind::Dynamic:
      record.kind = "dynamic";
      break;
    }
    if (!ref.name.empty())
      record.name = ref.name.userFacingName().str();
    if (ref.subject)
      record.subject = subject(ref.subject);
    return record;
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

  void collectFunction(AbstractFunctionDecl *AFD, unsigned bufferID) {
    if (!AFD->isBodyTypeChecked())
      return;

    FunctionRecord record;
    {
      llvm::raw_string_ostream os(record.name);
      if (auto *accessor = dyn_cast<AccessorDecl>(AFD)) {
        accessor->getStorage()->getName().print(os);
        os << "." << getAccessorLabel(accessor->getAccessorKind());
      } else {
        AFD->getName().print(os);
      }
    }
    auto range = Lexer::getCharSourceRangeFromSourceRange(
        SM, AFD->getSourceRangeIncludingAttrs());
    record.kind = Decl::getKindName(AFD->getKind());
    if (auto *nominal = AFD->getDeclContext()->getSelfNominalTypeDecl())
      record.context = qualifiedName(nominal);
    record.file = SM.getIdentifierForBuffer(bufferID).str();
    record.start = SM.getLocOffsetInBuffer(range.getStart(), bufferID);
    record.end = SM.getLocOffsetInBuffer(range.getEnd(), bufferID);
    if (!isa<AccessorDecl>(AFD))
      record.mangled = Mangler.mangleAnyDecl(AFD, /*addPrefix=*/true);
    for (auto entry : entryPoints(AFD))
      record.silNames.push_back(entry.mangle());
    if (auto *body = AFD->getBody(/*canSynthesize=*/false)) {
      PositionFinder finder;
      if (getActorIsolation(AFD).isActorIsolated())
        finder.addTrapLocation();
      body->walk(finder);
      record.embedsPosition.append(finder.kinds.begin(), finder.kinds.end());
    }

    auto addReferences = [&](AbstractFunctionDecl *function) {
      Ctx.evaluator.enumerateReferencesForRequest(
          TypeCheckFunctionBodyRequest{function}, [&](const Reference &ref) {
            if (auto r = reference(ref))
              record.references.push_back(std::move(*r));
          });
    };
    addReferences(AFD);
    // The bodies of the functions declared in it are part of its unit, but
    // can be checked separately (a local type's members are), recording
    // their lookups for their own requests.
    if (auto *body = AFD->getBody(/*canSynthesize=*/false)) {
      NestedFunctionFinder nested;
      body->walk(nested);
      for (auto *function : nested.functions)
        if (function->isBodyTypeChecked())
          addReferences(function);
    }
    // Sorted, so that the output doesn't depend on the order in which they
    // were recorded, and unique.
    llvm::sort(record.references);
    record.references.erase(
        std::unique(record.references.begin(), record.references.end(),
                    [](const ReferenceRecord &a, const ReferenceRecord &b) {
                      return !(a < b) && !(b < a);
                    }),
        record.references.end());

    // The types the body's SIL uses, if SIL was generated.
    auto found = Layout.find(AFD);
    if (found != Layout.end()) {
      std::vector<ReferenceRecord> types;
      for (auto *nominal : found->second) {
        ReferenceRecord layout;
        layout.kind = "layout";
        layout.subject = subject(nominal);
        types.push_back(std::move(layout));
      }
      llvm::sort(types, [](const ReferenceRecord &a, const ReferenceRecord &b) {
        return a.subject->type < b.subject->type;
      });
      for (auto &type : types)
        record.references.push_back(std::move(type));
    }
    functions.push_back(std::move(record));
  }
};

void writeLocation(llvm::json::OStream &J, const LocationRecord &location) {
  J.attribute("file", location.file);
  J.attribute("offset", location.offset);
}

void writeJSON(llvm::raw_ostream &os, StringRef module,
               ArrayRef<FunctionRecord> functions) {
  llvm::json::OStream J(os, /*IndentSize=*/1);
  J.object([&] {
    J.attribute("version", 1);
    J.attribute("module", module);
    J.attributeArray("functions", [&] {
      for (auto &function : functions) {
        J.object([&] {
          J.attribute("name", function.name);
          J.attribute("kind", function.kind);
          if (!function.context.empty())
            J.attribute("context", function.context);
          J.attribute("file", function.file);
          J.attributeArray("range", [&] {
            J.value(function.start);
            J.value(function.end);
          });
          if (!function.mangled.empty())
            J.attribute("mangled", function.mangled);
          J.attributeArray("silNames", [&] {
            for (auto &name : function.silNames)
              J.value(name);
          });
          if (!function.embedsPosition.empty())
            J.attributeArray("embedsPosition", [&] {
              for (auto kind : function.embedsPosition)
                J.value(kind);
            });
          J.attributeArray("references", [&] {
            for (auto &ref : function.references) {
              J.object([&] {
                J.attribute("kind", ref.kind);
                if (!ref.name.empty())
                  J.attribute("name", ref.name);
                if (!ref.subject)
                  return;
                auto &subject = *ref.subject;
                J.attributeObject("subject", [&] {
                  if (subject.unknown) {
                    J.attribute("unknown", true);
                    return;
                  }
                  J.attribute("module", subject.module);
                  J.attribute("type", subject.type);
                  if (subject.local)
                    J.attribute("local", true);
                  if (subject.location)
                    writeLocation(J, *subject.location);
                  if (subject.extension)
                    J.attributeObject("extension", [&] {
                      writeLocation(J, *subject.extension);
                    });
                });
              });
            }
          });
        });
      }
    });
  });
  os << "\n";
}

/// Writes the binary form, `fgc.trace.v1`: everything interned.
///
///     "FGCTRACE" 1
///     strings:    count, then each: length, bytes
///     subjects:   count, then each: flags (1 unknown, 2 local, 4 location,
///                 8 extension), module+1, type+1, [file, offset],
///                 [file, offset]
///     references: count, then each: kind (0 usedMember, 1 potentialMember,
///                 2 topLevel, 3 dynamic, 4 layout), name+1, subject+1
///     module:     string
///     functions:  count, then each: name, kind, context+1, file, start, end,
///                 mangled+1, silNames (count, strings), embedsPosition
///                 (count, strings), references (count, indices)
///
/// Numbers are unsigned LEB128; strings are indices into the string table,
/// and `+1` ones are 0 when absent.
class BinaryTraceWriter {
  llvm::StringMap<unsigned> stringIndex;
  std::vector<std::string> strings;
  std::map<SubjectRecord, unsigned> subjectIndex;
  std::vector<const SubjectRecord *> subjects;
  std::map<std::tuple<unsigned, unsigned, unsigned>, unsigned> referenceIndex;
  std::vector<std::tuple<unsigned, unsigned, unsigned>> references;

  unsigned string(StringRef s) {
    auto [it, inserted] = stringIndex.try_emplace(s, strings.size());
    if (inserted)
      strings.push_back(s.str());
    return it->second;
  }
  unsigned optionalString(StringRef s) { return s.empty() ? 0 : string(s) + 1; }

  unsigned subject(const std::optional<SubjectRecord> &subject) {
    if (!subject)
      return 0;
    auto [it, inserted] = subjectIndex.try_emplace(*subject, subjects.size());
    if (inserted) {
      subjects.push_back(&it->first);
      // Intern its strings now, in a deterministic order.
      if (!subject->unknown) {
        string(subject->module);
        string(subject->type);
      }
      if (subject->location)
        string(subject->location->file);
      if (subject->extension)
        string(subject->extension->file);
    }
    return it->second + 1;
  }

  static unsigned kindNumber(StringRef kind) {
    return llvm::StringSwitch<unsigned>(kind)
        .Case("usedMember", 0)
        .Case("potentialMember", 1)
        .Case("topLevel", 2)
        .Case("dynamic", 3)
        .Case("layout", 4);
  }

  unsigned reference(const ReferenceRecord &ref) {
    auto key = std::make_tuple(kindNumber(ref.kind), optionalString(ref.name),
                               subject(ref.subject));
    auto [it, inserted] = referenceIndex.try_emplace(key, references.size());
    if (inserted)
      references.push_back(key);
    return it->second;
  }

  static void number(llvm::raw_ostream &os, uint64_t value) {
    llvm::encodeULEB128(value, os);
  }

public:
  void write(llvm::raw_ostream &os, StringRef module,
             ArrayRef<FunctionRecord> functions) {
    // Intern everything first.
    std::vector<SmallVector<unsigned, 32>> functionReferences;
    unsigned moduleString = string(module);
    for (auto &function : functions) {
      string(function.name);
      string(function.kind);
      optionalString(function.context);
      string(function.file);
      optionalString(function.mangled);
      for (auto &name : function.silNames)
        string(name);
      for (auto kind : function.embedsPosition)
        string(kind);
      auto &indices = functionReferences.emplace_back();
      for (auto &ref : function.references)
        indices.push_back(reference(ref));
    }

    os << "FGCTRACE";
    os << char(1);
    number(os, strings.size());
    for (auto &s : strings) {
      number(os, s.size());
      os << s;
    }
    number(os, subjects.size());
    for (auto *subject : subjects) {
      unsigned flags = (subject->unknown ? 1 : 0) | (subject->local ? 2 : 0) |
                       (subject->location ? 4 : 0) |
                       (subject->extension ? 8 : 0);
      number(os, flags);
      number(os, subject->unknown ? 0 : string(subject->module) + 1);
      number(os, subject->unknown ? 0 : string(subject->type) + 1);
      for (auto &location : {subject->location, subject->extension}) {
        if (!location)
          continue;
        number(os, string(location->file));
        number(os, location->offset);
      }
    }
    number(os, references.size());
    for (auto &[kind, name, subject] : references) {
      number(os, kind);
      number(os, name);
      number(os, subject);
    }
    number(os, moduleString);
    number(os, functions.size());
    for (auto [function, indices] : llvm::zip(functions, functionReferences)) {
      number(os, string(function.name));
      number(os, string(function.kind));
      number(os, optionalString(function.context));
      number(os, string(function.file));
      number(os, function.start);
      number(os, function.end);
      number(os, optionalString(function.mangled));
      number(os, function.silNames.size());
      for (auto &name : function.silNames)
        number(os, string(name));
      number(os, function.embedsPosition.size());
      for (auto kind : function.embedsPosition)
        number(os, string(kind));
      number(os, indices.size());
      for (unsigned index : indices)
        number(os, index);
    }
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
  llvm::raw_fd_ostream os(path, EC,
                          path.ends_with(".fgctrace") ? llvm::sys::fs::OF_None
                                                      : llvm::sys::fs::OF_Text);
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

  FunctionBodyReferenceCollector collector(ctx, layout);
  for (auto *SF : files)
    collector.collectFile(*SF);
  StringRef module = Instance.getMainModule()->getName().str();
  if (path.ends_with(".fgctrace"))
    BinaryTraceWriter().write(os, module, collector.functions);
  else
    writeJSON(os, module, collector.functions);
}
