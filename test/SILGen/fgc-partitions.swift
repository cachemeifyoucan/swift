// Compiling a module in partitions: a partition's compile emits only its
// units (-swift-fgc-emit-units), from any file; a file's type-level compile
// leaves its units out (-swift-fgc-exclude-units). In either, private
// declarations get hidden linkage, and a unit's code doesn't depend on what
// else its partition holds: it inlines no other unit's body.

// RUN: %empty-directory(%t)
// RUN: split-file %s %t

// A partition with `user` (a.swift) and `other` (b.swift), compiled with
// b.swift as its primary file.
// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M %t/a.swift -primary-file %t/b.swift \
// RUN:   -Xllvm -swift-fgc-emit-units=%t/partition.txt -o - | %FileCheck %s --check-prefix=PART
// PART-DAG: sil hidden [ossa] @$s1M4useryS2iF :
// PART-DAG: sil hidden [ossa] @$s1M5otheryS2iF :
// PART-DAG: sil hidden_external [transparent] @$s1M5twiceyS2iF :
// PART-DAG: sil hidden_external @$s1M6helper33_{{.*}}LLyS2iF :
// PART-NOT: sil {{.*}}@$s1M1SV1xSivg :

// The same partition with no primary file: every file is an input, and the
// partition's units are emitted in the module's context. Its code is the
// same as with a primary file.
// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M %t/a.swift %t/b.swift \
// RUN:   -Xllvm -swift-fgc-emit-units=%t/partition.txt -o - | %FileCheck %s --check-prefix=PART
// RUN: %target-swift-frontend -emit-ir -parse-as-library -module-name M %t/a.swift -primary-file %t/b.swift \
// RUN:   -Xllvm -swift-fgc-emit-units=%t/partition.txt -o %t/anchored.ll
// RUN: %target-swift-frontend -emit-ir -parse-as-library -module-name M %t/a.swift %t/b.swift \
// RUN:   -Xllvm -swift-fgc-emit-units=%t/partition.txt -o %t/module.ll
// RUN: sed -n '/^define .*@"\$s1M4useryS2iF"/,/^}/p' %t/anchored.ll > %t/anchored-user.ll
// RUN: sed -n '/^define .*@"\$s1M4useryS2iF"/,/^}/p' %t/module.ll > %t/module-user.ll
// RUN: diff %t/anchored-user.ll %t/module-user.ll
// The internal unit `other` is defined, though nothing in the object uses it.
// RUN: %FileCheck %s --check-prefix=MODULE-IR < %t/module.ll
// MODULE-IR: define hidden swiftcc i64 @"$s1M5otheryS2iF"

// The module's type-level output compiled whole, with no primary file: it
// defines the conformance descriptors, and its records refer to them
// directly (a record can't go through the GOT).
// RUN: %target-swift-frontend -emit-ir -parse-as-library -module-name M %t/a.swift %t/b.swift \
// RUN:   -Xllvm -swift-fgc-exclude-units=%t/all.txt -o - | %FileCheck %s --check-prefix=TYPE-MODULE
// TYPE-MODULE: @"$s1M1SVAA1PAAMc" = {{.*}}constant
// TYPE-MODULE: @"$s1M1SVAA1PAAHc" = private constant i32 {{.*}}@"$s1M1SVAA1PAAMc"
// TYPE-MODULE-NOT: got.$s1M1SVAA1PAAMc

// With no primary file, a partition checks every file only as far as its
// units need, as a compile does its non-primary files: c.swift's
// conformance (what a slice keeps of one whose witness it left out) isn't
// checked, though checking the module whole fails.
// RUN: not %target-swift-frontend -typecheck -parse-as-library -module-name M %t/a.swift %t/b.swift %t/c.swift \
// RUN:   2>&1 | %FileCheck %s --check-prefix=WHOLE
// WHOLE: error: type 'Incomplete' does not conform to protocol 'Q'
// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M %t/a.swift %t/b.swift %t/c.swift \
// RUN:   -Xllvm -swift-fgc-emit-units=%t/partition.txt -o - | %FileCheck %s --check-prefix=PART

// The transparent `twice` (a unit of a.swift, not in the partition) isn't
// inlined into `user`, even though they share a file.
// RUN: %target-swift-frontend -emit-sil -parse-as-library -module-name M %t/a.swift -primary-file %t/b.swift \
// RUN:   -Xllvm -swift-fgc-emit-units=%t/user-only.txt -o - | %FileCheck %s --check-prefix=INLINE
// INLINE-LABEL: sil hidden @$s1M4useryS2iF :
// INLINE: function_ref @$s1M5twiceyS2iF
// INLINE: } // end sil function '$s1M4useryS2iF'

// a.swift's type-level output: its implicit accessors, not its units; the
// private helper (a unit) is left out, and private declarations are hidden.
// RUN: %target-swift-frontend -emit-silgen -parse-as-library -module-name M -primary-file %t/a.swift %t/b.swift \
// RUN:   -Xllvm -swift-fgc-exclude-units=%t/all.txt -o - | %FileCheck %s --check-prefix=TYPE
// TYPE-DAG: sil hidden [transparent] [ossa] @$s1M1SV1xSivg :
// TYPE-NOT: sil hidden [ossa] @$s1M4useryS2iF :
// TYPE-NOT: sil hidden [ossa] @$s1M6helper33_{{.*}}LLyS2iF :

//--- a.swift
protocol P {}
struct S: P { var x: Int }
private func helper(_ x: Int) -> Int { x + 1 }
@_transparent func twice(_ x: Int) -> Int { x * 2 }
func user(_ x: Int) -> Int { helper(twice(x)) + S(x: x).x }

//--- b.swift
func other(_ x: Int) -> Int { user(x) }

//--- c.swift
protocol Q { func required() }
struct Incomplete: Q {}

//--- partition.txt
$s1M4useryS2iF
$s1M5otheryS2iF

//--- user-only.txt
$s1M4useryS2iF

//--- all.txt
$s1M4useryS2iF
$s1M5otheryS2iF
$s1M5twiceyS2iF
$s1M6helper33_2A7498D4606CCC8B86CCF92D28534D8FLLyS2iF
