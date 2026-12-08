//===--- HermeticLookupList.h - A hermetic compile's lookups ----*- C++ -*-===//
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

#ifndef SWIFT_AST_HERMETICLOOKUPLIST_H
#define SWIFT_AST_HERMETICLOOKUPLIST_H

#include "llvm/ADT/StringRef.h"

namespace swift {
namespace hermetic {

/// Checks the compile's lookups against \p list, as if it were the file
/// that -swift-hermetic-lookup-exclusions names: the names its sources left
/// out, or, after a first line `coverage`, the lookups they're complete
/// for. For a compile that reads its sources from a view (a fine-grained
/// cache's), whose list comes with it. Call it before any lookup.
void setLookupList(llvm::StringRef list);

} // end namespace hermetic
} // end namespace swift

#endif
