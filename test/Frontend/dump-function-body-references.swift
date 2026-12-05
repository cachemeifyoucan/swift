// RUN: %empty-directory(%t)
// RUN: %target-swift-frontend -typecheck -module-name Refs %s -dump-function-body-references %t/refs.json
// RUN: %FileCheck %s < %t/refs.json

// CHECK: "version": 1,
// CHECK: "module": "Refs",

struct Box {
  var value: Int
}

extension Box {
  var tripled: Int {
    get { value * 3 }
  }
}

func helper(_ x: Int) -> Int { x }

func two() -> Int { 2 }

func user(_ box: Box) -> Int {
  helper(box.value) + box.tripled
}

// CHECK-LABEL: "name": "tripled.get",
// CHECK-NEXT: "kind": "Accessor",
// CHECK-NEXT: "context": "Box",
// CHECK: "silNames": [
// CHECK-NEXT: "$s4Refs3BoxV7tripledSivg"
// CHECK: "name": "value",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Refs",
// CHECK-NEXT: "type": "Box",
// CHECK: "name": "IntegerLiteralType"

// A body that only uses its parameters depends only on its signature.
// CHECK-LABEL: "name": "helper(_:)",
// CHECK: "references": [
// CHECK-NEXT: {
// CHECK-NEXT: "kind": "topLevel",
// CHECK-NEXT: "name": "Int"
// CHECK-NEXT: }
// CHECK-NEXT: ]

// The default literal types are cached per file, but every body using a
// literal still records looking them up.
// CHECK-LABEL: "name": "two()",
// CHECK: "name": "IntegerLiteralType"

// Member lookups are recorded for the type and for the extension the member
// was found in.
// CHECK-LABEL: "name": "user(_:)",
// CHECK-NEXT: "kind": "Func",
// CHECK: "mangled": "$s4Refs4userySiAA3BoxVF",
// CHECK: "name": "tripled",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Refs",
// CHECK-NEXT: "type": "Box",
// CHECK: "name": "tripled",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Refs",
// CHECK-NEXT: "type": "Box",
// CHECK: "extension": {
// CHECK: "name": "helper"{{$}}
