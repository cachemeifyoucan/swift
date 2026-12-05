//===--- FunctionBodyReferences.h - Dump per-body name references -*- C++ -*-//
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

#ifndef SWIFT_FRONTENDTOOL_FUNCTIONBODYREFERENCES_H
#define SWIFT_FRONTENDTOOL_FUNCTIONBODYREFERENCES_H

namespace swift {

class CompilerInstance;
class SILModule;

/// Writes the name references recorded while type-checking each function
/// body, if -dump-function-body-references was passed.
void dumpFunctionBodyReferencesIfNeeded(CompilerInstance &Instance);

/// Records the nominal types of the main module that the SIL of each function
/// body uses, to be written as `layout` references by
/// dumpFunctionBodyReferencesIfNeeded, if -dump-function-body-references was
/// passed. Call it on the SIL SILGen produced.
void collectFunctionBodySILReferencesIfNeeded(CompilerInstance &Instance,
                                              SILModule &SM);

} // end namespace swift

#endif
