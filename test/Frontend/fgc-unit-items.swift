// In a grouped slice compile, each unit may read only what its own slice
// has: given the slice's item table (-swift-fgc-unit-items), a unit that
// reads a declaration only another unit's slice has is an error.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t

// `user` reads `helper` (line 2), which only `other`'s slice has.
// RUN: not %target-swift-frontend -typecheck -parse-as-library -module-name M %t/a.swift \
// RUN:   -Xllvm -swift-fgc-record-declarations -Xllvm -swift-fgc-unit-items=%t/items.txt \
// RUN:   -dump-function-body-references %t/refs.json 2>&1 | %FileCheck %s
// CHECK: error: the body of '$s1M4useryS2iF' reads global function 'helper(_:)' (a.swift:2), which isn't in its own slice
// CHECK-NOT: error: the body of '$s1M5otheryS2iF'

// With `helper` in its slice too, nothing.
// RUN: %target-swift-frontend -typecheck -parse-as-library -module-name M %t/a.swift \
// RUN:   -Xllvm -swift-fgc-record-declarations -Xllvm -swift-fgc-unit-items=%t/both.txt \
// RUN:   -dump-function-body-references %t/refs.json

// The check needs the reads.
// RUN: not %target-swift-frontend -typecheck -parse-as-library -module-name M %t/a.swift \
// RUN:   -Xllvm -swift-fgc-unit-items=%t/items.txt \
// RUN:   -dump-function-body-references %t/refs.json 2>&1 | %FileCheck %s --check-prefix=NO-READS
// NO-READS: error: unit item table '{{.*}}items.txt': needs -swift-fgc-record-declarations

//--- a.swift
struct Box { var value: Int }
func helper(_ x: Int) -> Int { x }
func user(_ x: Int) -> Int { helper(x) }
func other(_ x: Int) -> Int { helper(x) + Box(value: x).value }

//--- items.txt
item a.swift 1 1
item a.swift 2 2
item a.swift 3 3
item a.swift 4 4
unit $s1M4useryS2iF 2
unit $s1M5otheryS2iF 0 1 3

//--- both.txt
item a.swift 1 1
item a.swift 2 2
item a.swift 3 3
item a.swift 4 4
unit $s1M4useryS2iF 1 2
unit $s1M5otheryS2iF 0 1 3
