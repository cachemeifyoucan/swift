// With -swift-fgc-ir-beside-object, a job that writes an object also writes
// the LLVM bitcode it generated code from, beside it: the module -emit-bc
// writes, and code generation from it gives the same object.

// RUN: %empty-directory(%t)
// RUN: %target-swift-frontend -c %s -parse-as-library -module-name M -o %t/a.o \
// RUN:   -Xllvm -swift-fgc-ir-beside-object
// RUN: %llvm-dis %t/a.bc -o - | %FileCheck %s
// RUN: %target-swift-frontend -c %t/a.bc -parse-as-library -module-name M -o %t/from-bc.o
// RUN: cmp %t/a.o %t/from-bc.o

// Without it, only the object.
// RUN: %empty-directory(%t/plain)
// RUN: %target-swift-frontend -c %s -parse-as-library -module-name M -o %t/plain/a.o
// RUN: not ls %t/plain/a.bc

// CHECK: define {{.*}}@"$s1M6doubleyS2iF"
public func double(_ x: Int) -> Int { x * 2 }
