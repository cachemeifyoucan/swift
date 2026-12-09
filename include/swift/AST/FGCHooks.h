//===--- FGCHooks.h - Fine-grained caching hooks into the AST ---*- C++ -*-===//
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

#ifndef SWIFT_AST_FGCHOOKS_H
#define SWIFT_AST_FGCHOOKS_H

namespace swift {

class AbstractFunctionDecl;

namespace fgc {

/// Whether \p AFD is a unit the compile emits as a partition's (set by the
/// SIL library, which knows the partition; null if it isn't linked in). A
/// unit's body is type-checked even in a secondary file.
extern bool (*isEmittedUnitHook)(const AbstractFunctionDecl *AFD);

} // end namespace fgc
} // end namespace swift

#endif
