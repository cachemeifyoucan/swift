// A slice stored in a CAS (as SwiftSyntaxCAS trees) is compiled by its root's
// ID: its files appear in /fgc-slice. Here the tree is one token holding the
// whole file, encoded by hand.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: llvm-cas make-blob --cas %t/cas --data %t/schema.txt > %t/schema.casid
// RUN: %{python} %t/encode.py %t/a.swift.txt %t/tree.data
// RUN: llvm-cas make-node --cas %t/cas --data %t/tree.data @%t/schema.casid > %t/tree.casid
// RUN: llvm-cas make-blob --cas %t/cas --data %t/exclusions.txt > %t/exclusions.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/root.txt @%t/tree.casid @%t/exclusions.casid > %t/root.casid

// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cas-path %t/cas | %FileCheck %s
// CHECK: sil [ossa] @$s1M9fromSliceSiyF : $@convention(thin) () -> Int

// The slice's exclusions are there too.
// RUN: %target-swift-frontend -typecheck -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cas-path %t/cas \
// RUN:   -Xllvm -swift-hermetic-lookup-exclusions=/fgc-slice/exclusions.txt

// A root that isn't a slice is diagnosed.
// RUN: not %target-swift-frontend -typecheck -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/tree.casid -cas-path %t/cas 2>&1 | %FileCheck %s --check-prefix=NOT-A-SLICE
// NOT-A-SLICE: error: CAS error encountered during loading the slice: malformed slice root: not a slice root object

//--- schema.txt
swiftsyntax.cas.v3
object-kinds sourceFile
trivia included
bodies inline
objects-in-bodies no

//--- a.swift.txt
public func fromSlice() -> Int { 42 }

//--- encode.py
# A token (tag 2, no flags) of kind identifier (14), with its text: the file.
import sys

def varint(n):
    out = bytearray()
    while n >= 0x80:
        out.append((n & 0x7F) | 0x80)
        n >>= 7
    out.append(n)
    return bytes(out)

text = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(bytes([2]) + varint(14) + varint(len(text)) + text)

//--- exclusions.txt
topLevel elsewhere

//--- root.txt
fgc.slice.v2
file a.swift
ref
end
exclusions
