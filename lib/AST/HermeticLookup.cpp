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
#include "swift/AST/ASTContext.h"
#include "swift/AST/Decl.h"
#include "swift/AST/DiagnosticsSema.h"
#include "swift/AST/SourceFile.h"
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
                   "errors."));

namespace {

/// The names whose declarations the slice left out, read once per process.
struct Exclusions {
  llvm::StringSet<> topLevel;
  /// "<qualified type>\t<name>".
  llvm::StringSet<> members;

  std::mutex mutex;
  /// What was diagnosed, to diagnose each name once.
  llvm::StringSet<> diagnosed;

  /// Read through \p ctx's file system, as the frontend may sandbox direct
  /// file access.
  static Exclusions *get(const ASTContext &ctx) {
    static Exclusions *exclusions = [&]() -> Exclusions * {
      if (HermeticLookupExclusions.empty())
        return nullptr;
      auto buffer = ctx.SourceMgr.getFileSystem()->getBufferForFile(
          HermeticLookupExclusions.getValue());
      if (!buffer)
        llvm::report_fatal_error(
            llvm::Twine("cannot read the hermetic lookup exclusions '") +
            HermeticLookupExclusions.getValue() + "'");
      auto *result = new Exclusions();
      SmallVector<StringRef, 0> lines;
      (*buffer)->getBuffer().split(lines, '\n', -1, /*KeepEmpty=*/false);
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

  /// Whether \p key wasn't diagnosed yet, recording it.
  bool shouldDiagnose(StringRef key) {
    std::lock_guard<std::mutex> lock(mutex);
    return diagnosed.insert(key).second;
  }
};

/// The name of \p nominal qualified by the types it is nested in, as the
/// planner names types.
std::string qualifiedName(const NominalTypeDecl *nominal) {
  std::string name = nominal->getName().str().str();
  for (auto *DC = nominal->getDeclContext(); DC; DC = DC->getParent()) {
    auto *parent = DC->getSelfNominalTypeDecl();
    if (!parent || DC->isLocalContext())
      break;
    name = parent->getName().str().str() + "." + name;
  }
  return name;
}

/// Whether \p nominal is declared in the sources being compiled.
bool isInSources(const NominalTypeDecl *nominal) {
  return nominal->getDeclContext()->getParentSourceFile() != nullptr;
}

} // end anonymous namespace

void hermetic::checkUnqualifiedLookup(DeclBaseName name, const DeclContext *DC,
                                      SourceLoc loc) {
  if (HermeticLookupExclusions.empty() || !DC || !DC->getParentSourceFile())
    return;
  auto *exclusions = Exclusions::get(DC->getASTContext());
  if (!exclusions)
    return;
  StringRef text = name.userFacingName();
  auto &diags = DC->getASTContext().Diags;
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
  if (HermeticLookupExclusions.empty() || !nominal || !isInSources(nominal))
    return;
  auto *exclusions = Exclusions::get(nominal->getASTContext());
  if (!exclusions)
    return;
  StringRef text = name.userFacingName();
  std::string type = qualifiedName(nominal);
  std::string key = type + "\t" + text.str();
  if (exclusions->members.contains(key) && exclusions->shouldDiagnose(key))
    nominal->getASTContext().Diags.diagnose(
        SourceLoc(), diag::hermetic_lookup_excluded, text, true, type);
}
