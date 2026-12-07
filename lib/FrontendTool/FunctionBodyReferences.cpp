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
#include "swift/AST/ASTWalker.h"
#include "swift/AST/ActorIsolation.h"
#include "swift/AST/Decl.h"
#include "swift/AST/DiagnosticsCommon.h"
#include "swift/AST/DiagnosticsFrontend.h"
#include "swift/AST/DependencyCollector.h"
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
#include "swift/SILGen/EmbeddedPositions.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/raw_ostream.h"
#include <array>
#include <deque>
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

/// The names of the SIL functions generated for declarations, so that the
/// dump doesn't mangle them again.
using SILNames = llvm::DenseMap<SILDeclRef, std::string>;

/// The layout references collected after SILGen, per ASTContext until they
/// are written: several compiler instances can run in one process.
struct PendingLayoutReferences {
  std::mutex mutex;
  llvm::DenseMap<const ASTContext *, LayoutReferences> byContext;

  static PendingLayoutReferences &get() {
    static PendingLayoutReferences pending;
    return pending;
  }

  llvm::DenseMap<const ASTContext *, SILNames> namesByContext;

  void add(const ASTContext &ctx, LayoutReferences &&references,
           SILNames &&names) {
    std::lock_guard<std::mutex> lock(mutex);
    auto &existing = byContext[&ctx];
    for (auto &entry : references)
      existing[entry.first].insert(entry.second.begin(), entry.second.end());
    auto &existingNames = namesByContext[&ctx];
    for (auto &entry : names)
      existingNames.insert({entry.first, std::move(entry.second)});
  }

  SILNames takeNames(const ASTContext &ctx) {
    std::lock_guard<std::mutex> lock(mutex);
    auto found = namesByContext.find(&ctx);
    if (found == namesByContext.end())
      return SILNames();
    SILNames names = std::move(found->second);
    namesByContext.erase(found);
    return names;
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
  /// The functions declared in the body (local functions, and the methods
  /// and accessors of local types), whose bodies can be type-checked by
  /// requests of their own rather than as part of the enclosing body's.
  llvm::SmallVector<AbstractFunctionDecl *, 4> functions;

  PreWalkAction walkToDeclPre(Decl *D) override {
    if (auto *AFD = dyn_cast<AbstractFunctionDecl>(D))
      functions.push_back(AFD);
    return Action::Continue();
  }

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

static llvm::cl::opt<std::string> UnitItemsPath(
    "swift-fgc-unit-items", llvm::cl::Hidden,
    llvm::cl::desc(
        "A grouped slice compile's item table: check that each unit's reads "
        "(-swift-fgc-record-declarations) are in its own slice. Lines "
        "'item <file> <first line> <last line>', the compiled slice's items, "
        "numbered from 0 in order, and 'unit <first SIL name> <item>...', "
        "each unit's own"));

/// A grouped slice compile's items, and each unit's own
/// (`-swift-fgc-unit-items`).
struct UnitItems {
  struct Item {
    std::string file;
    unsigned first, last;
  };
  std::vector<Item> items;
  llvm::StringMap<std::vector<unsigned>> byFile;
  llvm::StringMap<llvm::DenseSet<unsigned>> units;

  /// The smallest item of \p file containing \p line.
  std::optional<unsigned> innermost(StringRef file, unsigned line) const {
    auto found = byFile.find(file);
    if (found == byFile.end())
      return std::nullopt;
    std::optional<unsigned> best;
    for (unsigned index : found->second) {
      const Item &item = items[index];
      if (item.first <= line && line <= item.last &&
          (!best || item.last - item.first <
                        items[*best].last - items[*best].first))
        best = index;
    }
    return best;
  }

  /// Reads the table through the compile's file system (a sealed compile's
  /// is the CAS).
  static llvm::Expected<UnitItems> load(SourceManager &SM, StringRef path) {
    auto buffer = SM.getFileSystem()->getBufferForFile(path);
    if (!buffer)
      return llvm::createStringError(buffer.getError(), "can't read it");
    UnitItems table;
    SmallVector<StringRef, 0> lines;
    (*buffer)->getBuffer().split(lines, '\n', -1, /*KeepEmpty=*/false);
    for (StringRef line : lines) {
      SmallVector<StringRef, 8> words;
      line.split(words, ' ', -1, /*KeepEmpty=*/false);
      auto bad = [&] {
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "bad line '" + line + "'");
      };
      if (words.size() == 4 && words[0] == "item") {
        Item item{words[1].str(), 0, 0};
        if (words[2].getAsInteger(10, item.first) ||
            words[3].getAsInteger(10, item.last))
          return bad();
        table.byFile[item.file].push_back(table.items.size());
        table.items.push_back(std::move(item));
      } else if (words.size() >= 2 && words[0] == "unit") {
        auto &own = table.units[words[1]];
        for (StringRef word : llvm::drop_begin(words, 2)) {
          unsigned index;
          if (word.getAsInteger(10, index))
            return bad();
          own.insert(index);
        }
      } else {
        return bad();
      }
    }
    return table;
  }
};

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
  /// The collector's number for `name` (0 for none).
  unsigned nameID = 0;
  /// Shared by the references with the same subject (see
  /// `FunctionBodyReferenceCollector::subjectOf`); null if there is none.
  const SubjectRecord *subject = nullptr;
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
  /// Into the collector's table of distinct references, in their order (see
  /// `FunctionBodyReferenceCollector::finish()`).
  std::vector<const ReferenceRecord *> references;
  /// The references, as the table's indices, until `finish()`.
  std::vector<unsigned> collected;
  /// Its `layout` references, as the table's indices.
  std::vector<unsigned> layout;
  /// The source declarations its lookups found (`Declaration` references,
  /// with `-swift-fgc-record-declarations`): its read set, by location.
  std::vector<LocationRecord> reads;
};

/// Collects the units of source files and their references.
class FunctionBodyReferenceCollector {
  ASTContext &Ctx;
  SourceManager &SM;
  const LayoutReferences &Layout;
  const SILNames &Names;
  /// The positions each function's generated code embeds, recorded by
  /// SILGen; null if SIL wasn't generated.
  const llvm::DenseMap<const AbstractFunctionDecl *,
                       llvm::SmallSetVector<StringRef, 4>> *Positions;
  /// A grouped compile's item table, to check its units' reads against.
  const UnitItems *Items = nullptr;

  /// Every distinct reference, made once: by its kind, subject, and name.
  std::deque<ReferenceRecord> table;
  llvm::DenseMap<std::tuple<unsigned, const void *, const void *>, unsigned>
      tableIndex;
  /// The names of references, numbered (0 is none).
  llvm::DenseMap<const void *, unsigned> nameIDs;
  std::vector<std::string> nameStrings{""};

  unsigned nameID(DeclBaseName name) {
    if (name.empty())
      return 0;
    auto [it, inserted] =
        nameIDs.try_emplace(name.getAsOpaquePointer(), nameStrings.size());
    if (inserted)
      nameStrings.push_back(name.userFacingName().str());
    return it->second;
  }

  /// The subjects, by context; stable.
  llvm::DenseMap<const DeclContext *, const SubjectRecord *> subjects;
  std::deque<SubjectRecord> subjectRecords;

  unsigned intern(unsigned kind, const DeclContext *subject,
                  const void *name, llvm::function_ref<ReferenceRecord()> make) {
    auto [it, inserted] = tableIndex.try_emplace(
        std::make_tuple(kind, (const void *)subject, name), table.size());
    if (inserted)
      table.push_back(make());
    return it->second;
  }

  const SubjectRecord *subjectOf(const DeclContext *DC) {
    auto [it, inserted] = subjects.try_emplace(DC, nullptr);
    if (inserted) {
      subjectRecords.push_back(subject(DC));
      it->second = &subjectRecords.back();
    }
    return it->second;
  }

public:
  std::vector<FunctionRecord> functions;

  /// Orders each function's references by content (kind, name, then
  /// subject: whether it is unknown, local, its module, type, location, and
  /// extension), without duplicates, as pointers into the table. The table is
  /// sorted once, on integer keys: each string's rank among the distinct
  /// strings.
  void finish() {
    auto rankStrings = [](ArrayRef<StringRef> strings) {
      std::vector<unsigned> order(strings.size());
      for (unsigned i = 0; i < order.size(); ++i)
        order[i] = i;
      llvm::sort(order,
                 [&](unsigned a, unsigned b) { return strings[a] < strings[b]; });
      std::vector<uint64_t> rank(strings.size());
      for (unsigned i = 0, r = 0; i < order.size(); ++i) {
        if (i > 0 && strings[order[i - 1]] < strings[order[i]])
          ++r;
        rank[order[i]] = r;
      }
      return rank;
    };
    std::vector<StringRef> names(nameStrings.begin(), nameStrings.end());
    std::vector<uint64_t> nameRank = rankStrings(names);
    auto kindRank = [](StringRef kind) -> uint64_t {
      return llvm::StringSwitch<uint64_t>(kind)
          .Case("dynamic", 0)
          .Case("layout", 1)
          .Case("potentialMember", 2)
          .Case("topLevel", 3)
          .Case("usedMember", 4);
    };

    // The subjects' strings, ranked, and each subject's part of the keys.
    llvm::StringMap<unsigned> stringIndex;
    std::vector<StringRef> strings;
    auto note = [&](StringRef string) {
      if (stringIndex.try_emplace(string, strings.size()).second)
        strings.push_back(string);
    };
    for (auto &subject : subjectRecords) {
      note(subject.module);
      note(subject.type);
      if (subject.location)
        note(subject.location->file);
      if (subject.extension)
        note(subject.extension->file);
    }
    std::vector<uint64_t> stringRank = rankStrings(strings);
    auto rankOf = [&](StringRef string) { return stringRank[stringIndex[string]]; };
    using SubjectKey = std::array<uint64_t, 10>;
    llvm::DenseMap<const SubjectRecord *, SubjectKey> subjectKeys;
    for (auto &subject : subjectRecords) {
      SubjectKey &key = subjectKeys[&subject];
      key = {subject.unknown, subject.local, rankOf(subject.module),
             rankOf(subject.type)};
      unsigned i = 4;
      for (auto *location : {&subject.location, &subject.extension}) {
        key[i++] = location->has_value();
        key[i++] = *location ? rankOf((*location)->file) : 0;
        key[i++] = *location ? (*location)->offset : 0;
      }
    }

    using Key = std::array<uint64_t, 13>;
    std::vector<Key> keys(table.size());
    for (unsigned i = 0; i < table.size(); ++i) {
      auto &ref = table[i];
      Key &key = keys[i];
      key.fill(0);
      key[0] = kindRank(ref.kind);
      key[1] = nameRank[ref.nameID];
      key[2] = ref.subject != nullptr;
      if (ref.subject) {
        auto &part = subjectKeys[ref.subject];
        std::copy(part.begin(), part.end(), key.begin() + 3);
      }
    }
    std::vector<unsigned> order(table.size());
    for (unsigned i = 0; i < order.size(); ++i)
      order[i] = i;
    llvm::sort(order, [&](unsigned a, unsigned b) { return keys[a] < keys[b]; });
    // Equal references (different contexts with the same record) get the
    // same rank, and the first one stands for them.
    std::vector<unsigned> rank(table.size());
    std::vector<unsigned> representative;
    for (unsigned i = 0; i < order.size(); ++i) {
      if (i == 0 || keys[order[i - 1]] != keys[order[i]])
        representative.push_back(order[i]);
      rank[order[i]] = representative.size() - 1;
    }
    for (auto &function : functions) {
      std::vector<unsigned> ranks;
      ranks.reserve(function.collected.size());
      for (unsigned index : function.collected)
        ranks.push_back(rank[index]);
      llvm::sort(ranks);
      ranks.erase(std::unique(ranks.begin(), ranks.end()), ranks.end());
      function.references.clear();
      for (unsigned r : ranks)
        function.references.push_back(&table[representative[r]]);
      // Then the layout references, by type name.
      std::vector<const ReferenceRecord *> layout;
      for (unsigned index : function.layout)
        layout.push_back(&table[index]);
      llvm::sort(layout, [](const ReferenceRecord *a, const ReferenceRecord *b) {
        return a->subject->type < b->subject->type;
      });
      function.references.insert(function.references.end(), layout.begin(),
                                 layout.end());
      function.collected.clear();
      function.layout.clear();
    }
  }

  FunctionBodyReferenceCollector(ASTContext &ctx,
                                 const LayoutReferences &layout,
                                 const SILNames &names,
                                 const llvm::DenseMap<
                                     const AbstractFunctionDecl *,
                                     llvm::SmallSetVector<StringRef, 4>>
                                     *positions)
      : Ctx(ctx), SM(ctx.SourceMgr), Layout(layout), Names(names),
        Positions(positions) {}

  void checkReadsAgainst(const UnitItems *items) { Items = items; }

  /// A unit of a grouped compile reads only what its own slice has: the
  /// innermost item of the compiled slice holding each declaration it read
  /// is one of its own.
  void checkReads(AbstractFunctionDecl *AFD, StringRef unit,
                  ArrayRef<const Decl *> reads) {
    auto own = Items->units.find(unit);
    if (own == Items->units.end())
      return;
    for (const Decl *decl : reads) {
      SourceLoc loc = decl->getLoc();
      if (loc.isInvalid())
        continue;
      unsigned bufferID = SM.findBufferContainingLoc(loc);
      StringRef file =
          llvm::sys::path::filename(SM.getIdentifierForBuffer(bufferID));
      unsigned line = SM.getLineAndColumnInBuffer(loc, bufferID).first;
      auto item = Items->innermost(file, line);
      if (!item || own->second.contains(*item))
        continue;
      std::string what;
      llvm::raw_string_ostream os(what);
      if (auto *ext = dyn_cast<ExtensionDecl>(decl)) {
        os << "an extension of '";
        ext->getExtendedType().print(os);
        os << "'";
      } else if (auto *value = dyn_cast<ValueDecl>(decl)) {
        os << Decl::getDescriptiveKindName(decl->getDescriptiveKind()) << " '"
           << value->getName() << "'";
      } else {
        os << Decl::getDescriptiveKindName(decl->getDescriptiveKind());
      }
      Ctx.Diags.diagnose(AFD->getLoc(), diag::error_fgc_read_outside_slice,
                         unit, what, file, line);
    }
  }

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
    case Kind::AbsentConformance:
      record.kind = "potentialMember";
      break;
    case Kind::TopLevel:
      record.kind = "topLevel";
      break;
    case Kind::Dynamic:
      record.kind = "dynamic";
      break;
    case Kind::Declaration:
      llvm_unreachable("declarations are reads, not references");
    }
    record.nameID = nameID(ref.name);
    record.name = nameStrings[record.nameID];
    if (ref.subject)
      record.subject = subjectOf(ref.subject);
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
    for (auto entry : entryPoints(AFD)) {
      auto found = Names.find(entry);
      if (found != Names.end()) {
        record.silNames.push_back(found->second);
        continue;
      }
      // A value type's initializer has no initializing entry point in SIL:
      // its name is the allocating one's with `fc` for `fC`.
      if (entry.kind == SILDeclRef::Kind::Initializer &&
          !record.silNames.empty() &&
          StringRef(record.silNames.front()).ends_with("fC")) {
        std::string name = record.silNames.front();
        name.back() = 'c';
        record.silNames.push_back(std::move(name));
        continue;
      }
      record.silNames.push_back(entry.mangle());
    }
    // The declaration's mangled name is its function's, its initializer's,
    // or its destroyer's entry point's: the last one.
    if (!isa<AccessorDecl>(AFD))
      record.mangled = record.silNames.back();
    PositionFinder finder;
    if (auto *body = AFD->getBody(/*canSynthesize=*/false)) {
      if (!Positions && getActorIsolation(AFD).isActorIsolated())
        finder.addTrapLocation();
      body->walk(finder);
    }
    // The positions its code embeds: as SILGen embedded them, if it ran,
    // exactly; else as the walk finds them in the body.
    if (Positions) {
      auto found = Positions->find(AFD);
      if (found != Positions->end()) {
        record.embedsPosition.append(found->second.begin(),
                                     found->second.end());
        llvm::sort(record.embedsPosition);
      }
    } else {
      record.embedsPosition.append(finder.kinds.begin(), finder.kinds.end());
    }

    llvm::SmallSetVector<const Decl *, 16> readDecls;
    auto addReferences = [&](AbstractFunctionDecl *function) {
      Ctx.evaluator.enumerateReferencesForRequest(
          TypeCheckFunctionBodyRequest{function}, [&](const Reference &ref) {
            if (ref.kind == Reference::Kind::Empty ||
                ref.kind == Reference::Kind::Tombstone)
              return;
            if (ref.kind == Reference::Kind::Declaration) {
              readDecls.insert(ref.getDeclaration());
              return;
            }
            // An absent conformance is a potential member: one entry.
            auto kind = ref.kind == Reference::Kind::AbsentConformance
                            ? Reference::Kind::PotentialMember
                            : ref.kind;
            record.collected.push_back(
                intern(unsigned(kind), ref.subject,
                       ref.name.getAsOpaquePointer(),
                       [&] { return *reference(ref); }));
          });
    };
    addReferences(AFD);
    // The bodies of the functions declared in it are part of its unit, but
    // can be checked separately (a local type's members are), recording
    // their lookups for their own requests.
    for (auto *function : finder.functions)
      if (function->isBodyTypeChecked())
        addReferences(function);
    // A declaration read brings the reads charged to it and to the
    // declarations it is in (an extension's, for its members): what
    // resolving their inheritance clauses for a conformance table found.
    for (unsigned i = 0; i < readDecls.size(); ++i) {
      const Decl *read = readDecls[i];
      for (const Decl *D = read; D; D = D->getDeclContext()->getAsDecl())
        for (const Decl *charged : Ctx.evaluator.getReadsChargedTo(D))
          readDecls.insert(charged);
    }
    for (const Decl *decl : readDecls)
      if (auto read = location(decl->getLoc()))
        record.reads.push_back(*read);
    if (Items && !record.silNames.empty())
      checkReads(AFD, record.silNames.front(), readDecls.getArrayRef());
    // (Sorted and made unique by `finish()`, so that the output doesn't
    // depend on the order in which they were recorded.)
    llvm::sort(record.reads);
    record.reads.erase(std::unique(record.reads.begin(), record.reads.end(),
                                   [](const LocationRecord &a,
                                      const LocationRecord &b) {
                                     return !(a < b) && !(b < a);
                                   }),
                       record.reads.end());

    // The types the body's SIL uses, if SIL was generated.
    auto found = Layout.find(AFD);
    if (found != Layout.end()) {
      for (auto *nominal : found->second) {
        record.layout.push_back(intern(~0u, nominal, nullptr, [&] {
          ReferenceRecord layout;
          layout.kind = "layout";
          layout.subject = subjectOf(nominal);
          return layout;
        }));
      }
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
          if (!function.reads.empty())
            J.attributeArray("reads", [&] {
              for (const auto &read : function.reads)
                J.object([&] { writeLocation(J, read); });
            });
          J.attributeArray("references", [&] {
            for (auto *reference : function.references) {
              auto &ref = *reference;
              J.object([&] {
                J.attribute("kind", ref.kind);
                if (!ref.name.empty())
                  J.attribute("name", ref.name);
                if (!ref.subject)
                  return;
                const SubjectRecord &subject = *ref.subject;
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

  llvm::DenseMap<const SubjectRecord *, unsigned> subjectByRecord;

  unsigned subject(const SubjectRecord *subject) {
    if (!subject)
      return 0;
    auto [known, isNew] = subjectByRecord.try_emplace(subject, 0);
    if (!isNew)
      return known->second;
    return known->second = internSubject(*subject);
  }

  unsigned internSubject(const SubjectRecord &subject) {
    auto [it, inserted] = subjectIndex.try_emplace(subject, subjects.size());
    if (inserted) {
      subjects.push_back(&it->first);
      // Intern its strings now, in a deterministic order.
      if (!subject.unknown) {
        string(subject.module);
        string(subject.type);
      }
      if (subject.location)
        string(subject.location->file);
      if (subject.extension)
        string(subject.extension->file);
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

  llvm::DenseMap<const ReferenceRecord *, unsigned> referenceByRecord;

  unsigned reference(const ReferenceRecord *record) {
    auto [known, isNew] = referenceByRecord.try_emplace(record, 0);
    if (!isNew)
      return known->second;
    return known->second = reference(*record);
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
      for (auto *ref : function.references)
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
      for (auto *location : {&subject->location, &subject->extension}) {
        if (!*location)
          continue;
        number(os, string((*location)->file));
        number(os, (*location)->offset);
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
  SILNames names;
  for (SILFunction &F : SM) {
    if (F.isExternalDeclaration())
      continue;
    if (auto ref = F.getDeclRef(); ref && ref.hasDecl())
      names.insert({ref, F.getName().str()});
    auto *owner = owningFunction(F.getDeclContext());
    if (!owner)
      continue;
    auto &types = collected[owner];
    // Types of this module, and of imported modules whose layout code can
    // depend on: not resilient ones, whose values are handled through their
    // metadata. Each type is walked once per function.
    llvm::SmallPtrSet<TypeBase *, 32> walked;
    auto addType = [&](SILType type) {
      if (!walked.insert(type.getASTType().getPointer()).second)
        return;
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
      // (Every operand is one of these, or undef.)
      for (auto &inst : block)
        for (auto result : inst.getResults())
          addType(result->getType());
    }
  }
  PendingLayoutReferences::get().add(Instance.getASTContext(),
                                     std::move(collected), std::move(names));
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
  SILNames names = PendingLayoutReferences::get().takeNames(ctx);
  // The positions SILGen embedded, by the functions owning the code.
  llvm::DenseMap<const AbstractFunctionDecl *, llvm::SmallSetVector<StringRef, 4>>
      positions;
  for (auto &entry : takeEmbeddedPositions(ctx))
    if (auto *owner = owningFunction(entry.first))
      positions[owner].insert(entry.second.begin(), entry.second.end());

  FunctionBodyReferenceCollector collector(ctx, layout, names,
                                           names.empty() ? nullptr : &positions);
  std::optional<UnitItems> items;
  if (!UnitItemsPath.empty()) {
    if (!evaluator::DependencyCollector::recordsDeclarations()) {
      ctx.Diags.diagnose(SourceLoc(), diag::error_fgc_unit_items, UnitItemsPath,
                         "needs -swift-fgc-record-declarations");
    } else if (auto loaded = UnitItems::load(ctx.SourceMgr, UnitItemsPath)) {
      items = std::move(*loaded);
      collector.checkReadsAgainst(&*items);
    } else {
      ctx.Diags.diagnose(SourceLoc(), diag::error_fgc_unit_items, UnitItemsPath,
                         toString(loaded.takeError()));
    }
  }
  for (auto *SF : files)
    collector.collectFile(*SF);
  collector.finish();
  StringRef module = Instance.getMainModule()->getName().str();
  if (path.ends_with(".fgctrace"))
    BinaryTraceWriter().write(os, module, collector.functions);
  else
    writeJSON(os, module, collector.functions);
}
