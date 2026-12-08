# The fine-grained caching planner: fgc-slice's slicer, built from a
# fine-grained-caching checkout, for the dependency scanner's views of a
# module's files (-scan-dependencies-fgc-module-root). Without syntax IDs,
# which the planner's keys need and views don't.
set(SWIFT_FGC_PLANNER_SOURCES "${SWIFT_SOURCE_DIR}/../fine-grained-caching/Sources"
  CACHE PATH "The Sources directory of the fine-grained-caching checkout")
if(NOT EXISTS "${SWIFT_FGC_PLANNER_SOURCES}/FGCSlice/FileViews.swift")
  message(FATAL_ERROR
    "No fine-grained caching planner in '${SWIFT_FGC_PLANNER_SOURCES}' "
    "(set SWIFT_FGC_PLANNER_SOURCES)")
endif()

file(GLOB _fgc_keys_sources CONFIGURE_DEPENDS
  "${SWIFT_FGC_PLANNER_SOURCES}/FGCKeys/*.swift")

add_pure_swift_host_library(FGCKeys STATIC
  ${_fgc_keys_sources}

  SWIFT_DEPENDENCIES
    _CompilerSwiftSyntax
    _CompilerSwiftParser
    _CompilerSwiftSyntaxCAS
)
target_compile_options(FGCKeys PRIVATE
  "$<$<COMPILE_LANGUAGE:Swift>:-DFGC_WITHOUT_SYNTAX_IDS>"
  "$<$<COMPILE_LANGUAGE:Swift>:SHELL:-package-name fgc>")

add_pure_swift_host_library(FGCSlice STATIC
  "${SWIFT_FGC_PLANNER_SOURCES}/FGCSlice/Canonical.swift"
  "${SWIFT_FGC_PLANNER_SOURCES}/FGCSlice/FileViews.swift"
  "${SWIFT_FGC_PLANNER_SOURCES}/FGCSlice/Slicer.swift"
  "${SWIFT_FGC_PLANNER_SOURCES}/FGCSlice/TreeSliceWriter.swift"
  "${SWIFT_FGC_PLANNER_SOURCES}/FGCSlice/ViewChanges.swift"
  "${SWIFT_FGC_PLANNER_SOURCES}/FGCSlice/Writer.swift"

  SWIFT_DEPENDENCIES
    FGCKeys
    _CompilerSwiftSyntax
    _CompilerSwiftParser
)
target_compile_options(FGCSlice PRIVATE
  "$<$<COMPILE_LANGUAGE:Swift>:SHELL:-package-name fgc>")
