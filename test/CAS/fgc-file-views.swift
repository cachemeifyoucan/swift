// Fine-grained caching from each file's view of its module: with
// -scan-dependencies-fgc-file-views, the scan also stores each file's view,
// narrowed to what the file can see (its tree, and of the other files the
// declarations its names can find, as interfaces). A compile of one primary
// file reads only its view, checked by the lookup check against what the
// view is complete for, and its key covers only the view: a declaration the
// file can't see changes nothing for it.

// REQUIRES: swift_feature_ParserASTGen

// RUN: %empty-directory(%t)
// RUN: split-file %s %t

// RUN: %target-swift-frontend -scan-dependencies -module-name Test -parse-stdlib -parse-as-library \
// RUN:   -disable-implicit-string-processing-module-import -disable-implicit-concurrency-module-import \
// RUN:   %t/a.swift %t/b.swift -o %t/deps.json -cache-compile-job -cas-path %t/cas \
// RUN:   -scan-dependencies-fgc-file-views
// RUN: %{python} %S/Inputs/BuildCommandExtractor.py %t/deps.json Test > %t/Test.cmd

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

// The scan remembers the module's plan beside the CAS.
// RUN: ls %t/cas/fgc-plans/Test.plan

// A new function in b.swift, which a.swift can't see: a.swift's compile hits.
// The scan plans b.swift's view again, and keeps a.swift's (checked: with
// FGC_PLANNER_VERIFY, it plans every view and compares).
// RUN: cp %t/b-new-function.swift %t/b.swift
// RUN: env FGC_PLANNER_VERIFY=1 %target-swift-frontend -scan-dependencies -module-name Test -parse-stdlib \
// RUN:   -parse-as-library -disable-implicit-string-processing-module-import \
// RUN:   -disable-implicit-concurrency-module-import %t/a.swift %t/b.swift -o %t/deps2.json \
// RUN:   -cache-compile-job -cas-path %t/cas -scan-dependencies-fgc-file-views 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=KEPT
// KEPT: fgc scan: views planned and stored at {{.*}} 1 views kept from the last plan, 0 of them changed
// RUN: %{python} %S/Inputs/BuildCommandExtractor.py %t/deps2.json Test > %t/Test2.cmd
// RUN: %target-swift-frontend -c -primary-file %t/a.swift %t/b.swift @%t/Test2.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/a.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=A-HIT
// RUN: %target-swift-frontend -c %t/a.swift -primary-file %t/b.swift @%t/Test2.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/b.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=B-MISS
// A-HIT: remark: replay output file '{{.*}}a.o'

// A defaulted parameter of the function a.swift calls: it misses, and the
// scan plans both views again.
// RUN: cp %t/b-parameter.swift %t/b.swift
// RUN: env FGC_PLANNER_VERIFY=1 %target-swift-frontend -scan-dependencies -module-name Test -parse-stdlib \
// RUN:   -parse-as-library -disable-implicit-string-processing-module-import \
// RUN:   -disable-implicit-concurrency-module-import %t/a.swift %t/b.swift -o %t/deps3.json \
// RUN:   -cache-compile-job -cas-path %t/cas -scan-dependencies-fgc-file-views 2>&1 \
// RUN:   | %FileCheck %s --check-prefix=PLANNED
// PLANNED: fgc scan: views planned and stored at {{.*}} 0 views kept from the last plan, 0 of them changed
// RUN: %{python} %S/Inputs/BuildCommandExtractor.py %t/deps3.json Test > %t/Test3.cmd
// RUN: %target-swift-frontend -c -primary-file %t/a.swift %t/b.swift @%t/Test3.cmd -module-name Test \
// RUN:   -parse-stdlib -parse-as-library -cache-compile-job -cas-path %t/cas -o %t/a.o \
// RUN:   -Rcache-compile-job 2>&1 | %FileCheck %s --check-prefix=A-MISS
// RUN: %llvm-nm %t/a.o | %FileCheck %s --check-prefix=A-SYMBOLS-PARAMETER
// A-SYMBOLS-PARAMETER: U _$s4Test5fromB5extra{{.*}}F

//--- a.swift
public func fromA() { fromB() }

//--- b.swift
func fromB() {}

//--- b-new-function.swift
func fromB() {}
func unseen() {}

//--- b-parameter.swift
struct Extra {}
func fromB(extra: Extra = Extra()) {}
