// RUN: %target-swift-emit-silgen -parse-as-library -module-name M %s | %FileCheck %s --check-prefix=DELAYED
// RUN: %target-swift-emit-silgen -parse-as-library -module-name M %s -Xllvm -swift-silgen-emit-delayed-eagerly | %FileCheck %s --check-prefix=EAGER

// The implicit members of a private type are emitted only when used, unless
// delayed functions are emitted eagerly.

private struct S {
  var x: Int
}

// DELAYED-NOT: sil private {{.*}}@$s1M1S{{.*}}V1xADSi_tcfC
// DELAYED-NOT: sil private {{.*}}@$s1M1S{{.*}}V1xSivM

// EAGER-DAG: sil private [ossa] @$s1M1S{{.*}}V1xADSi_tcfC : $@convention(method) (Int, @thin S.Type) -> S
// EAGER-DAG: sil private [transparent] [ossa] @$s1M1S{{.*}}V1xSivM : $@yield_once @convention(method) (@inout S) -> @yields @inout Int

public func use() -> Int { 0 }
