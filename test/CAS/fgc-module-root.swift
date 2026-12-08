// Fine-grained caching from a module root: with
// -scan-dependencies-fgc-module-root, the scan stores the main module's files
// as syntax trees and interface trees, and gives its compiles the module root
// (-fgc-module-root) in place of the files. A primary file is its tree, every
// other file its interface, and the primary's key covers only those: editing
// a body in one file misses that file's compile only.

// REQUIRES: swift_feature_ParserASTGen

// RUN: %empty-directory(%t)
// RUN: split-file %s %t

// RUN: %target-swift-frontend -scan-dependencies -module-name Test -parse-stdlib -parse-as-library \
// RUN:   -disable-implicit-string-processing-module-import -disable-implicit-concurrency-module-import \
// RUN:   %t/a.swift %t/b.swift -o %t/deps.json -cache-compile-job -cas-path %t/cas \
// RUN:   -scan-dependencies-fgc-module-root
// RUN: %{python} %S/Inputs/BuildCommandExtractor.py %t/deps.json Test > %t/Test.cmd
// RUN: %FileCheck %s --check-prefix=CMD < %t/Test.cmd
// CMD: "-fgc-module-root"
// CMD: "ParserASTGen"

// RUN: %target-swift-frontend -c -primary-file %t/a.swift %t/b.swift @%t/Test.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/a.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=A-MISS
// RUN: %target-swift-frontend -c %t/a.swift -primary-file %t/b.swift @%t/Test.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/b.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=B-MISS
// A-MISS: remark: cache miss for input file '{{.*}}a.swift'
// B-MISS: remark: cache miss for input file '{{.*}}b.swift'
// RUN: %llvm-nm %t/a.o | %FileCheck %s --check-prefix=A-SYMBOLS
// A-SYMBOLS: T _$s4Test5fromAyyF
// A-SYMBOLS: U _$s4Test5fromByyF

// A body edit in b.swift, scanned again: a.swift's compile, which reads b.swift's
// interface, hits; b.swift's misses.
// RUN: cp %t/b-edited.swift %t/b.swift
// RUN: %target-swift-frontend -scan-dependencies -module-name Test -parse-stdlib -parse-as-library \
// RUN:   -disable-implicit-string-processing-module-import -disable-implicit-concurrency-module-import \
// RUN:   %t/a.swift %t/b.swift -o %t/deps2.json -cache-compile-job -cas-path %t/cas \
// RUN:   -scan-dependencies-fgc-module-root
// RUN: %{python} %S/Inputs/BuildCommandExtractor.py %t/deps2.json Test > %t/Test2.cmd
// RUN: not diff %t/Test.cmd %t/Test2.cmd
// RUN: %target-swift-frontend -c -primary-file %t/a.swift %t/b.swift @%t/Test2.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/a.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=A-HIT
// RUN: %target-swift-frontend -c %t/a.swift -primary-file %t/b.swift @%t/Test2.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/b.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=B-MISS
// A-HIT: remark: replay output file '{{.*}}a.o'

// A file that isn't in the module root is an error.
// RUN: not %target-swift-frontend -c -primary-file %t/a.swift %t/c.swift @%t/Test2.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/a.o 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=NOT-IN-ROOT
// NOT-IN-ROOT: error: input '{{.*}}c.swift' isn't a file of the module root

//--- a.swift
public func fromA() { fromB() }

//--- b.swift
func fromB() {}

//--- b-edited.swift
func fromB() { fromB() }

//--- c.swift
func fromC() {}
