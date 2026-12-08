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
#include <optional>
#include <string>
#include <vector>

namespace llvm::cas {
class ActionCache;
}

namespace swift {

class SourceFile;

/// The source text of the syntax tree stored as the object \p root by
/// SwiftSyntaxCAS (format v3, with trivia).
llvm::Expected<std::string> printSyntaxTree(llvm::cas::ObjectStore &CAS,
                                            llvm::cas::ObjectRef root);

/// A file of a slice: its name and source text, or, if the file is one
/// syntax tree, the tree's root object (and no text: see loadSyntaxTree).
struct SyntaxCASSliceFile {
  std::string Name;
  std::string Text;
  std::optional<llvm::cas::ObjectRef> Tree;
  /// A tree file's line table: from each byte offset of its text on, lines
  /// count from the line paired with it (the original file's lines).
  std::vector<std::pair<unsigned, unsigned>> Lines;
  /// Whether the tree's declarations without bodies are interfaces, which
  /// the compile doesn't define: the file is a SourceInterface file.
  bool IsInterface = false;
};

/// A slice's files, and the names it leaves out (for the hermetic lookup
/// check).
struct SyntaxCASSlice {
  std::vector<SyntaxCASSliceFile> Files;
  std::string Exclusions;
  /// The units the compile emits (v3's `unit <name>` lines), by first SIL
  /// name: a partition (see swift/SIL/FGCPartition.h). Empty for a compile
  /// of primary files.
  std::vector<std::string> Units;
  /// Whether the compile is the module's type-level output (v3's
  /// `type-level`): every unit left out.
  bool TypeLevel = false;
};

/// Loads the slice whose root object is \p root.
///
/// The root's data is `fgc.slice.v2` or `fgc.slice.v3`, then, for each file,
/// `file <name>`, its segments, and `end`, then `exclusions`, one per line.
/// A segment is either `text <n>` followed by n bytes of text and a newline,
/// or `ref`: the text of the root's next reference, a syntax tree object (in
/// the module's own trees, which the slice shares). In v3, a file can instead
/// be one segment, `tree`: the root's next reference is the file's syntax
/// tree, which ASTGen builds the file from, without parsing it; optionally
/// followed by `lines`, then pairs `<offset> <line>`, the file's line table,
/// and by `interface`: its declarations without bodies are interfaces (the
/// slice leaves the bodies out), as in a `-parse-as-interface` compile.
/// After the files, v3 can name the units to emit, `unit <name>` each. The
/// last reference's data is the exclusions.
llvm::Expected<SyntaxCASSlice> loadSyntaxCASSlice(llvm::cas::ObjectStore &CAS,
                                                   llvm::cas::ObjectRef root);

/// A source file's syntax tree, loaded from the CAS, from which ASTGen builds
/// the file instead of parsing it.
class LoadedSyntaxTree {
  void *Tree = nullptr;
  /// The number of objects loaded, with the schema, and how long loading
  /// took, in seconds.
  size_t NumObjects = 0;
  double LoadTime = 0;

public:
  LoadedSyntaxTree(void *Tree, size_t NumObjects, double LoadTime)
      : Tree(Tree), NumObjects(NumObjects), LoadTime(LoadTime) {}
  LoadedSyntaxTree(LoadedSyntaxTree &&other)
      : Tree(other.Tree), NumObjects(other.NumObjects),
        LoadTime(other.LoadTime) {
    other.Tree = nullptr;
  }
  LoadedSyntaxTree(const LoadedSyntaxTree &) = delete;
  LoadedSyntaxTree &operator=(const LoadedSyntaxTree &) = delete;
  ~LoadedSyntaxTree();

  /// The ExportedSourceFile of \p SF, built from the tree; null if \p SF's
  /// text isn't the tree's.
  void *exportFor(const SourceFile &SF) const;
};

/// A file of a slice that is a syntax tree, loaded, and its line table.
struct LoadedSliceTree {
  LoadedSyntaxTree Tree;
  std::vector<std::pair<unsigned, unsigned>> Lines;
  bool IsInterface = false;
};

/// A file of a module root (for -fgc-module-root): its path, its syntax
/// tree, and its interface tree (its declarations without the bodies other
/// files' compiles don't need), or the tree itself if it has none.
struct FGCModuleFile {
  std::string Path;
  llvm::cas::ObjectRef Tree;
  llvm::cas::ObjectRef Interface;
  bool HasInterface;
  /// The view of the module the file's compile reads, narrowed to what the
  /// file can see (`fgc.file.view.v1`), if the root has it.
  std::optional<llvm::cas::ObjectRef> View;
};

/// Stores the files' trees and interface trees, from their contents, and
/// the module root that names them: `fgc.module.v1`, then for each file
/// `file <path>` and `tree` (one reference) or `tree interface` (two). With
/// \p views, also each file's view of the module (`tree interface view`,
/// three), narrowed to what it can see: planned once for the same trees, and
/// then from \p cache. With \p planDirectory, the module's last plan is
/// remembered there, and a later scan plans again only the views its changes
/// can change.
llvm::Expected<llvm::cas::ObjectRef>
storeFGCModuleRoot(llvm::cas::ObjectStore &CAS,
                   ArrayRef<std::pair<std::string, std::string>> files,
                   StringRef moduleName = "", bool views = false,
                   llvm::cas::ActionCache *cache = nullptr,
                   StringRef planDirectory = "");

/// A file's view of its module: the files it has something of, each a tree
/// (`Name` is the file's path), and what it is complete for, for the
/// compiler's lookup check.
struct FGCFileView {
  std::vector<SyntaxCASSliceFile> Files;
  std::string Coverage;
};

/// The view \p view (`fgc.file.view.v1`).
llvm::Expected<FGCFileView> loadFGCFileView(llvm::cas::ObjectStore &CAS,
                                            llvm::cas::ObjectRef view);

/// The files of the module root \p root.
llvm::Expected<std::vector<FGCModuleFile>>
loadFGCModuleRoot(llvm::cas::ObjectStore &CAS, llvm::cas::ObjectRef root);

/// The view of a module root a compile reads: the tree of \p primary and the
/// interfaces of the other files, or with no primary, every interface.
llvm::Expected<llvm::cas::ObjectRef>
storeFGCModuleView(llvm::cas::ObjectStore &CAS,
                   ArrayRef<FGCModuleFile> files,
                   std::optional<size_t> primary);

/// Loads the syntax tree whose root object is \p tree, and its text into
/// \p text.
llvm::Expected<LoadedSyntaxTree> loadSyntaxTree(llvm::cas::ObjectStore &CAS,
                                                llvm::cas::ObjectRef tree,
                                                std::string &text);

} // namespace swift

#endif // SWIFT_FRONTEND_SYNTAXCASSLICE_H
