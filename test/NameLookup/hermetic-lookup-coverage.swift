// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: not %target-swift-frontend -typecheck %t/main.swift %t/other.swift \
// RUN:   -Xllvm -swift-hermetic-lookup-exclusions=%t/coverage.txt 2>&1 | %FileCheck %s
// RUN: %target-swift-frontend -typecheck %t/main.swift %t/other.swift \
// RUN:   -Xllvm -swift-hermetic-lookup-exclusions=%t/complete.txt

// A hermetic compilation of a view of a module, with the lookups it's
// complete for (`coverage`) in place of the names it left out: then the list
// depends only on what the view has, and a lookup of anything else in the
// module is an error. Member lookups have no source location.

// CHECK-DAG: main.swift:{{[0-9]+}}:3: error: lookup of 'print' can find declarations this hermetic compilation left out
// CHECK-DAG: error: lookup of 'size' in 'Box' can find declarations this hermetic compilation left out
// A type nested in an extension is named by the extended type.
// CHECK-DAG: error: lookup of 'value' in 'Outer.Inner' can find declarations this hermetic compilation left out
// CHECK-NOT: lookup of 'describe'
// CHECK-NOT: lookup of 'use'
// CHECK-NOT: lookup of 'self'

//--- coverage.txt
coverage
top Box
top Outer
top Int
top String
top use
top box
top inner
top StringLiteralType
top IntegerLiteralType
top FloatLiteralType
top BooleanLiteralType
top ExtendedGraphemeClusterType
top UnicodeScalarType
members describe
members count
members init
members deinit
members Inner
members String
members Int

//--- complete.txt
coverage
top Box
top Outer
top Int
top String
top use
top box
top inner
top StringLiteralType
top IntegerLiteralType
top FloatLiteralType
top BooleanLiteralType
top ExtendedGraphemeClusterType
top UnicodeScalarType
members describe
members count
members init
members deinit
members Inner
members String
members Int
top print
members size
member Outer.Inner value

//--- main.swift
func use(_ box: Box, _ inner: Outer.Inner) -> Int {
  _ = box.describe()
  print(box.size())
  return inner.value
}

//--- other.swift
struct Box {
  func describe() -> String { "" }
  func size() -> Int { self.describe().count }
}

struct Outer {}

extension Outer {
  struct Inner {
    var value: Int { 0 }
  }
}
