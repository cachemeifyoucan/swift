//===--- HermeticLookup.h - Checks for hermetic compilations ----*- C++ -*-===//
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
// An experiment towards fine-grained caching. A hermetic compilation compiles
// a slice of a module: some declarations, and only the declarations they may
// see. A lookup of a name whose declarations the slice left out could silently
// find something else instead, such as a declaration of an imported module, so
// the planner of the slice lists those names, and lookups of them are errors.
//
//===----------------------------------------------------------------------===//

#ifndef SWIFT_AST_HERMETICLOOKUP_H
#define SWIFT_AST_HERMETICLOOKUP_H

#include "swift/AST/Identifier.h"
#include "swift/Basic/SourceLoc.h"

namespace swift {

class DeclContext;
class NominalTypeDecl;

namespace hermetic {

/// Diagnoses an unqualified lookup of \p name from \p DC if the slice left
/// out declarations it could find: at module scope, or as members of the
/// types \p DC is in.
void checkUnqualifiedLookup(DeclBaseName name, const DeclContext *DC,
                            SourceLoc loc);

/// Diagnoses a lookup of \p name in \p nominal if the slice left out members
/// of \p nominal with that name.
void checkMemberLookup(DeclBaseName name, const NominalTypeDecl *nominal);

} // end namespace hermetic
} // end namespace swift

#endif
