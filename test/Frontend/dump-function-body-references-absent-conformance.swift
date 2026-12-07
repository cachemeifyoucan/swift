// A conformance lookup that finds none depends on all of the type's
// extensions: one declaring the conformance, in any file, changes the answer
// (here, which `pick` is called). The body records the type as a potential
// member, a type of the module or not, and, with
// -swift-fgc-record-declarations, reads the type's declaration and its
// extensions that declare conformances.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: %target-swift-frontend -typecheck -parse-as-library -module-name M %t/a.swift %t/b.swift \
// RUN:   -Xllvm -swift-fgc-record-declarations -dump-function-body-references %t/refs.json
// RUN: %{python} %t/refs.py %t/refs.json %t/a.swift %t/b.swift | %FileCheck %s

// CHECK-LABEL: useS(_:)
// CHECK-DAG: potentialMember M.S
// CHECK-DAG: read: struct S {}
// CHECK-DAG: read: extension S: CustomStringConvertible { var description: String { "" } }
// CHECK-LABEL: useInt(_:)
// CHECK-DAG: potentialMember Swift.Int
// CHECK-LABEL: plain(_:)
// CHECK-NOT: potentialMember
// CHECK: description.get

//--- a.swift
protocol Q {}
func pick<T>(_ x: T) -> Int { 0 }
func pick<T: Q>(_ x: T) -> Int { 1 }
struct S {}
func useS(_ s: S) -> Int { pick(s) }
func useInt(_ x: Int) -> Int { pick(x) }
func plain(_ x: Int) -> Int { x }

//--- b.swift
extension S: CustomStringConvertible { var description: String { "" } }

//--- refs.py
# Each function's potential members, and its reads as the line each read
# declaration is on.
import json
import sys

sources = {path.rsplit("/", 1)[-1]: open(path).read() for path in sys.argv[2:]}
for function in json.load(open(sys.argv[1]))["functions"]:
    print(function["name"])
    for ref in function["references"]:
        if ref["kind"] == "potentialMember":
            print("potentialMember " + ref["subject"]["module"] + "." + ref["subject"]["type"])
    for read in function.get("reads", []):
        source = sources[read["file"].rsplit("/", 1)[-1]]
        start = source.rfind("\n", 0, read["offset"]) + 1
        print("read: " + source[start:source.find("\n", read["offset"])])
print("end")
