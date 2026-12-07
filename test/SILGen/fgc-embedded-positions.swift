// Every position SILGen puts in code goes through one choke point, which
// records it for the function's references dump, and, given a position table
// (-swift-fgc-position-table), checks that the slice gives it: code in a
// unit's region whose position is canonical can't embed a position.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t

// RUN: not %target-swift-frontend -emit-silgen -parse-as-library -module-name M %t/a.swift \
// RUN:   -Xllvm -swift-fgc-position-table=%t/table.txt -o /dev/null 2>&1 | %FileCheck %s --check-prefix=STRICT
// STRICT-DAG: error: the code of '@$s1M9canonicalyS2iSgF' embeds its position (#file), but its slice doesn't give it one
// STRICT-DAG: error: the code of '@$s1M9canonicalyS2iSgF' embeds its position (#line), but its slice doesn't give it one
// STRICT-DAG: error: the code of '@$s1M9canonicalyS2iSgF' embeds its position (#column), but its slice doesn't give it one
// STRICT-NOT: error: the code of '@$s1M4real
// STRICT-NOT: error: the code of '@$s1M4stub

// The references dump records what SILGen embedded: a function with neither
// a trap nor a literal embeds nothing.
// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M %t/a.swift \
// RUN:   -dump-function-body-references %t/refs.json -o /dev/null
// RUN: %FileCheck %s --check-prefix=DUMP < %t/refs.json
// DUMP-LABEL: "name": "canonical(_:)",
// DUMP: "embedsPosition": [
// DUMP-NEXT: "#column",
// DUMP-NEXT: "#file",
// DUMP-NEXT: "#line"
// DUMP-NEXT: ],
// DUMP-LABEL: "name": "lineLiteral()",
// DUMP: "embedsPosition": [
// DUMP-NEXT: "#line"
// DUMP-NEXT: ],
// DUMP-LABEL: "name": "plain(_:)",
// DUMP-NOT: "embedsPosition"
// DUMP: "references"

//--- a.swift
#sourceLocation(file: "a.swift", line: 1)
public func canonical(_ x: Int?) -> Int { x! }
#sourceLocation()
#sourceLocation(file: "a.swift", line: 40)
public func real(_ x: Int?) -> Int { x! }
#sourceLocation()
public func stub(_ x: Int?) -> Int { x! }
public func lineLiteral() -> Int { return #line }
public func plain(_ x: Int) -> Int { x + 1 }

//--- table.txt
a.swift 2 2 canonical
a.swift 5 5 real
