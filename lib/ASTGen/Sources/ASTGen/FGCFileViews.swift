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
///
/// With a previous plan (`previousState` not null), only the views an edit
/// can change are planned (`ViewChanges`): for each file, 1 if it is
/// unchanged and has a previous view, 2 if it changed (its previous text in
/// `previousBuffers`), 0 if it is new; with each previous view's
/// dependencies in `previousDependencies`; and the removed files' paths and
/// texts. `planned` says which views were planned: the others are the
/// previous ones. With `verify`, every view is planned, and `planned` still
/// says which ones had to be. Each planned view's dependencies are stored in
/// `dependencies`.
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
  previousState: UnsafePointer<UInt8>?,
  previousBuffers: UnsafePointer<BridgedStringRef>?,
  previousDependencies: UnsafePointer<BridgedStringRef>?,
  removedPaths: UnsafePointer<BridgedStringRef>?,
  removedBuffers: UnsafePointer<BridgedStringRef>?,
  removedCount: Int,
  verify: Bool,
  views: UnsafeMutablePointer<UInt64>,
  planned: UnsafeMutablePointer<UInt8>,
  dependencies: UnsafeMutablePointer<UInt64>
) -> Bool {
  let moduleName = String(bridged: module)
  let files: [(path: String, source: String)] = (0..<count).map {
    (String(bridged: paths[$0]), String(bridged: buffers[$0]))
  }
  let started = ContinuousClock.now

  // Which views to plan: all, without a previous plan; else those of the
  // changed files, and those whose dependencies the changes match.
  var toPlan = Array(0..<count)
  var keyCount = 0
  if let previousState {
    let parsed = files.map { ($0.path, $0.source, Parser.parse(source: $0.source)) }
    let index = SourceIndex(mainModule: moduleName, parsedFiles: parsed)
    var keys: Set<String> = []
    for i in 0..<count where previousState[i] != 1 {
      let old = previousState[i] == 2 ? Parser.parse(source: String(bridged: previousBuffers![i])) : nil
      keys.formUnion(ViewChanges.keys(old: old, new: parsed[i].2, path: files[i].path, index: index))
    }
    for i in 0..<removedCount {
      let path = String(bridged: removedPaths![i])
      keys.formUnion(
        ViewChanges.keys(old: Parser.parse(source: String(bridged: removedBuffers![i])), new: nil, path: path,
                         index: index))
    }
    keyCount = keys.count
    toPlan = (0..<count).filter { i in
      previousState[i] != 1
        || ViewChanges.needsPlanning(dependencies: String(bridged: previousDependencies![i]), keys: keys)
    }
  }
  for i in 0..<count {
    planned[i] = 0
  }
  for i in toPlan {
    planned[i] = 1
  }
  let planning = verify ? Array(0..<count) : toPlan

  // The views name files as the index does: name them as given.
  let givenPaths = Dictionary(
    files.map { (FileViewPlanner.standardizedPath($0.path), $0.path) }, uniquingKeysWith: { first, _ in first })

  // Planned and stored in parallel, each thread from its own trees (threads
  // sharing trees contend on their arenas' reference counts), with its own
  // storer: `storeObject` is thread-safe.
  let workers = max(1, min(8, planning.count))
  let failed = UnsafeMutableBufferPointer<Bool>.allocate(capacity: workers)
  failed.initialize(repeating: false)
  defer { failed.deallocate() }
  nonisolated(unsafe) let failures = failed
  nonisolated(unsafe) let out = views
  nonisolated(unsafe) let dependencyHandles = dependencies
  let timing = ProcessInfo.processInfo.environment["FGC_PLANNER_TIMING"] != nil
  let spent = UnsafeMutableBufferPointer<(index: Duration, select: Duration, store: Duration)>.allocate(
    capacity: workers)
  spent.initialize(repeating: (.zero, .zero, .zero))
  defer { spent.deallocate() }
  nonisolated(unsafe) let times = spent
  DispatchQueue.concurrentPerform(iterations: workers) { worker in
    let clock = ContinuousClock()
    var mark = clock.now
    func lap() -> Duration {
      let now = clock.now
      defer { mark = now }
      return now - mark
    }
    let index = SourceIndex(
      mainModule: moduleName,
      parsedFiles: files.map { ($0.path, $0.source, Parser.parse(source: $0.source)) })
    let planner = FileViewPlanner(index: index)
    let sink = CompilerSyntaxObjectSink(context: objects, storeObject: storeObject)
    let storer = SyntaxTreeStorer(sink: sink)
    times[worker].index += lap()
    for i in stride(from: worker, to: planning.count, by: workers).map({ planning[$0] }) {
      guard let view = try? planner.view(of: files[i].path) else {
        failures[worker] = true
        return
      }
      times[worker].select += lap()
      defer { times[worker].store += lap() }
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
        dependencyHandles[i] = try sink.store(data: Array(view.dependencies.utf8), refs: [])
      } catch {
        failures[worker] = true
        return
      }
    }
  }
  if timing {
    func seconds(_ d: Duration) -> String {
      String(format: "%.2f", Double(d.components.seconds) + Double(d.components.attoseconds) * 1e-18)
    }
    let sum = spent.reduce((index: Duration.zero, select: Duration.zero, store: Duration.zero)) {
      ($0.index + $1.index, $0.select + $1.select, $0.store + $1.store)
    }
    FileHandle.standardError.write(
      Data(
        ("fgc planner: \(planning.count) of \(count) views planned (\(toPlan.count) needed, \(keyCount) change keys) in "
          + "\(seconds(ContinuousClock.now - started)) s on \(workers) threads; "
          + "summed over threads: parse and index \(seconds(sum.index)) s, select \(seconds(sum.select)) s, "
          + "store \(seconds(sum.store)) s\n").utf8))
  }
  if failed.contains(true) {
    return false
  }
  return true
}
