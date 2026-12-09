//===--- FGCPartition.cpp - Compiling a module in partitions --------------===//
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

#include "swift/SIL/FGCPartition.h"
#include "swift/AST/ASTContext.h"
#include "swift/AST/Decl.h"
#include "swift/AST/FGCHooks.h"
#include "swift/AST/DiagnosticsFrontend.h"
#include "swift/AST/FileUnit.h"
#include "swift/Basic/SourceManager.h"
#include "swift/SIL/SILDeclRef.h"
#include "swift/SIL/SILFunction.h"
#include "swift/SIL/SILModule.h"
#include "llvm/Support/CommandLine.h"
#include <optional>

using namespace swift;

static llvm::cl::opt<std::string> EmitUnitsPath(
    "swift-fgc-emit-units", llvm::cl::Hidden,
    llvm::cl::desc("Compile a partition: emit only the units named in this "
                   "file (one per line, by first SIL name), from any file of "
                   "the module, and what they own, into one object"));

static llvm::cl::opt<std::string> ExcludeUnitsPath(
    "swift-fgc-exclude-units", llvm::cl::Hidden,
    llvm::cl::desc("Compile the primary files' type-level output: leave out "
                   "the units named in this file (one per line, by first SIL "
                   "name), which partitions emit"));

/// The units a slice's root asks this compile to emit.
static std::optional<llvm::StringSet<>> RootUnits;

/// Whether a slice's root asks for the type-level output only.
static bool TypeLevelOnly = false;

bool fgc::isPartitionMode() {
  return RootUnits || TypeLevelOnly || !EmitUnitsPath.empty() ||
         !ExcludeUnitsPath.empty();
}

void fgc::setTypeLevelOnly() { TypeLevelOnly = true; }

void fgc::setUnitsToEmit(std::vector<std::string> units) {
  RootUnits.emplace();
  for (auto &unit : units)
    RootUnits->insert(unit);
}

namespace {
/// A file of unit names, read once, through the compile's file system.
struct UnitList {
  ASTContext *Ctx = nullptr;
  std::optional<llvm::StringSet<>> Names;

  const llvm::StringSet<> *get(ASTContext &ctx, StringRef path) {
    if (path.empty())
      return nullptr;
    if (Ctx != &ctx) {
      Ctx = &ctx;
      Names.emplace();
      auto buffer = ctx.SourceMgr.getFileSystem()->getBufferForFile(path);
      if (!buffer) {
        ctx.Diags.diagnose(SourceLoc(), diag::error_open_input_file, path,
                           buffer.getError().message());
      } else {
        SmallVector<StringRef, 0> lines;
        (*buffer)->getBuffer().split(lines, '\n', -1, /*KeepEmpty=*/false);
        for (StringRef line : lines)
          if (!line.trim().empty())
            Names->insert(line.trim());
      }
    }
    return &*Names;
  }
};
} // end anonymous namespace

const llvm::StringSet<> *fgc::unitsToEmit(ASTContext &ctx) {
  if (RootUnits)
    return &*RootUnits;
  static UnitList list;
  return list.get(ctx, EmitUnitsPath);
}

/// The AST's question, whether a body in a secondary file is a unit to emit
/// (so not skipped).
static bool isEmittedUnit(const AbstractFunctionDecl *AFD) {
  auto *units = fgc::unitsToEmit(AFD->getASTContext());
  return units && units->contains(fgc::unitName(AFD));
}
static const bool RegisteredEmittedUnitHook =
    (fgc::isEmittedUnitHook = isEmittedUnit, true);

const llvm::StringSet<> *fgc::unitsToExclude(ASTContext &ctx) {
  static UnitList list;
  return list.get(ctx, ExcludeUnitsPath);
}

bool fgc::isUnit(const AbstractFunctionDecl *AFD) {
  return !AFD->isImplicit() && AFD->getDeclContext()->getParentSourceFile();
}

std::string fgc::unitName(const AbstractFunctionDecl *AFD) {
  auto *decl = const_cast<AbstractFunctionDecl *>(AFD);
  if (isa<ConstructorDecl>(decl))
    return SILDeclRef(decl, SILDeclRef::Kind::Allocator).mangle();
  if (isa<DestructorDecl>(decl))
    return SILDeclRef(decl, SILDeclRef::Kind::Deallocator).mangle();
  return SILDeclRef(decl, SILDeclRef::Kind::Func).mangle();
}

static const SourceFile *sourceFileOf(const SILFunction &f) {
  if (auto *DC = f.getDeclContext())
    return DC->getParentSourceFile();
  return nullptr;
}

const Decl *fgc::owningUnit(const SILFunction &f) {
  const AbstractFunctionDecl *unit = nullptr;
  for (const DeclContext *DC = f.getDeclContext(); DC; DC = DC->getParent()) {
    if (auto *AFD = dyn_cast<AbstractFunctionDecl>(DC))
      unit = AFD;
    else if (isa<FileUnit>(DC))
      break;
  }
  return unit;
}

bool fgc::isBodyVisible(const SILFunction &callee, const SILFunction &caller) {
  if (!unitsToEmit(caller.getModule().getASTContext()))
    return true;
  if (!sourceFileOf(callee))
    return true;
  auto *unit = owningUnit(callee);
  return unit && unit == owningUnit(caller);
}

const AbstractFunctionDecl *fgc::owningUnit(const DeclContext *DC) {
  const AbstractFunctionDecl *unit = nullptr;
  for (; DC; DC = DC->getParent()) {
    if (auto *AFD = dyn_cast<AbstractFunctionDecl>(DC))
      unit = AFD;
    else if (isa<FileUnit>(DC))
      break;
  }
  return unit && isUnit(unit) ? unit : nullptr;
}

bool fgc::emitsLocalType(ASTContext &ctx, const TypeDecl *TD) {
  if (!isPartitionMode())
    return true;
  auto *unit = owningUnit(TD->getDeclContext());
  if (!unit)
    return true;
  if (auto *units = unitsToEmit(ctx))
    return units->contains(unitName(unit));
  return !isExcludedUnit(ctx, unit);
}

bool fgc::isExcludedUnit(ASTContext &ctx, const AbstractFunctionDecl *AFD) {
  if (TypeLevelOnly)
    return isUnit(AFD);
  auto *excluded = unitsToExclude(ctx);
  return excluded && isUnit(AFD) && excluded->contains(unitName(AFD));
}
