// A slice's file can be one SwiftSyntaxCAS tree (`fgc.slice.v3`'s `tree`):
// ASTGen builds the file from the tree, without parsing it, and the file's
// buffer is the tree's text. Here the tree of
//
//   public func fromTree() {
//     let unused = fromTree
//   }
//
// is stored by hand, as SwiftSyntaxCAS stored it with the default policy: the
// file, the function, and the statement in its body are objects.

// REQUIRES: swift_feature_ParserASTGen
// REQUIRES: asserts

// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: %{python} %t/objects.py %t
// RUN: llvm-cas make-blob --cas %t/cas --data %t/schema.data > %t/schema.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/statement.data @%t/schema.casid > %t/statement.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/function.data @%t/schema.casid @%t/statement.casid > %t/function.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/file.data @%t/schema.casid @%t/function.casid > %t/file.casid
// RUN: llvm-cas make-blob --cas %t/cas --data %t/exclusions.data > %t/exclusions.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/root.data @%t/file.casid @%t/exclusions.casid > %t/root.casid

// The file is built from its tree; its positions are the tree's text's.
// RUN: %target-swift-frontend -emit-silgen -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/root.casid -cache-compile-job \
// RUN:   -cas-path %t/cas -o %t/a.sil -Xllvm -debug-only=fgc-slice 2>&1 | %FileCheck %s --check-prefix=BUILT
// RUN: %FileCheck %s < %t/a.sil
// BUILT: fgc-slice: built '/fgc-slice/a.swift' from its syntax tree, 4 objects, {{.*}} ms to load
// BUILT: /fgc-slice/a.swift:2:7: warning: initialization of immutable value 'unused' was never used
// CHECK: sil [ossa] @$s1M8fromTreeyyF : $@convention(thin) () -> ()

// A line table gives the file its lines (here, the file's start is line 10).
// RUN: llvm-cas make-node --cas %t/cas --data %t/root-lines.data @%t/file.casid @%t/exclusions.casid > %t/root-lines.casid
// RUN: %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/root-lines.casid -cache-compile-job \
// RUN:   -cas-path %t/cas 2>&1 | %FileCheck %s --check-prefix=LINES
// LINES: /fgc-slice/a.swift:11:7: warning: initialization of immutable value 'unused' was never used
// RUN: llvm-cas make-node --cas %t/cas --data %t/bad-lines.data @%t/file.casid @%t/exclusions.casid > %t/bad-lines.casid
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/bad-lines.casid -cache-compile-job \
// RUN:   -cas-path %t/cas 2>&1 | %FileCheck %s --check-prefix=BAD-LINES
// BAD-LINES: error: CAS error encountered during loading the slice: malformed slice root: bad line table

// A root that names units makes the compile a partition's: with no primary
// file, it emits just them.
// RUN: llvm-cas make-node --cas %t/cas --data %t/root-units.data @%t/file.casid @%t/exclusions.casid > %t/root-units.casid
// RUN: %target-swift-frontend -emit-silgen -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/root-units.casid -cache-compile-job \
// RUN:   -cas-path %t/cas -o - 2>/dev/null | %FileCheck %s --check-prefix=UNITS
// UNITS: sil [ossa] @$s1M8fromTreeyyF : $@convention(thin) () -> ()
// RUN: llvm-cas make-node --cas %t/cas --data %t/root-other-unit.data @%t/file.casid @%t/exclusions.casid > %t/root-other-unit.casid
// RUN: %target-swift-frontend -emit-silgen -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/root-other-unit.casid -cache-compile-job \
// RUN:   -cas-path %t/cas -o - 2>/dev/null | %FileCheck %s --check-prefix=OTHER-UNIT
// OTHER-UNIT-NOT: sil [ossa] @$s1M8fromTreeyyF

// A tree is built by ASTGen only.
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cache-compile-job -cas-path %t/cas 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=NO-ASTGEN
// NO-ASTGEN: error: the slice's file '/fgc-slice/a.swift' is a syntax tree, which needs '-enable-experimental-feature ParserASTGen'

// A tree is its file's only segment.
// RUN: llvm-cas make-node --cas %t/cas --data %t/tree-and-text.data @%t/file.casid @%t/exclusions.casid > %t/tree-and-text.casid
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/tree-and-text.casid -cache-compile-job \
// RUN:   -cas-path %t/cas 2>&1 | %FileCheck %s --check-prefix=ONLY-SEGMENT
// ONLY-SEGMENT: error: CAS error encountered during loading the slice: malformed slice root: a tree that isn't its file's only segment

// A tree that isn't a source file is diagnosed.
// RUN: llvm-cas make-node --cas %t/cas --data %t/root.data @%t/function.casid @%t/exclusions.casid > %t/not-a-file.casid
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/not-a-file.casid -cache-compile-job \
// RUN:   -cas-path %t/cas 2>&1 | %FileCheck %s --check-prefix=NOT-A-FILE
// NOT-A-FILE: error: CAS error encountered during loading the syntax tree of /fgc-slice/a.swift: the tree isn't a source file

//--- objects.py
# The objects' data, as SwiftSyntaxCAS encoded them.
import os
import sys

objects = {
    "schema": b"swiftsyntax.cas.v3\n"
              b"object-kinds codeBlockItem,memberBlockItem,sourceFile\n"
              b"trivia included\n"
              b"bodies inline\n"
              b"objects-in-bodies yes\n",
    # `let unused = fromTree`, a code block item.
    "statement": bytes.fromhex(
        "01350502019d0209aa000112000141006211036c65740208010a02010a0101cf"
        "01010101d0010b22000187010302420e06756e75736564010a01019701050a52"
        "0b010a0101460708020e0866726f6d54726565"),
    # `public func fromTree() { <statement> }`, a code block item.
    "function": bytes.fromhex(
        "01350502017211aa880001120001410101014205024211067075626c6963010a"
        "0142110466756e63010a01020e0866726f6d5472656501770902000174072a12"
        "14017500522a010a010136072a121301340101033229010801"),
    # The source file: <function>, then the end of the file.
    "file": bytes.fromhex("01f00107280134010103320a010801"),
    "exclusions": b"",
    "root": b"fgc.slice.v3\nfile a.swift\ntree\nend\nexclusions\n",
    "tree-and-text": b"fgc.slice.v3\nfile a.swift\ntree\ntext 1\n\n\nend\nexclusions\n",
    "root-lines": b"fgc.slice.v3\nfile a.swift\ntree\nlines 0 10\nend\nexclusions\n",
    "root-units": b"fgc.slice.v3\nfile a.swift\ntree\nend\nunit $s1M8fromTreeyyF\nexclusions\n",
    "root-other-unit": b"fgc.slice.v3\nfile a.swift\ntree\nend\nunit $s1M5otheryyF\nexclusions\n",
    "bad-lines": b"fgc.slice.v3\nfile a.swift\ntree\nlines 5 3 2 4\nend\nexclusions\n",
}
for name, data in objects.items():
    with open(os.path.join(sys.argv[1], name + ".data"), "wb") as f:
        f.write(data)
