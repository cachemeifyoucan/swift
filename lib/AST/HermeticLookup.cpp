//===--- HermeticLookup.cpp - Checks for hermetic compilations ------------===//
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

#include "HermeticLookup.h"
#include "swift/AST/HermeticLookupList.h"
#include "swift/AST/ASTContext.h"
#include "swift/AST/Decl.h"
#include "swift/AST/DiagnosticsSema.h"
#include "swift/AST/SourceFile.h"
#include "swift/AST/TypeRepr.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/CommandLine.h"
#include "swift/Basic/SourceManager.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"
#include <mutex>

using namespace swift;

static llvm::cl::opt<std::string> HermeticLookupExclusions(
    "swift-hermetic-lookup-exclusions", llvm::cl::Hidden,
    llvm::cl::desc("A file listing the declarations a hermetic compilation's "
                   "sources leave out, by name: lines 'topLevel <name>' and "
                   "'member <qualified type> <name>'. Lookups of them are "
                   "errors. Or, if its first line is 'coverage', the "
                   "lookups its sources are complete for: lines 'top <name>', "
                   "'members <name>' (in every type) and 'member <qualified "
                   "type> <name>'. Lookups of anything else are errors."));

namespace {

/// The list from setLookupList, which takes the place of the option's file.
std::optional<std::string> &lookupList() {
  static std::optional<std::string> list;
  return list;
}

/// Whether the compile's lookups are checked.
bool isChecked() {
  return !HermeticLookupExclusions.empty() || lookupList().has_value();
}

/// The names whose declarations the slice left out, read once per process.
///
/// Or, with \c coverage, the names whose declarations it has all of: then
/// a lookup of any other name in the module is an error. Unlike the names
/// left out, which depend on the whole module, these depend only on what the
/// slice has.
struct Exclusions {
  bool coverage = false;
  llvm::StringSet<> topLevel;
  /// "<qualified type>\t<name>".
  llvm::StringSet<> members;
  /// With \c coverage: the names whose members it has, in every type.
  llvm::StringSet<> anyMembers;

  std::mutex mutex;
  /// What was diagnosed, to diagnose each name once.
  llvm::StringSet<> diagnosed;

  /// Read through \p ctx's file system, as the frontend may sandbox direct
  /// file access.
  static Exclusions *get(const ASTContext &ctx) {
    static Exclusions *exclusions = [&]() -> Exclusions * {
      std::unique_ptr<llvm::MemoryBuffer> file;
      StringRef contents;
      if (lookupList()) {
        contents = *lookupList();
      } else if (HermeticLookupExclusions.empty()) {
        return nullptr;
      } else {
        auto buffer = ctx.SourceMgr.getFileSystem()->getBufferForFile(
            HermeticLookupExclusions.getValue());
        if (!buffer)
          llvm::report_fatal_error(
              llvm::Twine("cannot read the hermetic lookup exclusions '") +
              HermeticLookupExclusions.getValue() + "'");
        file = std::move(*buffer);
        contents = file->getBuffer();
      }
      auto *result = new Exclusions();
      SmallVector<StringRef, 0> lines;
      contents.split(lines, '\n', -1, /*KeepEmpty=*/false);
      if (!lines.empty() && lines.front() == "coverage") {
        result->coverage = true;
        for (StringRef line : llvm::ArrayRef<StringRef>(lines).drop_front()) {
          auto [kind, rest] = line.split(' ');
          if (kind == "top") {
            result->topLevel.insert(rest);
          } else if (kind == "members") {
            result->anyMembers.insert(rest);
          } else if (kind == "member") {
            auto [type, name] = rest.split(' ');
            result->members.insert((type + "\t" + name).str());
          }
        }
        return result;
      }
      for (StringRef line : lines) {
        auto [kind, rest] = line.split(' ');
        if (kind == "topLevel") {
          result->topLevel.insert(rest);
        } else if (kind == "member") {
          auto [type, name] = rest.split(' ');
          result->members.insert((type + "\t" + name).str());
        }
      }
      return result;
    }();
    return exclusions;
  }

  /// With \c coverage: whether the slice has every member of \p type
  /// named \p name.
  bool coversMember(StringRef type, StringRef name) const {
    return anyMembers.contains(name) ||
           members.contains((type + "\t" + name).str());
  }

  /// Whether \p key wasn't diagnosed yet, recording it.
  bool shouldDiagnose(StringRef key) {
    std::lock_guard<std::mutex> lock(mutex);
    return diagnosed.insert(key).second;
  }
};

/// The name of \p nominal qualified by the types it is nested in, as the
/// planner names types: a type in an extension is qualified by the extended
/// type's name.
///
/// An extension may not be bound yet (a lookup while binding extensions):
/// then the extended type is named as it's spelled, as the planner names it
/// too.
std::string qualifiedName(const NominalTypeDecl *nominal) {
  std::string name = nominal->getName().str().str();
  auto *DC = nominal->getDeclContext();
  if (DC->isLocalContext())
    return name;
  if (auto *parent = dyn_cast<NominalTypeDecl>(DC))
    return qualifiedName(parent) + "." + name;
  if (auto *ext = dyn_cast<ExtensionDecl>(DC)) {
    if (ext->hasBeenBound()) {
      if (auto *extended = ext->getExtendedNominal())
        return qualifiedName(extended) + "." + name;
    } else if (auto *repr = ext->getExtendedTypeRepr()) {
      std::string spelled;
      llvm::raw_string_ostream os(spelled);
      repr->print(os);
      return spelled + "." + name;
    }
  }
  return name;
}

/// Whether \p name can't name a declaration of the module: a keyword, or
/// a name the compiler makes up (`$0`, a property wrapper's projection).
bool isNeverDeclared(StringRef name) {
  return name == "self" || name == "Self" || name == "super" ||
         name.starts_with("$");
}

/// Whether \p nominal is declared in the sources being compiled.
bool isInSources(const NominalTypeDecl *nominal) {
  return nominal->getDeclContext()->getParentSourceFile() != nullptr;
}

} // end anonymous namespace

void hermetic::setLookupList(StringRef list) { lookupList() = list.str(); }

void hermetic::checkUnqualifiedLookup(DeclBaseName name, const DeclContext *DC,
                                      SourceLoc loc) {
  if (!isChecked() || !DC || !DC->getParentSourceFile())
    return;
  auto *exclusions = Exclusions::get(DC->getASTContext());
  if (!exclusions)
    return;
  StringRef text = name.userFacingName();
  auto &diags = DC->getASTContext().Diags;
  // With coverage, the module's top-level declarations: the enclosing types'
  // members are looked up directly (checkMemberLookup), if at all.
  if (exclusions->coverage) {
    if (!isNeverDeclared(text) && !exclusions->topLevel.contains(text) &&
        exclusions->shouldDiagnose(("topLevel\t" + text).str()))
      diags.diagnose(loc, diag::hermetic_lookup_excluded, text, false, "");
    return;
  }
  if (exclusions->topLevel.contains(text) &&
      exclusions->shouldDiagnose(("topLevel\t" + text).str()))
    diags.diagnose(loc, diag::hermetic_lookup_excluded, text, false, "");
  for (auto *dc = DC; dc; dc = dc->getParent()) {
    auto *nominal = dc->getSelfNominalTypeDecl();
    if (!nominal || !isInSources(nominal))
      continue;
    std::string type = qualifiedName(nominal);
    std::string key = type + "\t" + text.str();
    if (exclusions->members.contains(key) && exclusions->shouldDiagnose(key))
      diags.diagnose(loc, diag::hermetic_lookup_excluded, text, true, type);
  }
}

void hermetic::checkMemberLookup(DeclBaseName name,
                                 const NominalTypeDecl *nominal) {
  if (!isChecked() || !nominal || !isInSources(nominal))
    return;
  auto *exclusions = Exclusions::get(nominal->getASTContext());
  if (!exclusions)
    return;
  StringRef text = name.userFacingName();
  std::string type = qualifiedName(nominal);
  std::string key = type + "\t" + text.str();
  bool excluded = exclusions->coverage
                      ? !isNeverDeclared(text) &&
                            !exclusions->coversMember(type, text)
                      : exclusions->members.contains(key);
  if (excluded && exclusions->shouldDiagnose(key))
    nominal->getASTContext().Diags.diagnose(
        SourceLoc(), diag::hermetic_lookup_excluded, text, true, type);
}
