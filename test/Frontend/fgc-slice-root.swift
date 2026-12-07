// A slice stored in a CAS (as SwiftSyntaxCAS trees) is compiled by its root's
// ID, as a cached compile: its files appear in /fgc-slice, they are the
// inputs, and the compile sees nothing else but the CAS. Here each tree is one
// token holding the whole file, encoded by hand.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: llvm-cas make-blob --cas %t/cas --data %t/schema.txt > %t/schema.casid
// RUN: %{python} %t/encode.py %t/a.swift.txt %t/tree.data
// RUN: llvm-cas make-node --cas %t/cas --data %t/tree.data @%t/schema.casid > %t/tree.casid
// RUN: llvm-cas make-blob --cas %t/cas --data %t/exclusions.txt > %t/exclusions.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/root.txt @%t/tree.casid @%t/exclusions.casid > %t/root.casid

// RUN: %target-swift-frontend -emit-silgen -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cache-compile-job -cas-path %t/cas -o %t/a.sil
// RUN: %FileCheck %s < %t/a.sil
// CHECK: sil [ossa] @$s1M9fromSliceyyF : $@convention(thin) () -> ()

// The root is part of the compile's key: the same root hits.
// RUN: %target-swift-frontend -c -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cache-compile-job -cas-path %t/cas -o %t/a.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=MISS
// RUN: %target-swift-frontend -c -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cache-compile-job -cas-path %t/cas -o %t/a.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=HIT
// MISS: remark: cache miss for input file '/fgc-slice/a.swift'
// HIT: remark: cache hit for input file '/fgc-slice/a.swift'

// The slice's exclusions are there too.
// RUN: %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cache-compile-job -cas-path %t/cas \
// RUN:   -Xllvm -swift-hermetic-lookup-exclusions=/fgc-slice/exclusions.txt

// Only a cached compile reads a slice.
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/root.casid -cas-path %t/cas 2>&1 | %FileCheck %s --check-prefix=NOT-CACHED
// NOT-CACHED: error: -fgc-slice-root needs -cache-compile-job

// The inputs are the slice's files: all of them, and only them.
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   %t/elsewhere.swift -fgc-slice-root @%t/root.casid -cache-compile-job -cas-path %t/cas 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=NOT-IN-SLICE
// NOT-IN-SLICE: error: input '{{.*}}elsewhere.swift' isn't a file of the slice
// RUN: llvm-cas make-node --cas %t/cas --data %t/two-files.txt @%t/tree.casid @%t/tree.casid @%t/exclusions.casid > %t/two-files.casid
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/two-files.casid -cache-compile-job -cas-path %t/cas 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=NOT-INPUT
// NOT-INPUT: error: the slice's file '/fgc-slice/b.swift' isn't an input

// Nothing on disk is visible: a module on a search path, which an ordinary
// compile finds, isn't.
// RUN: %empty-directory(%t/modules)
// RUN: %target-swift-frontend -emit-module -parse-stdlib -parse-as-library -module-name Foo %t/Foo.swift \
// RUN:   -o %t/modules/Foo.swiftmodule
// RUN: %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M %t/import.swift \
// RUN:   -I %t/modules
// RUN: %{python} %t/encode.py %t/import.swift %t/import.data
// RUN: llvm-cas make-node --cas %t/cas --data %t/import.data @%t/schema.casid > %t/import.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/root.txt @%t/import.casid @%t/exclusions.casid > %t/import-root.casid
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -I %t/modules -fgc-slice-root @%t/import-root.casid -cache-compile-job -cas-path %t/cas 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=NO-MODULE
// NO-MODULE: error: no such module 'Foo'

// A root that isn't a slice is diagnosed.
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -fgc-slice-root @%t/tree.casid -cache-compile-job -cas-path %t/cas 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=NOT-A-SLICE
// NOT-A-SLICE: error: CAS error encountered during loading the slice: malformed slice root: not a slice root object

//--- schema.txt
swiftsyntax.cas.v3
object-kinds sourceFile
trivia included
bodies inline
objects-in-bodies no

//--- a.swift.txt
public func fromSlice() {}

//--- import.swift
import Foo
public func fromSlice() { fromFoo() }

//--- Foo.swift
public func fromFoo() {}

//--- elsewhere.swift
func elsewhere() {}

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

//--- two-files.txt
fgc.slice.v2
file a.swift
ref
end
file b.swift
ref
end
exclusions
