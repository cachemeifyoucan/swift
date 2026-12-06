// RUN: %target-swift-frontend -emit-ir -parse-as-library -module-name M -primary-file %s %S/Inputs/emit-private-eagerly-other.swift | %FileCheck %s --check-prefix=LAZY
// RUN: %target-swift-frontend -emit-ir -parse-as-library -module-name M -primary-file %s %S/Inputs/emit-private-eagerly-other.swift -Xllvm -swift-irgen-emit-private-eagerly | %FileCheck %s --check-prefix=EAGER

// The default argument generator of a private function is emitted only when
// a caller in the file uses it, unless private functions are emitted eagerly.

struct S {
  private func f(_ x: Int = 42) -> Int { x }
  func g() -> Int { 0 }
}

// LAZY-NOT: define {{.*}} @"$s1M1SV1f{{.*}}fA_"
// EAGER: define internal swiftcc i64 @"$s1M1SV1f{{.*}}fA_"()
