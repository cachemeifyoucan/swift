// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: %target-swift-frontend -emit-module -module-name Fragile -o %t/Fragile.swiftmodule %t/Lib.swift
// RUN: %target-swift-frontend -emit-module -enable-library-evolution -module-name Resilient -o %t/Resilient.swiftmodule %t/Lib.swift
// RUN: %target-swift-frontend -emit-silgen -I %t -module-name Client %t/Client.swift -dump-function-body-references %t/refs.json -o /dev/null
// RUN: %FileCheck %s < %t/refs.json

// The layout of a type of a module that isn't resilient is part of what a
// body's code depends on; a resilient module's types are handled through their
// metadata.

//--- Lib.swift
public struct Point {
  public var x: Int
  public init(x: Int) { self.x = x }
}

//--- Client.swift
import Fragile
import Resilient

public func fragile(_ p: Fragile.Point) -> Int { p.x }
public func resilient(_ p: Resilient.Point) -> Int { p.x }

// CHECK-LABEL: "name": "fragile(_:)",
// CHECK: "kind": "layout",
// CHECK-NEXT: "subject": {
// CHECK-NEXT: "module": "Fragile",
// CHECK-NEXT: "type": "Point"
// CHECK-LABEL: "name": "resilient(_:)",
// CHECK-NOT: "kind": "layout"
