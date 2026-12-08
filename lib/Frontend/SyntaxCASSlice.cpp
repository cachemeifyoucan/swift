//===--- SyntaxCASSlice.cpp - Compile a slice stored in a CAS -------------===//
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

#include "swift/Frontend/SyntaxCASSlice.h"
#include "swift/AST/Module.h"
#include "swift/AST/SourceFile.h"
#include "swift/Bridging/ASTGen.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/FormatVariadic.h"
#include <chrono>
#include <dlfcn.h>
#include "llvm/CAS/ActionCache.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include <deque>
#include <mutex>

#define DEBUG_TYPE "fgc-slice"

using namespace swift;
using llvm::cas::ObjectProxy;
using llvm::cas::ObjectRef;

namespace {

/// The default text of each token kind, by its stable number
/// (SwiftSyntaxCAS's KindNumbers.txt): the text of a token whose encoding
/// leaves it out.
const char *const TokenDefaultTexts[] = {
#include "SyntaxCASTokenTexts.inc"
};

// The first byte of an encoded node: its kind in the low 2 bits, flags in the
// others (SwiftSyntaxCAS's `Tag`).
enum : uint8_t {
  KindMask = 0b11,
  LayoutTag = 1,
  TokenTag = 2,
  RefTag = 3,
  Missing = 1 << 2,
  HasDiagnostic = 1 << 3,
  DefaultText = 1 << 4,
  HasLeadingTrivia = 1 << 5,
  HasTrailingTrivia = 1 << 6,
};

llvm::Error malformed(const Twine &what) {
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "malformed syntax tree object: " + what);
}

/// Prints the text of encoded syntax trees.
class TreePrinter {
  llvm::cas::ObjectStore &CAS;
  std::string &Out;
  llvm::StringSet<> CheckedSchemas;

  /// One object being decoded.
  struct Cursor {
    ObjectProxy Object;
    StringRef Data;
    size_t Position = 0;
    /// The next reference a nested object takes; the first is the schema.
    size_t NextRef = 1;
  };

public:
  TreePrinter(llvm::cas::ObjectStore &CAS, std::string &Out)
      : CAS(CAS), Out(Out) {}

  llvm::Error printObject(ObjectRef ref) {
    auto object = CAS.getProxy(ref);
    if (!object)
      return object.takeError();
    if (object->getNumReferences() == 0)
      return malformed("no schema");
    if (auto error = checkSchema(object->getReference(0)))
      return error;
    Cursor cursor{*object, object->getData()};
    if (auto error = printNode(cursor))
      return error;
    if (cursor.Position != cursor.Data.size())
      return malformed("trailing data");
    return llvm::Error::success();
  }

private:
  llvm::Error checkSchema(ObjectRef ref) {
    std::string id = CAS.getID(ref).toString();
    if (CheckedSchemas.contains(id))
      return llvm::Error::success();
    auto schema = CAS.getProxy(ref);
    if (!schema)
      return schema.takeError();
    StringRef text = schema->getData();
    if (!text.starts_with("swiftsyntax.cas.v3\n") ||
        !text.contains("\ntrivia included\n"))
      return malformed("unsupported schema '" + text.split('\n').first + "'");
    CheckedSchemas.insert(id);
    return llvm::Error::success();
  }

  llvm::Expected<uint64_t> varint(Cursor &c) {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
      if (c.Position >= c.Data.size())
        return malformed("truncated number");
      uint8_t byte = c.Data[c.Position++];
      value |= uint64_t(byte & 0x7F) << shift;
      if (!(byte & 0x80))
        return value;
    }
    return malformed("number too large");
  }

  llvm::Expected<StringRef> text(Cursor &c) {
    auto size = varint(c);
    if (!size)
      return size.takeError();
    if (c.Position + *size > c.Data.size())
      return malformed("truncated text");
    StringRef result = c.Data.substr(c.Position, *size);
    c.Position += *size;
    return result;
  }

  llvm::Error trivia(Cursor &c) {
    auto count = varint(c);
    if (!count)
      return count.takeError();
    for (uint64_t i = 0; i < *count; ++i) {
      if (c.Position >= c.Data.size())
        return malformed("truncated trivia");
      uint8_t kind = c.Data[c.Position++];
      switch (kind) {
      case 1:  // blockComment
      case 4:  // docBlockComment
      case 5:  // docLineComment
      case 7:  // lineComment
      case 12: { // unexpectedText
        auto piece = text(c);
        if (!piece)
          return piece.takeError();
        Out += *piece;
        break;
      }
      default: {
        static const char *const repeated[] = {
            "\\", nullptr, "\r", "\r\n", nullptr, nullptr, "\f",
            nullptr, "\n", "#", " ", "\t", nullptr, "\v"};
        if (kind >= std::size(repeated) || !repeated[kind])
          return malformed(llvm::formatv("trivia kind {0}", kind));
        auto n = varint(c);
        if (!n)
          return n.takeError();
        for (uint64_t j = 0; j < *n; ++j)
          Out += repeated[kind];
      }
      }
    }
    return llvm::Error::success();
  }

  llvm::Error printNode(Cursor &c) {
    if (c.Position >= c.Data.size())
      return malformed("truncated node");
    uint8_t tag = c.Data[c.Position++];
    switch (tag & KindMask) {
    case RefTag: {
      if (tag != RefTag)
        return malformed("an interface encoding");
      if (c.NextRef >= c.Object.getNumReferences())
        return malformed("missing reference");
      return printObject(c.Object.getReference(c.NextRef++));
    }
    case LayoutTag: {
      if (auto kind = varint(c); !kind)
        return kind.takeError();
      auto count = varint(c);
      if (!count)
        return count.takeError();
      size_t bitmap = c.Position;
      c.Position += (*count + 7) / 8;
      if (c.Position > c.Data.size())
        return malformed("truncated layout");
      for (uint64_t slot = 0; slot < *count; ++slot) {
        if (!(uint8_t(c.Data[bitmap + slot / 8]) & (1 << (slot % 8))))
          continue;
        if (auto error = printNode(c))
          return error;
      }
      return llvm::Error::success();
    }
    case TokenTag: {
      auto kind = varint(c);
      if (!kind)
        return kind.takeError();
      StringRef tokenText;
      if (tag & DefaultText) {
        if (*kind >= std::size(TokenDefaultTexts) || !TokenDefaultTexts[*kind])
          return malformed(llvm::formatv("token kind {0} has no default text",
                                         *kind));
        tokenText = TokenDefaultTexts[*kind];
      } else {
        auto explicitText = text(c);
        if (!explicitText)
          return explicitText.takeError();
        tokenText = *explicitText;
      }
      if (tag & HasLeadingTrivia)
        if (auto error = trivia(c))
          return error;
      // A missing token isn't in the source.
      if (!(tag & Missing))
        Out += tokenText;
      if (tag & HasTrailingTrivia)
        if (auto error = trivia(c))
          return error;
      if (tag & HasDiagnostic) {
        if (auto diagnostic = varint(c); !diagnostic)
          return diagnostic.takeError();
        if (auto offset = varint(c); !offset)
          return offset.takeError();
      }
      return llvm::Error::success();
    }
    default:
      return malformed(llvm::formatv("node tag {0}", tag));
    }
  }
};

} // end anonymous namespace

llvm::Expected<std::string> swift::printSyntaxTree(llvm::cas::ObjectStore &CAS,
                                                   ObjectRef root) {
  std::string out;
  TreePrinter printer(CAS, out);
  if (auto error = printer.printObject(root))
    return std::move(error);
  return out;
}

llvm::Expected<SyntaxCASSlice>
swift::loadSyntaxCASSlice(llvm::cas::ObjectStore &CAS, ObjectRef root) {
  auto object = CAS.getProxy(root);
  if (!object)
    return object.takeError();
  auto error = [](const Twine &what) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "malformed slice root: " + what);
  };
  StringRef data = object->getData();
  // The next line of `data`, without its newline.
  auto line = [&]() -> StringRef {
    auto [first, rest] = data.split('\n');
    data = rest;
    return first;
  };
  StringRef version = line();
  if (version != "fgc.slice.v2" && version != "fgc.slice.v3")
    return error("not a slice root object");
  SyntaxCASSlice slice;
  size_t nextRef = 0;
  while (true) {
    StringRef next = line();
    if (next == "exclusions")
      break;
    if (next.consume_front("unit ") && version == "fgc.slice.v3") {
      slice.Units.push_back(next.str());
      continue;
    }
    if (next == "type-level" && version == "fgc.slice.v3") {
      slice.TypeLevel = true;
      continue;
    }
    if (!next.consume_front("file "))
      return error("expected a file, found '" + next + "'");
    SyntaxCASSliceFile file{next.str(), "", std::nullopt};
    std::string &text = file.Text;
    bool first = true;
    while (true) {
      StringRef segment = line();
      if (segment == "end")
        break;
      if (segment == "tree" && version == "fgc.slice.v3") {
        // The file is the tree: its only segment.
        if (!first || nextRef >= object->getNumReferences())
          return error("a tree that isn't its file's only segment");
        file.Tree = object->getReference(nextRef++);
        StringRef next = line();
        if (next.consume_front("lines ")) {
          while (!next.empty()) {
            StringRef offset, lineNumber;
            std::tie(offset, next) = next.split(' ');
            std::tie(lineNumber, next) = next.split(' ');
            unsigned o, l;
            if (offset.getAsInteger(10, o) || lineNumber.getAsInteger(10, l) ||
                l == 0 || (!file.Lines.empty() && o <= file.Lines.back().first))
              return error("bad line table");
            file.Lines.emplace_back(o, l);
          }
          next = line();
        }
        if (next == "interface") {
          file.IsInterface = true;
          next = line();
        }
        if (next != "end")
          return error("a tree that isn't its file's only segment");
        break;
      }
      first = false;
      if (segment == "ref") {
        if (nextRef >= object->getNumReferences())
          return error("missing reference");
        auto printed = printSyntaxTree(CAS, object->getReference(nextRef++));
        if (!printed)
          return printed.takeError();
        text += *printed;
        continue;
      }
      size_t size;
      if (!segment.consume_front("text ") || segment.getAsInteger(10, size) ||
          size + 1 > data.size() || data[size] != '\n')
        return error("bad segment '" + segment + "'");
      text += data.substr(0, size);
      data = data.drop_front(size + 1);
    }
    slice.Files.push_back(std::move(file));
  }
  if (nextRef + 1 != object->getNumReferences())
    return error("the references don't match the segments");
  auto exclusions = CAS.getProxy(object->getReference(nextRef));
  if (!exclusions)
    return exclusions.takeError();
  slice.Exclusions = exclusions->getData().str();
  return slice;
}

namespace {
/// The objects of syntax trees, as ASTGen loads them: by handles, indices
/// into `Refs`, which this assigns as it gives out each object's references.
struct SyntaxCASObjects {
  llvm::cas::ObjectStore &CAS;
  std::vector<ObjectRef> Refs;
  llvm::DenseMap<ObjectRef, uint64_t> Handles;
  /// The handles of the references of the object loaded last.
  std::vector<uint64_t> RefHandles;
  /// Why loading an object failed.
  std::string Error;

  explicit SyntaxCASObjects(llvm::cas::ObjectStore &CAS) : CAS(CAS) {}

  uint64_t handle(ObjectRef ref) {
    auto inserted = Handles.try_emplace(ref, Refs.size());
    if (inserted.second)
      Refs.push_back(ref);
    return inserted.first->second;
  }

  static bool load(void *context, uint64_t handle,
                   BridgedSyntaxCASObject *out) {
    auto &self = *static_cast<SyntaxCASObjects *>(context);
    if (handle >= self.Refs.size())
      return false;
    auto object = self.CAS.getProxy(self.Refs[handle]);
    if (!object) {
      self.Error = toString(object.takeError());
      return false;
    }
    self.RefHandles.clear();
    for (size_t i = 0, e = object->getNumReferences(); i != e; ++i)
      self.RefHandles.push_back(self.handle(object->getReference(i)));
    // The data lives as long as the CAS.
    StringRef data = object->getData();
    *out = {data.data(), data.size(), self.RefHandles.data(),
            self.RefHandles.size()};
    return true;
  }
};
} // end anonymous namespace

llvm::Expected<LoadedSyntaxTree>
swift::loadSyntaxTree(llvm::cas::ObjectStore &CAS, ObjectRef tree,
                      std::string &text) {
#if SWIFT_BUILD_SWIFT_SYNTAX
  auto start = std::chrono::steady_clock::now();
  SyntaxCASObjects objects(CAS);
  uint64_t root = objects.handle(tree);
  BridgedStringRef bridgedText, error;
  void *loaded = swift_ASTGen_loadSyntaxTree(
      &objects, SyntaxCASObjects::load, root, &bridgedText, &error);
  if (!loaded) {
    std::string message = error.unbridged().str();
    swift_ASTGen_freeBridgedString(error);
    if (!objects.Error.empty())
      message += ": " + objects.Error;
    return llvm::createStringError(llvm::inconvertibleErrorCode(), message);
  }
  text = bridgedText.unbridged().str();
  swift_ASTGen_freeBridgedString(bridgedText);
  std::chrono::duration<double> time = std::chrono::steady_clock::now() - start;
  return LoadedSyntaxTree(loaded, objects.Refs.size(), time.count());
#else
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "the compiler is built without swift-syntax");
#endif
}

LoadedSyntaxTree::~LoadedSyntaxTree() {
#if SWIFT_BUILD_SWIFT_SYNTAX
  if (Tree)
    swift_ASTGen_destroySyntaxTree(Tree);
#endif
}

void *LoadedSyntaxTree::exportFor(const SourceFile &SF) const {
#if SWIFT_BUILD_SWIFT_SYNTAX
  void *exported = swift_ASTGen_exportSyntaxTree(
      Tree, SF.getBuffer(), SF.getParentModule()->getName().str(),
      SF.getFilename());
  LLVM_DEBUG(if (exported) llvm::dbgs()
             << "fgc-slice: built '" << SF.getFilename()
             << "' from its syntax tree, " << NumObjects << " objects, "
             << llvm::format("%.2f", LoadTime * 1000) << " ms to load\n");
  return exported;
#else
  return nullptr;
#endif
}

namespace {
/// Stores the objects of syntax trees for ASTGen, by handles, indices into
/// `Refs`.
/// Stores objects for ASTGen, which refers to them by handle. Thread-safe.
struct SyntaxCASObjectSink {
  llvm::cas::ObjectStore &CAS;
  std::deque<ObjectRef> Refs;
  std::string Error;
  std::mutex Mutex;

  explicit SyntaxCASObjectSink(llvm::cas::ObjectStore &CAS) : CAS(CAS) {}

  static bool store(void *context, const uint8_t *data, size_t size,
                    const uint64_t *refs, size_t numRefs, uint64_t *handle) {
    auto &self = *static_cast<SyntaxCASObjectSink *>(context);
    SmallVector<ObjectRef, 8> objectRefs;
    {
      std::lock_guard<std::mutex> lock(self.Mutex);
      for (size_t i = 0; i != numRefs; ++i) {
        if (refs[i] >= self.Refs.size())
          return false;
        objectRefs.push_back(self.Refs[refs[i]]);
      }
    }
    auto ref = self.CAS.store(
        objectRefs, ArrayRef<char>(reinterpret_cast<const char *>(data), size));
    std::lock_guard<std::mutex> lock(self.Mutex);
    if (!ref) {
      self.Error = toString(ref.takeError());
      return false;
    }
    *handle = self.Refs.size();
    self.Refs.push_back(*ref);
    return true;
  }
};
} // end anonymous namespace

/// The planner's identity, for caching its views: the library that has it,
/// and when it was built. (The planner's sources aren't the compiler's: its
/// version doesn't name them.)
static std::string plannerIdentity() {
  static std::string identity = [] {
    Dl_info info;
    if (!dladdr(reinterpret_cast<void *>(&swift_ASTGen_storeFGCFileViews),
                &info) ||
        !info.dli_fname)
      return std::string("unknown");
    llvm::sys::fs::file_status status;
    std::string result = info.dli_fname;
    if (!llvm::sys::fs::status(info.dli_fname, status))
      result += " " + std::to_string(status.getLastModificationTime()
                                         .time_since_epoch()
                                         .count());
    return result;
  }();
  return identity;
}

llvm::Expected<ObjectRef> swift::storeFGCModuleRoot(
    llvm::cas::ObjectStore &CAS,
    ArrayRef<std::pair<std::string, std::string>> files, StringRef moduleName,
    bool views, llvm::cas::ActionCache *cache, StringRef planDirectory) {
#if SWIFT_BUILD_SWIFT_SYNTAX
  struct Stored {
    std::optional<ObjectRef> Tree, Interface;
    std::string Error;
  };
  std::vector<Stored> stored(files.size());
  bool timing = getenv("FGC_PLANNER_TIMING");
  auto started = std::chrono::steady_clock::now();
  auto elapsed = [&] {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                         started)
        .count();
  };
  // Each file on its own, in parallel: parsing and encoding are the work.
  {
    llvm::DefaultThreadPool pool;
    for (size_t i = 0, e = files.size(); i != e; ++i) {
      pool.async([&, i] {
        SyntaxCASObjectSink sink(CAS);
        uint64_t tree, interface;
        if (swift_ASTGen_storeSyntaxTrees(BridgedStringRef(files[i].second),
                                          &sink, SyntaxCASObjectSink::store,
                                          &tree, &interface)) {
          stored[i].Tree = sink.Refs[tree];
          stored[i].Interface = sink.Refs[interface];
          return;
        }
        if (!sink.Error.empty()) {
          stored[i].Error = sink.Error;
          return;
        }
        // No interface (top-level code): the file as one blob-less tree is
        // stored apart, below.
      });
    }
    pool.wait();
  }
  // The root of the files' trees and interfaces.
  auto storeRoot = [&](ArrayRef<ObjectRef> fileViews) -> llvm::Expected<ObjectRef> {
    std::string data = "fgc.module.v1\n";
    SmallVector<ObjectRef> refs;
    for (size_t i = 0, e = files.size(); i != e; ++i) {
      data += "file " + files[i].first + "\ntree interface" +
              (fileViews.empty() ? "" : " view") + "\n";
      refs.push_back(*stored[i].Tree);
      refs.push_back(*stored[i].Interface);
      if (!fileViews.empty())
        refs.push_back(fileViews[i]);
    }
    return CAS.store(refs, ArrayRef<char>(data.data(), data.size()));
  };
  for (size_t i = 0, e = files.size(); i != e; ++i) {
    if (!stored[i].Error.empty())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "storing the syntax tree of " +
                                         files[i].first + ": " +
                                         stored[i].Error);
    if (!stored[i].Tree)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          files[i].first + " has top-level code, which a module root can't "
                           "give an interface");
  }
  auto plain = storeRoot({});
  if (timing)
    llvm::errs() << llvm::format("fgc scan: %zu trees and interfaces stored in "
                                 "%.2f s\n",
                                 files.size(), elapsed());
  if (!plain || !views)
    return plain;

  // Each file's view, narrowed to what it can see: planned from all the
  // files at once, and cached by their trees (the root without views) and
  // the planner, this library.
  std::string keyData = "fgc.file.views.key.v2\n" + plannerIdentity() +
                        "\nmodule " + moduleName.str() + "\n";
  auto key = CAS.store({*plain}, ArrayRef<char>(keyData.data(), keyData.size()));
  if (!key)
    return key.takeError();
  // Where the module's last plan is remembered.
  std::optional<std::string> planPointer;
  if (!planDirectory.empty() && !moduleName.empty()) {
    SmallString<128> path(planDirectory);
    llvm::sys::path::append(path, moduleName + ".plan");
    planPointer = path.str().str();
  }
  // Points the module's last plan at \p plan: written whole, then renamed
  // into place, so concurrent scans read either plan.
  auto rememberPlan = [&](ObjectRef plan) {
    if (!planPointer)
      return;
    llvm::sys::fs::create_directories(planDirectory);
    SmallString<128> temporary;
    int fd;
    if (llvm::sys::fs::createUniqueFile(*planPointer + ".%%%%%%", fd, temporary))
      return;
    {
      llvm::raw_fd_ostream out(fd, /*shouldClose=*/true);
      out << CAS.getID(plan).toString();
    }
    if (llvm::sys::fs::rename(temporary, *planPointer))
      llvm::sys::fs::remove(temporary);
  };
  if (cache) {
    auto cached = cache->get(CAS.getID(*key));
    if (!cached)
      return cached.takeError();
    if (*cached) {
      if (auto planRef = CAS.getReference(**cached)) {
        auto plan = CAS.getProxy(*planRef);
        auto list = plan && plan->getNumReferences() == 3
                        ? CAS.getProxy(plan->getReference(1))
                        : llvm::Expected<ObjectProxy>(llvm::createStringError(
                              llvm::inconvertibleErrorCode(), "not a plan"));
        if (!plan)
          llvm::consumeError(plan.takeError());
        if (list) {
          SmallVector<ObjectRef> fileViews;
          for (size_t i = 0, e = list->getNumReferences(); i != e; ++i)
            fileViews.push_back(list->getReference(i));
          if (fileViews.size() == files.size()) {
            if (timing)
              llvm::errs() << llvm::format(
                  "fgc scan: views from the cache at %.2f s\n", elapsed());
            rememberPlan(*planRef);
            return storeRoot(fileViews);
          }
        } else {
          llvm::consumeError(list.takeError());
        }
      }
    }
  }
  struct PreviousPlan {
    std::vector<FGCModuleFile> Files;
    SmallVector<ObjectRef> Views, Dependencies;
  };
  std::optional<PreviousPlan> previous;
  if (planPointer) {
    if (auto buffer = llvm::MemoryBuffer::getFile(*planPointer)) {
      auto loadPlan = [&]() -> std::optional<PreviousPlan> {
        auto id = CAS.parseID((*buffer)->getBuffer().trim());
        if (!id) {
          llvm::consumeError(id.takeError());
          return std::nullopt;
        }
        auto ref = CAS.getReference(*id);
        if (!ref)
          return std::nullopt;
        auto plan = CAS.getProxy(*ref);
        if (!plan || plan->getNumReferences() != 3 ||
            !plan->getData().starts_with("fgc.plan.v1\n")) {
          if (!plan)
            llvm::consumeError(plan.takeError());
          return std::nullopt;
        }
        PreviousPlan result;
        auto files = loadFGCModuleRoot(CAS, plan->getReference(0));
        auto views = CAS.getProxy(plan->getReference(1));
        auto dependencies = CAS.getProxy(plan->getReference(2));
        if (!files || !views || !dependencies) {
          if (!files)
            llvm::consumeError(files.takeError());
          if (!views)
            llvm::consumeError(views.takeError());
          if (!dependencies)
            llvm::consumeError(dependencies.takeError());
          return std::nullopt;
        }
        result.Files = std::move(*files);
        for (size_t i = 0, e = views->getNumReferences(); i != e; ++i)
          result.Views.push_back(views->getReference(i));
        for (size_t i = 0, e = dependencies->getNumReferences(); i != e; ++i)
          result.Dependencies.push_back(dependencies->getReference(i));
        if (result.Views.size() != result.Files.size() ||
            result.Dependencies.size() != result.Files.size())
          return std::nullopt;
        return result;
      };
      previous = loadPlan();
    }
  }
  // When a third of the files or more changed (a cache from long ago, in a
  // module of some size), the changes reach about every view: plan them all,
  // without comparing.
  if (previous) {
    llvm::StringMap<ObjectRef> previousTrees;
    for (auto &file : previous->Files)
      previousTrees.try_emplace(file.Path, file.Tree);
    size_t changed = 0;
    for (size_t i = 0, e = files.size(); i != e; ++i) {
      auto found = previousTrees.find(files[i].first);
      if (found == previousTrees.end() || found->second != *stored[i].Tree)
        ++changed;
    }
    if (changed >= 8 && 3 * changed >= files.size())
      previous.reset();
  }

  std::vector<BridgedStringRef> paths, buffers;
  for (auto &file : files) {
    paths.push_back(BridgedStringRef(file.first));
    buffers.push_back(BridgedStringRef(file.second));
  }
  // What changed since the last plan.
  std::vector<uint8_t> state(files.size(), 0);
  std::vector<std::string> previousTexts(files.size()), previousDependencyTexts(files.size());
  std::vector<std::optional<size_t>> previousIndex(files.size());
  std::vector<std::string> removedPaths, removedTexts;
  if (previous) {
    llvm::StringMap<size_t> byPath;
    for (size_t j = 0, e = previous->Files.size(); j != e; ++j)
      byPath[previous->Files[j].Path] = j;
    llvm::StringSet<> current;
    for (size_t i = 0, e = files.size(); i != e; ++i) {
      current.insert(files[i].first);
      auto found = byPath.find(files[i].first);
      if (found == byPath.end())
        continue;
      size_t j = found->second;
      previousIndex[i] = j;
      auto dependencies = CAS.getProxy(previous->Dependencies[j]);
      if (!dependencies)
        return dependencies.takeError();
      previousDependencyTexts[i] = dependencies->getData().str();
      if (previous->Files[j].Tree == *stored[i].Tree) {
        state[i] = 1;
        continue;
      }
      state[i] = 2;
      auto loaded = loadSyntaxTree(CAS, previous->Files[j].Tree, previousTexts[i]);
      if (!loaded)
        return loaded.takeError();
    }
    for (auto &file : previous->Files) {
      if (current.contains(file.Path))
        continue;
      std::string text;
      auto loaded = loadSyntaxTree(CAS, file.Tree, text);
      if (!loaded)
        return loaded.takeError();
      removedPaths.push_back(file.Path);
      removedTexts.push_back(std::move(text));
    }
  }
  std::vector<BridgedStringRef> previousBuffers, previousDependencies, removedPathRefs, removedBuffers;
  for (size_t i = 0, e = files.size(); i != e; ++i) {
    previousBuffers.push_back(BridgedStringRef(previousTexts[i]));
    previousDependencies.push_back(BridgedStringRef(previousDependencyTexts[i]));
  }
  for (size_t i = 0, e = removedPaths.size(); i != e; ++i) {
    removedPathRefs.push_back(BridgedStringRef(removedPaths[i]));
    removedBuffers.push_back(BridgedStringRef(removedTexts[i]));
  }
  bool verify = getenv("FGC_PLANNER_VERIFY");

  SyntaxCASObjectSink sink(CAS);
  std::vector<uint64_t> handles(files.size()), dependencyHandles(files.size());
  std::vector<uint8_t> planned(files.size(), 1);
  if (!swift_ASTGen_storeFGCFileViews(
          BridgedStringRef(moduleName), paths.data(), buffers.data(),
          files.size(), &sink, SyntaxCASObjectSink::store,
          previous ? state.data() : nullptr, previousBuffers.data(),
          previousDependencies.data(), removedPathRefs.data(),
          removedBuffers.data(), removedPaths.size(), verify, handles.data(),
          planned.data(), dependencyHandles.data()))
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "planning the views of the module's files" +
            (sink.Error.empty() ? "" : ": " + sink.Error));
  SmallVector<ObjectRef> fileViews, fileDependencies;
  size_t reused = 0, mismatches = 0;
  for (size_t i = 0, e = files.size(); i != e; ++i) {
    if (planned[i] || !previousIndex[i]) {
      fileViews.push_back(sink.Refs[handles[i]]);
      fileDependencies.push_back(sink.Refs[dependencyHandles[i]]);
      continue;
    }
    size_t j = *previousIndex[i];
    ++reused;
    if (verify) {
      // Planned anyway: a view kept must be the view planned.
      if (sink.Refs[handles[i]] != previous->Views[j]) {
        ++mismatches;
        llvm::errs() << "fgc planner verify: the view of " << files[i].first
                     << " was kept but changed\n";
      }
      fileViews.push_back(sink.Refs[handles[i]]);
      fileDependencies.push_back(sink.Refs[dependencyHandles[i]]);
      continue;
    }
    fileViews.push_back(previous->Views[j]);
    fileDependencies.push_back(previous->Dependencies[j]);
  }
  if (timing || verify)
    llvm::errs() << llvm::format(
        "fgc scan: views planned and stored at %.2f s (%zu objects stored; "
        "%zu views kept from the last plan%s)\n",
        elapsed(), sink.Refs.size(), reused,
        verify ? (", " + std::to_string(mismatches) + " of them changed")
                     .c_str()
               : "");

  // The plan: the files' trees, their views and the views' dependencies;
  // cached by the trees, and remembered as the module's last.
  std::string listData = "fgc.file.views.v1\n";
  auto list =
      CAS.store(fileViews, ArrayRef<char>(listData.data(), listData.size()));
  if (!list)
    return list.takeError();
  std::string dependenciesData = "fgc.file.view.dependencies.v1\n";
  auto dependencies = CAS.store(
      fileDependencies,
      ArrayRef<char>(dependenciesData.data(), dependenciesData.size()));
  if (!dependencies)
    return dependencies.takeError();
  std::string planData = "fgc.plan.v1\n" + moduleName.str() + "\n";
  auto plan = CAS.store({*plain, *list, *dependencies},
                        ArrayRef<char>(planData.data(), planData.size()));
  if (!plan)
    return plan.takeError();
  if (cache) {
    if (auto error = cache->put(CAS.getID(*key), CAS.getID(*plan)))
      return std::move(error);
  }
  rememberPlan(*plan);
  return storeRoot(fileViews);
#else
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "the compiler is built without swift-syntax");
#endif
}

llvm::Expected<std::vector<FGCModuleFile>>
swift::loadFGCModuleRoot(llvm::cas::ObjectStore &CAS, ObjectRef root) {
  auto object = CAS.getProxy(root);
  if (!object)
    return object.takeError();
  auto error = [](const Twine &what) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "malformed module root: " + what);
  };
  StringRef data = object->getData();
  auto line = [&]() -> StringRef {
    auto [first, rest] = data.split('\n');
    data = rest;
    return first;
  };
  if (line() != "fgc.module.v1")
    return error("not a module root object");
  std::vector<FGCModuleFile> files;
  size_t nextRef = 0;
  while (!data.empty()) {
    StringRef path = line();
    if (!path.consume_front("file "))
      return error("expected a file, found '" + path + "'");
    StringRef kinds = line();
    bool hasView = kinds == "tree interface view";
    bool hasInterface = hasView || kinds == "tree interface";
    if (!hasInterface && kinds != "tree")
      return error("bad trees '" + kinds + "'");
    if (nextRef + (hasView ? 3 : hasInterface ? 2 : 1) >
        object->getNumReferences())
      return error("missing reference");
    ObjectRef tree = object->getReference(nextRef++);
    ObjectRef interface =
        hasInterface ? object->getReference(nextRef++) : tree;
    std::optional<ObjectRef> view;
    if (hasView)
      view = object->getReference(nextRef++);
    files.push_back({path.str(), tree, interface, hasInterface, view});
  }
  return files;
}

llvm::Expected<FGCFileView>
swift::loadFGCFileView(llvm::cas::ObjectStore &CAS, ObjectRef view) {
  auto object = CAS.getProxy(view);
  if (!object)
    return object.takeError();
  auto error = [](const Twine &what) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "malformed file view: " + what);
  };
  StringRef data = object->getData();
  auto line = [&]() -> StringRef {
    auto [first, rest] = data.split('\n');
    data = rest;
    return first;
  };
  if (line() != "fgc.file.view.v1")
    return error("not a file view object");
  FGCFileView result;
  size_t nextRef = 0;
  while (true) {
    StringRef next = line();
    if (next == "coverage")
      break;
    if (!next.consume_front("file "))
      return error("expected a file, found '" + next + "'");
    SyntaxCASSliceFile file{next.str(), "", std::nullopt};
    if (line() != "tree" || nextRef >= object->getNumReferences())
      return error("a file without its tree");
    file.Tree = object->getReference(nextRef++);
    next = line();
    if (next.consume_front("lines ")) {
      while (!next.empty()) {
        StringRef offset, lineNumber;
        std::tie(offset, next) = next.split(' ');
        std::tie(lineNumber, next) = next.split(' ');
        unsigned o, l;
        if (offset.getAsInteger(10, o) || lineNumber.getAsInteger(10, l) ||
            l == 0 || (!file.Lines.empty() && o <= file.Lines.back().first))
          return error("bad line table");
        file.Lines.emplace_back(o, l);
      }
      next = line();
    }
    if (next == "interface") {
      file.IsInterface = true;
      next = line();
    }
    if (next != "end")
      return error("expected 'end', found '" + next + "'");
    result.Files.push_back(std::move(file));
  }
  if (nextRef + 1 != object->getNumReferences())
    return error("expected the coverage, last");
  auto coverage = CAS.getProxy(object->getReference(nextRef));
  if (!coverage)
    return coverage.takeError();
  result.Coverage = coverage->getData().str();
  return result;
}

llvm::Expected<ObjectRef>
swift::storeFGCModuleView(llvm::cas::ObjectStore &CAS,
                          ArrayRef<FGCModuleFile> files,
                          std::optional<size_t> primary) {
  std::string data = "fgc.module.view.v1\n";
  SmallVector<ObjectRef> refs;
  if (primary) {
    data += "primary " + files[*primary].Path + "\n";
    refs.push_back(files[*primary].Tree);
  }
  for (size_t i = 0, e = files.size(); i != e; ++i)
    if (i != primary)
      refs.push_back(files[i].Interface);
  return CAS.store(refs, ArrayRef<char>(data.data(), data.size()));
}
