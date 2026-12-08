//===--- FGCPartition.h - Compiling a module in partitions ------*- C++ -*-===//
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
// Fine-grained caching compiles a module's functions ("units": the
// functions, initializers, deinitializers and explicit accessors written in
// its files) in any groups, a partition each, one object per partition, and
// each file's type-level output (metadata, witness tables, records, implicit
// functions) apart:
//
// - A partition's compile (-swift-fgc-emit-units) emits only its units and
//   what they own, from whichever files they are in.
// - A file's type-level compile (-swift-fgc-exclude-units) emits the file
//   without its units.
//
// In either, a private declaration gets hidden linkage instead of internal:
// another partition may use it. Its name is unique already, through its
// file's private discriminator.
//
//===----------------------------------------------------------------------===//

#ifndef SWIFT_SIL_FGCPARTITION_H
#define SWIFT_SIL_FGCPARTITION_H

#include "swift/Basic/LLVM.h"
#include "llvm/ADT/StringSet.h"
#include <string>
#include <vector>

namespace swift {

class ASTContext;
class AbstractFunctionDecl;
class Decl;
class DeclContext;
class SILFunction;
class TypeDecl;

namespace fgc {

/// Whether this compile is a partition's or a file's type-level output.
bool isPartitionMode();

/// Makes this compile a partition's, emitting \p units (by name), as a
/// slice's root asks.
void setUnitsToEmit(std::vector<std::string> units);

/// Makes this compile the module's type-level output: every unit left out,
/// as a slice's root asks (`type-level`).
void setTypeLevelOnly();

/// The units this compile emits, by name, if it is a partition's.
const llvm::StringSet<> *unitsToEmit(ASTContext &ctx);

/// The units this compile leaves out, by name, if it is a file's
/// type-level output.
const llvm::StringSet<> *unitsToExclude(ASTContext &ctx);

/// Whether \p AFD is a unit: written in its file, not implicit.
bool isUnit(const AbstractFunctionDecl *AFD);

/// A unit's name: its first SIL entry point's mangled name (an
/// initializer's allocating entry point, a deinitializer's deallocating
/// one), as the references dump names units.
std::string unitName(const AbstractFunctionDecl *AFD);

/// Whether \p AFD is a unit this compile leaves out.
bool isExcludedUnit(ASTContext &ctx, const AbstractFunctionDecl *AFD);

/// The unit \p DC is in: its outermost function declaration, or null if it
/// isn't in a function (or isn't in a source file).
const AbstractFunctionDecl *owningUnit(const DeclContext *DC);

/// Whether this compile emits the local type \p TD: a partition emits those
/// of its units, and the rest of the module the others. A type outside a
/// function is any compile's that emits its file.
bool emitsLocalType(ASTContext &ctx, const TypeDecl *TD);

/// The unit a function belongs to: the outermost function declaration it is
/// in (a closure's, a local function's, a local type's member's), or null
/// for a function of no unit (type-level, imported, made where used).
const Decl *owningUnit(const SILFunction &f);

/// Whether \p caller's compile sees \p callee's body, to inline it. In a
/// partition, a unit's code must not depend on what else its partition
/// holds: it sees the bodies of its own unit, and of functions of no source
/// file (from other modules, or made where they are used), not those of the
/// module's other functions, even of its own file.
bool isBodyVisible(const SILFunction &callee, const SILFunction &caller);

} // end namespace fgc
} // end namespace swift

#endif // SWIFT_SIL_FGCPARTITION_H
