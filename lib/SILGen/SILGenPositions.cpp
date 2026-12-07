//===--- SILGenPositions.cpp - Positions generated code embeds -----------===//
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
// Every source position that reaches generated code goes through
// `SILGenFunction::getEmbeddedPosition` and `notePositionUse`: they record
// it (see EmbeddedPositions.h) and, given a position table
// (`-swift-fgc-position-table`), check that the position is one the
// compiled slice gives. A slice gives each unit either its real position or
// a canonical one (line 1); code that embeds a canonical position would
// embed a position its key doesn't cover, so it is an error, not a wrong
// line.
//
//===----------------------------------------------------------------------===//

#include "SILGenFunction.h"
#include "swift/AST/ASTContext.h"
#include "swift/AST/DiagnosticsSIL.h"
#include "swift/Basic/SourceManager.h"
#include "swift/SILGen/EmbeddedPositions.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include <mutex>

using namespace swift;
using namespace Lowering;

static llvm::cl::opt<std::string> PositionTable(
    "swift-fgc-position-table",
    llvm::cl::desc("A slice's position table: the regions of its units, each "
                   "with its real position or a canonical one. Code that "
                   "embeds a position in a canonical region is an error"),
    llvm::cl::init(""));

namespace {
/// The recorded positions, per ASTContext until they are taken: several
/// compiler instances can run in one process.
struct PendingPositions {
  std::mutex mutex;
  llvm::DenseMap<const ASTContext *, EmbeddedPositions> byContext;

  static PendingPositions &get() {
    static PendingPositions pending;
    return pending;
  }
};

/// A unit's region in a slice file: its lines, and whether its position is
/// the real one.
struct Region {
  unsigned first, last;
  bool isReal;
};

/// The position table, by file name: lines `<file> <first> <last>
/// real|canonical`, with the region's first and last lines in the file.
/// Read through the compiler's file system, which in a slice compile is the
/// slice's.
const llvm::StringMap<std::vector<Region>> &positionTable(ASTContext &ctx) {
  static llvm::StringMap<std::vector<Region>> table;
  static std::once_flag loaded;
  std::call_once(loaded, [&ctx] {
    if (PositionTable.empty())
      return;
    auto buffer =
        ctx.SourceMgr.getFileSystem()->getBufferForFile(PositionTable);
    if (!buffer)
      llvm::report_fatal_error(llvm::Twine("cannot read the position table ") +
                               PositionTable);
    SmallVector<StringRef, 64> lines;
    (*buffer)->getBuffer().split(lines, '\n', -1, false);
    for (StringRef line : lines) {
      SmallVector<StringRef, 4> fields;
      line.split(fields, ' ', -1, false);
      unsigned first, last;
      if (fields.size() != 4 || fields[1].getAsInteger(10, first) ||
          fields[2].getAsInteger(10, last))
        llvm::report_fatal_error(llvm::Twine("malformed position table line: ") +
                                 line);
      table[fields[0]].push_back({first, last, fields[3] == "real"});
    }
  });
  return table;
}
} // end anonymous namespace

EmbeddedPositions swift::takeEmbeddedPositions(const ASTContext &ctx) {
  auto &pending = PendingPositions::get();
  std::lock_guard<std::mutex> lock(pending.mutex);
  auto found = pending.byContext.find(&ctx);
  if (found == pending.byContext.end())
    return EmbeddedPositions();
  EmbeddedPositions positions = std::move(found->second);
  pending.byContext.erase(found);
  return positions;
}

void SILGenFunction::notePositionUse(SourceLoc loc, StringRef kind) {
  if (loc.isInvalid())
    return;
  auto &ctx = getASTContext();
  {
    auto &pending = PendingPositions::get();
    std::lock_guard<std::mutex> lock(pending.mutex);
    pending.byContext[&ctx][F.getDeclContext()].insert(kind);
  }
  auto &table = positionTable(ctx);
  if (table.empty())
    return;
  auto &SM = ctx.SourceMgr;
  unsigned buffer = SM.findBufferContainingLoc(loc);
  auto found =
      table.find(llvm::sys::path::filename(SM.getIdentifierForBuffer(buffer)));
  if (found == table.end())
    return;
  unsigned line = SM.getLineAndColumnInBuffer(loc).first;
  for (const auto &region : found->second) {
    if (line < region.first || line > region.last || region.isReal)
      continue;
    std::string name;
    {
      llvm::raw_string_ostream os(name);
      F.printName(os);
    }
    ctx.Diags.diagnose(loc, diag::fgc_position_not_given, name, kind);
    return;
  }
}

std::pair<unsigned, unsigned>
SILGenFunction::getEmbeddedPosition(SourceLoc loc, StringRef kind) {
  notePositionUse(loc, kind);
  return getASTContext().SourceMgr.getPresumedLineAndColumnForLoc(loc);
}
