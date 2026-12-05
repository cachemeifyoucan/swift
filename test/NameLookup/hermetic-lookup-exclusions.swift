// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: not %target-swift-frontend -typecheck %t/main.swift -Xllvm -swift-hermetic-lookup-exclusions=%t/exclusions.txt 2>&1 | %FileCheck %s
// RUN: %target-swift-frontend -typecheck %t/main.swift

// Member lookups have no source location.
// CHECK-DAG: main.swift:{{[0-9]+}}:3: error: lookup of 'print' can find declarations this hermetic compilation left out
// CHECK-DAG: error: lookup of 'describe' in 'Box' can find declarations this hermetic compilation left out
// CHECK-DAG: error: lookup of 'value' in 'Box.Inner' can find declarations this hermetic compilation left out
// CHECK-NOT: lookup of 'size'

// A hermetic compilation of a slice of a module: the planner lists the names
// whose declarations the slice left out, and looking them up is an error
// rather than silently finding something else, such as an imported
// declaration.

//--- exclusions.txt
topLevel print
member Box describe
member Box.Inner value

//--- main.swift
struct Box {
  struct Inner {
    var value: Int { 0 }
  }

  func describe() -> String { "" }

  func size() -> Int {
    // `describe` is looked up as a member of `Box` first.
    _ = describe()
    return 1
  }
}

func use(_ box: Box, _ inner: Box.Inner) -> Int {
  // `print` would be found in the standard library.
  print(box.size())
  return inner.value
}

// Names that aren't excluded resolve as usual.
func fine(_ box: Box) -> Int { box.size() }
