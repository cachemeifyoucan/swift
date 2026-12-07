// With -swift-fgc-record-declarations, lookups record the source declarations
// they find, and the references dump lists each function's: its read set.
// Overloads a lookup finds are read even when not chosen.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M %t/a.swift \
// RUN:   -Xllvm -swift-fgc-record-declarations -dump-function-body-references %t/refs.json -o /dev/null
// RUN: %{python} %t/reads.py %t/a.swift %t/refs.json | %FileCheck %s

// CHECK-LABEL: user(_:)
// CHECK-DAG: read: struct Box
// CHECK-DAG: read: var value
// CHECK-DAG: read: func helper(_ x: Int)
// CHECK-DAG: read: func helper(_ x: String)
// CHECK-LABEL: conformance(_:)
// CHECK-DAG: read: extension Box: P
// CHECK-DAG: read: func takesP
// CHECK-LABEL: untouched()
// CHECK-NOT: read:
// CHECK: end

// Without the option, nothing is recorded.
// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M %t/a.swift \
// RUN:   -dump-function-body-references %t/plain.json -o /dev/null
// RUN: not grep '"reads"' %t/plain.json

//--- a.swift
struct Box { var value: Int }
func helper(_ x: Int) -> Int { x }
func helper(_ x: String) -> String { x }
protocol P { func p() }
extension Box: P { func p() {} }
func user(_ b: Box) -> Int { helper(b.value) }
func takesP(_ p: some P) {}
func conformance(_ b: Box) { takesP(b) }
func untouched() -> Int { 1 }

//--- reads.py
# Each function's reads, as the start of the line each declaration is on
# (from its keyword), in the order of the dump.
import json
import sys

source = open(sys.argv[1]).read()
for function in json.load(open(sys.argv[2]))["functions"]:
    print(function["name"])
    for read in function.get("reads", []):
        start = source.rfind("\n", 0, read["offset"]) + 1
        line = source[start:source.find("\n", read["offset"])]
        # From the declaration's keyword: `var value` inside `struct Box`.
        for keyword in ("var ", "func ", "struct ", "extension ", "protocol "):
            at = line.rfind(keyword, 0, read["offset"] - start + 1)
            if at >= 0:
                line = line[at:]
                break
        print("read: " + line)
print("end")
