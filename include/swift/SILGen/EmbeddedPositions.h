//===--- EmbeddedPositions.h - Positions generated code embeds --*- C++ -*-===//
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
// The source positions SILGen puts in generated code (trap locations, and
// `#line`, `#column`, `#file`, `#fileID` and `#filePath`), recorded by the
// declaration context whose code embeds them, for fine-grained caching: a
// unit whose code embeds positions must be keyed on them.
//
//===----------------------------------------------------------------------===//

#ifndef SWIFT_SILGEN_EMBEDDEDPOSITIONS_H
#define SWIFT_SILGEN_EMBEDDEDPOSITIONS_H

#include "swift/Basic/LLVM.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/StringRef.h"

namespace swift {
class ASTContext;
class DeclContext;

/// The kinds of positions (`#line`, `#file`, ...) the code generated for
/// each declaration context embeds.
using EmbeddedPositions =
    llvm::DenseMap<const DeclContext *, llvm::SmallSetVector<StringRef, 4>>;

/// Takes the positions SILGen recorded for \p ctx since the last call.
EmbeddedPositions takeEmbeddedPositions(const ASTContext &ctx);

} // end namespace swift

#endif
