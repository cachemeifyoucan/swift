// A slice's tree file whose declarations without bodies are interfaces (the
// root's `interface`): the slice left their bodies out, so the file is a
// SourceInterface file, and the compile emits only what has a body. Here the
// tree of
//
//   public func fromTree() -> Builtin.Int64 { helper() }
//   func helper() -> Builtin.Int64
//
// is stored by hand, as SwiftSyntaxCAS stored it with the default policy.

// REQUIRES: swift_feature_ParserASTGen

// RUN: %empty-directory(%t)
// RUN: split-file %s %t
// RUN: %{python} %t/objects.py %t
// RUN: llvm-cas make-blob --cas %t/cas --data %t/schema.data > %t/schema.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/call.data @%t/schema.casid > %t/call.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/function.data @%t/schema.casid @%t/call.casid > %t/function.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/helper.data @%t/schema.casid > %t/helper.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/file.data @%t/schema.casid @%t/function.casid @%t/helper.casid > %t/file.casid
// RUN: llvm-cas make-blob --cas %t/cas --data %t/exclusions.data > %t/exclusions.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/root.data @%t/file.casid @%t/exclusions.casid > %t/root.casid
// RUN: llvm-cas make-node --cas %t/cas --data %t/root-not-interface.data @%t/file.casid @%t/exclusions.casid > %t/root-not-interface.casid

// `helper` is an interface: declared, not defined.
// RUN: %target-swift-frontend -emit-silgen -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/root.casid -cache-compile-job \
// RUN:   -cas-path %t/cas -o - | %FileCheck %s
// CHECK: sil [ossa] @$s1M8fromTreeBi64_yF :
// CHECK: function_ref @$s1M6helperBi64_yF
// CHECK: sil hidden_external @$s1M6helperBi64_yF : $@convention(thin) () -> Builtin.Int64
// CHECK-NOT: sil hidden [ossa] @$s1M6helperBi64_yF

// Without `interface`, a function without a body is an error, as in any
// source file.
// RUN: not %target-swift-frontend -typecheck -parse-stdlib -parse-as-library -module-name M /fgc-slice/a.swift \
// RUN:   -enable-experimental-feature ParserASTGen -fgc-slice-root @%t/root-not-interface.casid -cache-compile-job \
// RUN:   -cas-path %t/cas 2>&1 | %FileCheck %s --check-prefix=NO-BODY
// NO-BODY: error: {{.*}}body

//--- objects.py
# The objects' data, as SwiftSyntaxCAS encoded them.
import os
import sys

objects = {
    "schema": b"swiftsyntax.cas.v3\n"
              b"object-kinds codeBlockItem,memberBlockItem,sourceFile\n"
              b"trivia included\n"
              b"bodies inline\n"
              b"objects-in-bodies yes\n",
    # `helper()`, the body's code block item.
    "call": bytes.fromhex(
        "0135050201710daa0801460708020e0668656c706572121401a40100522a010a0101be0100"),
    # `public func fromTree() -> Builtin.Int64 { <call> }`, a code block item.
    "function": bytes.fromhex(
        "01350502017211aa880001120001410101014205024211067075626c6963010a0142110466756e63010a01020e0866"
        "726f6d5472656501770982000174072a1214017500522a010a0101e701050a5200010a0101b5010b8a000188010708"
        "020e074275696c74696e1217420e05496e743634010a010136072a5213010a0101340101031229"),
    # `func helper() -> Builtin.Int64`, without a body.
    "helper": bytes.fromhex(
        "01350502017211aa080001120001410062110466756e63010801010a01020e0668656c70657201770982000174072a"
        "1214017500522a010a0101e701050a5200010a0101b5010b8a000188010708020e074275696c74696e1217020e0549"
        "6e743634"),
    # The source file: <function>, <helper>, then the end of the file.
    "file": bytes.fromhex(
        "01f0010728013402030303320a010801"),
    "exclusions": b"",
    "root": b"fgc.slice.v3\nfile a.swift\ntree\ninterface\nend\nexclusions\n",
    "root-not-interface": b"fgc.slice.v3\nfile a.swift\ntree\nend\nexclusions\n",
}
for name, data in objects.items():
    with open(os.path.join(sys.argv[1], name + ".data"), "wb") as f:
        f.write(data)
