// RUN: %empty-directory(%t)
// RUN: %target-swift-frontend -typecheck -module-name Refs %s -dump-function-body-references %t/refs.json
// RUN: %FileCheck %s < %t/refs.json
// RUN: not grep '"kind": "layout"' %t/refs.json

// When SIL is generated, the types of this module each body's SIL uses are
// recorded too.
// RUN: %target-swift-frontend -emit-silgen -module-name Refs %s -dump-function-body-references %t/refs-sil.json -o /dev/null
// RUN: %FileCheck --check-prefix=SIL %s < %t/refs-sil.json

// SIL-LABEL: "name": "tripled.get",
// SIL: "kind": "layout",
// SIL-NEXT: "subject": {
// SIL-NEXT: "module": "Refs",
// SIL-NEXT: "type": "Box",
// SIL-LABEL: "name": "user(_:)",
// SIL: "kind": "layout",
// SIL-NEXT: "subject": {
// SIL-NEXT: "module": "Refs",
// SIL-NEXT: "type": "Box",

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

func checked(_ x: Int) -> Int {
  precondition(x > 0)
  return x
}

func unwrapped(_ x: Int?) -> Int {
  x!
}

func user(_ box: Box) -> Int {
  helper(box.value) + box.tripled
}

// CHECK-LABEL: "name": "tripled.get",
// CHECK-NEXT: "kind": "Accessor",
// CHECK-NEXT: "context": "Box",
// CHECK: "silNames": [
// CHECK-NEXT: "$s4Refs3BoxV7tripledSivg"
// CHECK: "name": "IntegerLiteralType"
// CHECK: "name": "value",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Refs",
// CHECK-NEXT: "type": "Box",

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

// A body whose code contains positions, here through precondition's
// caller-side default arguments, says so.
// CHECK-LABEL: "name": "checked(_:)",
// CHECK: "embedsPosition": [
// CHECK-DAG: "#file"
// CHECK-DAG: "#line"
// CHECK: "references"

// So does one whose code traps with its position, as a force unwrap does.
// CHECK-LABEL: "name": "unwrapped(_:)",
// CHECK: "embedsPosition": [
// CHECK-DAG: "#file"
// CHECK-DAG: "#line"
// CHECK-DAG: "#column"
// CHECK: "references"

// Member lookups are recorded for the type and for the extension the member
// was found in. (References are sorted: top-level ones first.)
// CHECK-LABEL: "name": "user(_:)",
// CHECK-NEXT: "kind": "Func",
// CHECK: "mangled": "$s4Refs4userySiAA3BoxVF",
// CHECK: "name": "helper"{{$}}
// CHECK: "name": "tripled",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Refs",
// CHECK-NEXT: "type": "Box",
// CHECK: "name": "tripled",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Refs",
// CHECK-NEXT: "type": "Box",
// CHECK: "extension": {

// The lookups in the bodies of a local type's members, which are checked by
// requests of their own, are the enclosing function's.
// CHECK-LABEL: "name": "withLocalType()",
// CHECK: "name": "plus",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Refs",
// CHECK-NEXT: "type": "Spec"
struct Spec {
  static var plus: Spec { Spec() }
}

func withLocalType() -> Spec {
  enum Kind {
    case plus
    var spec: Spec {
      switch self {
      case .plus: .plus
      }
    }
  }
  return Kind.plus.spec
}
