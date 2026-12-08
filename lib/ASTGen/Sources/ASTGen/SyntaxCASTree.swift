//===--- SyntaxCASTree.swift ----------------------------------------------===//
//
// This source file is part of the Swift.org open source project
//
// Copyright (c) 2026 Apple Inc. and the Swift project authors
// Licensed under Apache License v2.0 with Runtime Library Exception
//
// See https://swift.org/LICENSE.txt for license information
// See https://swift.org/CONTRIBUTORS.txt for the list of Swift project authors
//
//===----------------------------------------------------------------------===//

import ASTBridging
import BasicBridging
@_spi(RawSyntax) import SwiftSyntax
import SwiftSyntaxCAS

/// An object of a syntax tree in the compiler's CAS.
private struct CompilerSyntaxObject: SyntaxObject {
  let unsafeData: UnsafeRawBufferPointer
  let refs: [UInt64]

  var refCount: Int { refs.count }

  func ref(at index: Int) -> UInt64 { refs[index] }
}

/// The objects of syntax trees in the compiler's CAS, by the handles the
/// compiler gives them.
private struct CompilerSyntaxObjects: SyntaxObjectSource {
  struct Failure: Error {
    var message: String
  }

  let context: UnsafeMutableRawPointer
  let loadObject:
    @convention(c) (
      UnsafeMutableRawPointer, UInt64, UnsafeMutablePointer<BridgedSyntaxCASObject>
    ) -> Bool

  func object(_ ref: UInt64) throws(Failure) -> CompilerSyntaxObject {
    var object = BridgedSyntaxCASObject(Data: nil, Size: 0, Refs: nil, NumRefs: 0)
    guard loadObject(context, ref, &object) else {
      throw Failure(message: "an object of the tree can't be loaded from the CAS")
    }
    return CompilerSyntaxObject(
      unsafeData: UnsafeRawBufferPointer(start: object.Data, count: object.Size),
      refs: Array(UnsafeBufferPointer(start: object.Refs, count: object.NumRefs))
    )
  }

  func malformed(_ reason: String, at ref: UInt64) -> Failure {
    Failure(message: "malformed syntax tree object: \(reason)")
  }

  func schemaMismatch(at ref: UInt64) -> Failure {
    Failure(message: "an object of the tree isn't a syntax tree this compiler reads (its schema)")
  }
}

/// A syntax tree loaded from the CAS, for the compiler to hold until it
/// makes the file's `ExportedSourceFile`.
private final class LoadedSyntaxTree {
  let tree: SourceFileSyntax

  init(_ tree: SourceFileSyntax) {
    self.tree = tree
  }
}

/// Loads a source file's syntax tree, stored in the CAS by SwiftSyntaxCAS,
/// and gives its text. The tree's policy is read from its root's schema.
///
/// The objects are trusted to be what SwiftSyntaxCAS stored: their encoding
/// isn't checked to be canonical, which only IDs need (the compile is keyed
/// by its root's ID either way). Decoding is still safe: bounds, kinds and
/// the schema are checked.
@_cdecl("swift_ASTGen_loadSyntaxTree")
public func loadSyntaxTree(
  objects: UnsafeMutableRawPointer,
  loadObject:
    @convention(c) (
      UnsafeMutableRawPointer, UInt64, UnsafeMutablePointer<BridgedSyntaxCASObject>
    ) -> Bool,
  root: UInt64,
  text: UnsafeMutablePointer<BridgedStringRef>,
  error: UnsafeMutablePointer<BridgedStringRef>
) -> UnsafeMutableRawPointer? {
  let source = CompilerSyntaxObjects(context: objects, loadObject: loadObject)
  let tree: SourceFileSyntax
  do throws(CompilerSyntaxObjects.Failure) {
    let loader = try SyntaxTreeLoader(source: source, policyOf: root, validates: false)
    guard let file = try loader.load(root).as(SourceFileSyntax.self) else {
      error.pointee = allocateBridgedString("the tree isn't a source file")
      return nil
    }
    tree = file
  } catch let failure {
    error.pointee = allocateBridgedString(failure.message)
    return nil
  }
  let bytes = tree.syntaxTextBytes
  let copy = UnsafeMutablePointer<UInt8>.allocate(capacity: bytes.count + 1)
  _ = UnsafeMutableBufferPointer(start: copy, count: bytes.count).initialize(from: bytes)
  copy[bytes.count] = 0
  text.pointee = BridgedStringRef(data: copy, count: bytes.count)
  return Unmanaged.passRetained(LoadedSyntaxTree(tree)).toOpaque()
}

/// Builds the `ExportedSourceFile` of `buffer` from a loaded tree, instead
/// of parsing it: `buffer` must be the tree's text.
@_cdecl("swift_ASTGen_exportSyntaxTree")
public func exportSyntaxTree(
  loaded: UnsafeMutableRawPointer,
  buffer: BridgedStringRef,
  moduleName: BridgedStringRef,
  filename: BridgedStringRef
) -> UnsafeRawPointer? {
  let tree = Unmanaged<LoadedSyntaxTree>.fromOpaque(loaded).takeUnretainedValue().tree
  let buffer = UnsafeBufferPointer(start: buffer.data, count: buffer.count)
  // Source locations are offsets into `buffer`: it must be the tree's text.
  guard tree.totalLength.utf8Length == buffer.count, tree.syntaxTextBytes.elementsEqual(buffer) else {
    return nil
  }
  let exportedPtr = UnsafeMutablePointer<ExportedSourceFile>.allocate(capacity: 1)
  exportedPtr.initialize(
    to: .init(
      buffer: buffer,
      moduleName: String(bridged: moduleName),
      fileName: String(bridged: filename),
      syntax: Syntax(tree)
    )
  )
  return UnsafeRawPointer(exportedPtr)
}

@_cdecl("swift_ASTGen_destroySyntaxTree")
public func destroySyntaxTree(loaded: UnsafeMutableRawPointer) {
  Unmanaged<LoadedSyntaxTree>.fromOpaque(loaded).release()
}
