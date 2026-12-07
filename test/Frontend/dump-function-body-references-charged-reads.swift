// What resolving a type's or an extension's inheritance clause finds, for a
// conformance table, is that declaration's read: building the table is lazy,
// and charging it to whichever body first looks into the type would make an
// unrelated body read it. A body that reads the declaration (a conformance it
// declares, a member) reads them too.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: %target-swift-frontend -typecheck -parse-as-library -module-name M -primary-file %t/a.swift %t/b.swift \
// RUN:   -Xllvm -swift-fgc-record-declarations -dump-function-body-references %t/refs.json
// RUN: %{python} %t/reads.py %t/refs.json %t/a.swift %t/b.swift | %FileCheck %s

// `f` builds `Optional`'s table, for `nil`: it doesn't read `P`.
// CHECK-LABEL: f(_:)
// CHECK-NOT: read: protocol P
// CHECK-LABEL: usesConformance(_:)
// CHECK-DAG: read: extension Optional: P where Wrapped: P {}
// CHECK-DAG: read: protocol P {}
// CHECK-LABEL: usesMember(_:)
// CHECK-DAG: var tag: Int { 0 }
// CHECK-DAG: read: protocol P {}
// CHECK: end

//--- a.swift
func f(_ x: Int) -> Int? { x > 0 ? x : nil }
struct W: P {}
func usesConformance(_ w: W?) -> Int { takesP(w) }
func usesMember(_ w: W?) -> Int { w.tag }

//--- b.swift
protocol P {}
extension Optional: P where Wrapped: P {}
func takesP(_ p: some P) -> Int { 0 }
extension Optional where Wrapped: P {
  var tag: Int { 0 }
}

//--- reads.py
# Each function's reads, as the line each read declaration is on.
import json
import sys

sources = {path.rsplit("/", 1)[-1]: open(path).read() for path in sys.argv[2:]}
for function in json.load(open(sys.argv[1]))["functions"]:
    print(function["name"])
    for read in function.get("reads", []):
        source = sources[read["file"].rsplit("/", 1)[-1]]
        start = source.rfind("\n", 0, read["offset"]) + 1
        print("read: " + source[start:source.find("\n", read["offset"])])
print("end")
