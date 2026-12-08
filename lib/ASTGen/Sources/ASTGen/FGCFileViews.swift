//===--- FGCFileViews.swift -----------------------------------------------===//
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

import BasicBridging
import Dispatch
import FGCKeys
import FGCSlice
import Foundation
import SwiftParser
import SwiftSyntax
import SwiftSyntaxCAS

/// Stores the view of each of a module's files that its compile reads
/// (`FileViewPlanner`): the file's tree, and of the other files, the
/// declarations the file can see, as interfaces. Returns each view's handle
/// in `views`, or false if planning or storing failed.
///
/// A view is a root object:
///
///     fgc.file.view.v1
///     file <path>          then for each file of the view: its tree, the
///     tree                 root's next reference (the viewing file's whole,
///     lines <o> <l> ...    the others' declarations the file can see), with
///     interface            a line table where positions reach code, and
///     end                  `interface` if bodies were left out
///     coverage             the last reference: what the view is complete
///                          for, for the compiler's lookup check
///
/// A declaration the view has whole is its file's interface object, the same
/// in every view: only the files' and partly kept types' objects are a view's
/// own.
@_cdecl("swift_ASTGen_storeFGCFileViews")
public func storeFGCFileViews(
  module: BridgedStringRef,
  paths: UnsafePointer<BridgedStringRef>,
  buffers: UnsafePointer<BridgedStringRef>,
  count: Int,
  objects: UnsafeMutableRawPointer,
  storeObject:
    @convention(c) (
      UnsafeMutableRawPointer, UnsafePointer<UInt8>?, Int, UnsafePointer<UInt64>?, Int,
      UnsafeMutablePointer<UInt64>
    ) -> Bool,
  views: UnsafeMutablePointer<UInt64>
) -> Bool {
  let moduleName = String(bridged: module)
  let files: [(path: String, source: String)] = (0..<count).map {
    (String(bridged: paths[$0]), String(bridged: buffers[$0]))
  }

  // The views name files as the index does: name them as given.
  let givenPaths = Dictionary(
    files.map { (FileViewPlanner.standardizedPath($0.path), $0.path) }, uniquingKeysWith: { first, _ in first })

  // Planned and stored in parallel, each thread from its own trees (threads
  // sharing trees contend on their arenas' reference counts), with its own
  // storer: `storeObject` is thread-safe.
  let started = ContinuousClock.now
  let workers = max(1, min(8, count))
  let failed = UnsafeMutableBufferPointer<Bool>.allocate(capacity: workers)
  failed.initialize(repeating: false)
  defer { failed.deallocate() }
  nonisolated(unsafe) let failures = failed
  nonisolated(unsafe) let out = views
  DispatchQueue.concurrentPerform(iterations: workers) { worker in
    let index = SourceIndex(
      mainModule: moduleName,
      parsedFiles: files.map { ($0.path, $0.source, Parser.parse(source: $0.source)) })
    let planner = FileViewPlanner(index: index)
    let sink = CompilerSyntaxObjectSink(context: objects, storeObject: storeObject)
    let storer = SyntaxTreeStorer(sink: sink)
    for i in stride(from: worker, to: count, by: workers) {
      guard let view = try? planner.view(of: files[i].path) else {
        failures[worker] = true
        return
      }
      do throws(CompilerSyntaxObjectSink.Failure) {
        var data = "fgc.file.view.v1\n"
        var refs: [UInt64] = []
        for file in view.files {
          data += "file \(givenPaths[file.path] ?? file.path)\ntree\n"
          if let lines = file.lines, !lines.isEmpty {
            data += "lines" + lines.map { " \($0.offset) \($0.line)" }.joined() + "\n"
          }
          if file.isInterface {
            data += "interface\n"
          }
          data += "end\n"
          refs.append(try storer.store(file.tree))
        }
        data += "coverage\n"
        refs.append(try sink.store(data: Array(view.coverage.utf8), refs: []))
        out[i] = try sink.store(data: Array(data.utf8), refs: refs)
      } catch {
        failures[worker] = true
        return
      }
    }
  }
  if ProcessInfo.processInfo.environment["FGC_PLANNER_TIMING"] != nil {
    print("fgc planner: \(count) views in \(ContinuousClock.now - started) on \(workers) threads")
  }
  if failed.contains(true) {
    return false
  }
  return true
}
