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
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/FormatVariadic.h"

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
  if (line() != "fgc.slice.v2")
    return error("not a slice root object");
  SyntaxCASSlice slice;
  size_t nextRef = 0;
  while (true) {
    StringRef next = line();
    if (next == "exclusions")
      break;
    if (!next.consume_front("file "))
      return error("expected a file, found '" + next + "'");
    std::string text;
    while (true) {
      StringRef segment = line();
      if (segment == "end")
        break;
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
    slice.Files.emplace_back(next.str(), std::move(text));
  }
  if (nextRef + 1 != object->getNumReferences())
    return error("the references don't match the segments");
  auto exclusions = CAS.getProxy(object->getReference(nextRef));
  if (!exclusions)
    return exclusions.takeError();
  slice.Exclusions = exclusions->getData().str();
  return slice;
}
