//===--- DependencyCollector.h -------------------------------- -*- C++ -*-===//
//
// This source file is part of the Swift.org open source project
//
// Copyright (c) 2014 - 2020 Apple Inc. and the Swift project authors
// Licensed under Apache License v2.0 with Runtime Library Exception
//
// See https://swift.org/LICENSE.txt for license information
// See https://swift.org/CONTRIBUTORS.txt for the list of Swift project authors
//
//===----------------------------------------------------------------------===//
//
// This file defines a class for recording incremental dependencies.
//
//===----------------------------------------------------------------------===//

#ifndef SWIFT_AST_DEPENDENCY_COLLECTOR_H
#define SWIFT_AST_DEPENDENCY_COLLECTOR_H

#include "swift/AST/Identifier.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"

namespace swift {

class Decl;
class DeclContext;

namespace evaluator {

class DependencyRecorder;

/// A \c DependencyCollector defines an abstract write-only buffer of
/// \c Reference objects. References are added to a collector during the write
/// phase of request evaluation (in \c writeDependencySink) with the various
/// \c add* functions below.
///
/// A \c DependencyCollector should not be created directly; instances are
/// vended by the request evaluator infrastructure itself.
struct DependencyCollector {
  friend DependencyRecorder;

  struct Reference {
  public:
    enum class Kind {
      Empty,
      Tombstone,
      UsedMember,
      PotentialMember,
      TopLevel,
      Dynamic,
      /// A declaration a lookup found, for fine-grained caching's read sets
      /// (`-swift-fgc-record-declarations`). Not a dependency of the
      /// incremental build: files' enumerations skip it.
      Declaration,
      /// A conformance lookup on the subject that found none: a conformance
      /// any extension of it declares would change the answer. A body's
      /// own references (fine-grained caching's per-function keys) need it;
      /// files' enumerations skip it, which keeps swiftdeps as they are.
      /// The references dump writes it as a `PotentialMember`.
      AbsentConformance,
    } kind;

    DeclContext *subject;
    DeclBaseName name;

  private:
    Reference(Kind kind, DeclContext *subject, DeclBaseName name)
        : kind(kind), subject(subject), name(name) {}

  public:
    static Reference usedMember(DeclContext *subject, DeclBaseName name) {
      return {Kind::UsedMember, subject, name};
    }

    static Reference potentialMember(DeclContext *subject) {
      return {Kind::PotentialMember, subject, DeclBaseName()};
    }

    static Reference absentConformance(DeclContext *subject) {
      return {Kind::AbsentConformance, subject, DeclBaseName()};
    }

    static Reference topLevel(DeclBaseName name) {
      return {Kind::TopLevel, nullptr, name};
    }

    static Reference dynamic(DeclBaseName name) {
      return {Kind::Dynamic, nullptr, name};
    }

    /// The declaration is kept where the subject is: a `Decl` isn't always a
    /// `DeclContext`, so read it with `getDeclaration()` only.
    static Reference declaration(const Decl *decl) {
      return {Kind::Declaration,
              reinterpret_cast<DeclContext *>(const_cast<Decl *>(decl)),
              DeclBaseName()};
    }

    const Decl *getDeclaration() const {
      assert(kind == Kind::Declaration);
      return reinterpret_cast<const Decl *>(subject);
    }

  public:
    struct Info {
      static inline unsigned getHashValue(const Reference &Val) {
        return llvm::hash_combine(Val.kind, Val.subject,
                                  Val.name.getAsOpaquePointer());
      }
      static bool isEqual(const Reference &LHS, const Reference &RHS) {
        return LHS.kind == RHS.kind && LHS.subject == RHS.subject &&
               LHS.name == RHS.name;
      }
    };
  };

private:
  DependencyRecorder &parent;

public:
  explicit DependencyCollector(DependencyRecorder &parent);
  ~DependencyCollector();

public:
  /// Registers a named reference from the current dependency scope to a member
  /// defined in the given \p subject type.
  ///
  /// Used member constraints are typically the by-product of direct lookups,
  /// where the name being looked up and the target of the lookup are known
  /// up front. A used member dependency causes the file to be rebuilt if the
  /// definition of that member changes in any way - via
  /// deletion, addition, or mutation of a member with that same name.
  void addUsedMember(DeclContext *subject, DeclBaseName name);
  /// Registers a reference from the current dependency scope to a
  /// "potential member" of the given \p subject type.
  ///
  /// A single potential member dependency can be thought of as many used member
  /// dependencies - one for each current member of the subject type, but also
  /// one for every member that will be added or removed from the type in the
  /// future. As such, these dependencies cause rebuilds when any members are
  /// added, removed, or changed in the \p subject type. It also indicates a
  /// dependency on the \p subject type's existence, so deleting the \p subject
  /// type will also cause a rebuild.
  ///
  /// These dependencies are most appropriate for protocol conformances,
  /// superclass constraints, and other requirements involving entire types.
  void addPotentialMember(DeclContext *subject);
  /// Registers that a conformance lookup on \p subject found none.
  void addAbsentConformance(DeclContext *subject);
  /// Registers a reference from the current dependency scope to a given
  /// top-level \p name.
  ///
  /// A top level dependency causes a rebuild when another top-level entity with
  /// that name is added, removed, or modified.
  void addTopLevelName(DeclBaseName name);
  /// Registers a reference from the current dependency scope to a given
  /// dynamic member \p name.
  ///
  /// A dynamic lookup dependency is a special kind of member dependency on
  /// a name that is found by \c AnyObject lookup.
  void addDynamicLookupName(DeclBaseName name);

  /// Registers that a lookup found \p decl, if read sets are recorded
  /// (`-swift-fgc-record-declarations`) and it is in a source file.
  void addDeclaration(const Decl *decl);

  /// Whether read sets are recorded.
  static bool recordsDeclarations();

public:
  /// Retrieves the dependency recorder that created this dependency collector.
  const DependencyRecorder &getRecorder() const { return parent; }
};

} // end namespace evaluator

} // end namespace swift

#endif // SWIFT_AST_DEPENDENCY_COLLECTOR_H
