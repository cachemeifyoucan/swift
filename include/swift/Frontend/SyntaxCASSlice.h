//===--- SyntaxCASSlice.h - Compile a slice stored in a CAS -----*- C++ -*-===//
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
// A slice (for fine-grained caching) is a set of source files stored as
// SwiftSyntaxCAS syntax trees: the module's declarations a compilation needs,
// and nothing else. Its root object names the files and refers to their
// trees, which share their unchanged subtrees with the module's own trees.
// Compiling a slice by its root's ID makes the compilation hermetic by
// construction: its sources are what the root reaches.
//
//===----------------------------------------------------------------------===//

#ifndef SWIFT_FRONTEND_SYNTAXCASSLICE_H
#define SWIFT_FRONTEND_SYNTAXCASSLICE_H

#include "swift/Basic/LLVM.h"
#include "llvm/CAS/ObjectStore.h"
#include "llvm/Support/Error.h"
#include <string>
#include <vector>

namespace swift {

/// The source text of the syntax tree stored as the object \p root by
/// SwiftSyntaxCAS (format v3, with trivia).
llvm::Expected<std::string> printSyntaxTree(llvm::cas::ObjectStore &CAS,
                                            llvm::cas::ObjectRef root);

/// A slice's files: their names and source texts, and the names it leaves
/// out (for the hermetic lookup check).
struct SyntaxCASSlice {
  std::vector<std::pair<std::string, std::string>> Files;
  std::string Exclusions;
};

/// Loads the slice whose root object is \p root.
///
/// The root's data is `fgc.slice.v2`, then, for each file, `file <name>`,
/// its segments, and `end`, then `exclusions`, one per line. A segment is
/// either `text <n>` followed by n bytes of text and a newline, or `ref`: the
/// text of the root's next reference, a syntax tree object (in the module's
/// own trees, which the slice shares). The last reference's data is the
/// exclusions.
llvm::Expected<SyntaxCASSlice> loadSyntaxCASSlice(llvm::cas::ObjectStore &CAS,
                                                   llvm::cas::ObjectRef root);

} // namespace swift

#endif // SWIFT_FRONTEND_SYNTAXCASSLICE_H
