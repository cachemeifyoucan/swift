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
import SwiftParser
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

// MARK: Storing a module's trees, for a build's planner

/// The objects of syntax trees the compiler stores in its CAS, by the
/// handles the compiler gives them.
private struct CompilerSyntaxObjectSink: SyntaxObjectSink {
  let context: UnsafeMutableRawPointer
  let storeObject:
    @convention(c) (
      UnsafeMutableRawPointer, UnsafePointer<UInt8>?, Int, UnsafePointer<UInt64>?, Int,
      UnsafeMutablePointer<UInt64>
    ) -> Bool

  struct Failure: Error {}

  func store(data: [UInt8], refs: [UInt64]) throws(Failure) -> UInt64 {
    var handle: UInt64 = 0
    let stored = data.withUnsafeBufferPointer { data in
      refs.withUnsafeBufferPointer { refs in
        storeObject(context, data.baseAddress, data.count, refs.baseAddress, refs.count, &handle)
      }
    }
    guard stored else { throw Failure() }
    return handle
  }
}

/// A file's interface: its tree without the bodies other files' compiles
/// don't need, as a `.swiftinterface` leaves them out. Kept: the bodies of
/// inlinable (`@inlinable`, `@_transparent`, `@_alwaysEmitIntoClient`)
/// declarations, and of those whose result type is opaque. An implicit
/// getter becomes `{ get }`. Nothing inside a body is visited: what is
/// declared there is the body's.
final class InterfaceRewriter: SyntaxRewriter {
  private(set) var leftOutBodies = 0

  init() {
    super.init(viewMode: .sourceAccurate)
  }

  private static let inlinable: Set<String> = ["inlinable", "_transparent", "_alwaysEmitIntoClient"]

  private static func isInlinable(_ attributes: AttributeListSyntax?) -> Bool {
    attributes?.contains {
      if case .attribute(let attribute) = $0 {
        return inlinable.contains(attribute.attributeName.trimmedDescription)
      }
      return false
    } ?? false
  }

  private static func hasOpaqueType(_ type: TypeSyntax?) -> Bool {
    type?.tokens(viewMode: .sourceAccurate).contains { $0.tokenKind == .keyword(.some) } ?? false
  }

  /// Whether the body of a declaration with these attributes and result
  /// type is needed by other files' compiles.
  private static func keepsBody(_ attributes: AttributeListSyntax?, _ resultType: TypeSyntax? = nil) -> Bool {
    isInlinable(attributes) || hasOpaqueType(resultType)
  }

  override func visit(_ node: FunctionDeclSyntax) -> DeclSyntax {
    guard node.body != nil, !Self.keepsBody(node.attributes, node.signature.returnClause?.type) else {
      return DeclSyntax(node)
    }
    leftOutBodies += 1
    return DeclSyntax(node.with(\.body, nil))
  }

  override func visit(_ node: InitializerDeclSyntax) -> DeclSyntax {
    guard node.body != nil, !Self.keepsBody(node.attributes) else { return DeclSyntax(node) }
    leftOutBodies += 1
    return DeclSyntax(node.with(\.body, nil))
  }

  override func visit(_ node: DeinitializerDeclSyntax) -> DeclSyntax {
    guard node.body != nil, !Self.keepsBody(node.attributes) else { return DeclSyntax(node) }
    leftOutBodies += 1
    return DeclSyntax(node.with(\.body, nil))
  }

  override func visit(_ node: VariableDeclSyntax) -> DeclSyntax {
    let types = node.bindings.compactMap { $0.typeAnnotation?.type }
    if Self.isInlinable(node.attributes) || types.contains(where: Self.hasOpaqueType) {
      return DeclSyntax(node)
    }
    var bindings: [PatternBindingSyntax] = []
    var changed = false
    for binding in node.bindings {
      if let block = binding.accessorBlock, let stripped = stripped(block) {
        bindings.append(binding.with(\.accessorBlock, stripped))
        changed = true
      } else {
        bindings.append(binding)
      }
    }
    guard changed else { return DeclSyntax(node) }
    return DeclSyntax(node.with(\.bindings, PatternBindingListSyntax(bindings)))
  }

  override func visit(_ node: SubscriptDeclSyntax) -> DeclSyntax {
    guard !Self.keepsBody(node.attributes, node.returnClause.type), let block = node.accessorBlock,
      let stripped = stripped(block)
    else {
      return DeclSyntax(node)
    }
    return DeclSyntax(node.with(\.accessorBlock, stripped))
  }

  /// An accessor block without the bodies other files don't need, or nil if
  /// it keeps them all.
  private func stripped(_ block: AccessorBlockSyntax) -> AccessorBlockSyntax? {
    switch block.accessors {
    case .getter:
      // An implicit getter: `{ get }`.
      leftOutBodies += 1
      let getter = AccessorDeclSyntax(accessorSpecifier: .keyword(.get, leadingTrivia: .space, trailingTrivia: .space))
      return block.with(\.accessors, .accessors(AccessorDeclListSyntax([getter])))
    case .accessors(let accessors):
      var list: [AccessorDeclSyntax] = []
      var changed = false
      for accessor in accessors {
        // Observers stay: they make a stored property's setter what it is.
        let isObserver = [.keyword(.willSet), .keyword(.didSet)].contains(accessor.accessorSpecifier.tokenKind)
        if accessor.body != nil, !isObserver, !Self.isInlinable(accessor.attributes) {
          list.append(accessor.with(\.body, nil))
          leftOutBodies += 1
          changed = true
        } else {
          list.append(accessor)
        }
      }
      return changed ? block.with(\.accessors, .accessors(AccessorDeclListSyntax(list))) : nil
    }
  }
}

/// Parses `buffer` and stores its tree, and its interface tree (see
/// `InterfaceRewriter`), in the compiler's CAS: `storeObject` stores an
/// object and gives its handle. Returns false, with nothing stored, if the
/// file has top-level code (it has no interface); else the handles in
/// `tree` and `interface`.
@_cdecl("swift_ASTGen_storeSyntaxTrees")
public func storeSyntaxTrees(
  buffer: BridgedStringRef,
  objects: UnsafeMutableRawPointer,
  storeObject:
    @convention(c) (
      UnsafeMutableRawPointer, UnsafePointer<UInt8>?, Int, UnsafePointer<UInt64>?, Int,
      UnsafeMutablePointer<UInt64>
    ) -> Bool,
  tree: UnsafeMutablePointer<UInt64>,
  interface: UnsafeMutablePointer<UInt64>
) -> Bool {
  let buffer = UnsafeBufferPointer(start: buffer.data, count: buffer.count)
  let file = Parser.parse(source: buffer)
  // Top-level code has no interface.
  if file.statements.contains(where: { !$0.item.is(DeclSyntax.self) }) {
    return false
  }
  let storer = SyntaxTreeStorer(sink: CompilerSyntaxObjectSink(context: objects, storeObject: storeObject))
  let rewriter = InterfaceRewriter()
  let interfaceFile = rewriter.rewrite(file, detach: true)
  do throws(CompilerSyntaxObjectSink.Failure) {
    tree.pointee = try storer.store(file)
    interface.pointee = try storer.store(interfaceFile)
  } catch {
    return false
  }
  return true
}
