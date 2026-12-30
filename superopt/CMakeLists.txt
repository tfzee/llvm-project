# Built as part of LLVM: -DLLVM_EXTERNAL_PROJECTS=superopt
#                         -DLLVM_EXTERNAL_SUPEROPT_SOURCE_DIR=<path to this dir>

include_directories(include)

# Target independent core. Must not include target headers.
add_llvm_library(SuperoptCore STATIC BUILDTREE_ONLY
  lib/Core/Bits.cpp
  lib/Core/BruteForce.cpp
  lib/Core/Check.cpp
  lib/Core/Dag.cpp
  lib/Core/EGraph.cpp
  lib/Core/Equalities.cpp
  lib/Core/Findings.cpp
  lib/Core/GeneralSolver.cpp
  lib/Core/Limits.cpp
  lib/Core/Lookups.cpp
  lib/Core/Narrow.cpp
  lib/Core/Optimize.cpp
  lib/Core/Packs.cpp
  lib/Core/Parse.cpp
  lib/Core/Permutes.cpp
  lib/Core/Rules.cpp
  lib/Core/Sat.cpp
  lib/Core/Selection.cpp
  lib/Core/ShuffleSolver.cpp
  lib/Core/Shuffles.cpp
  lib/Core/Ternary.cpp
  lib/Core/TernarySolver.cpp
  lib/Core/UnusedBits.cpp
  lib/Core/Vectors.cpp
  lib/Core/WindowSearch.cpp

  LINK_COMPONENTS
  Support
  )

# Enumeration and proofs are too slow without optimization, even for tests.
# Precompiled headers cannot be shared between optimization levels.
set_source_files_properties(
  lib/Core/BruteForce.cpp
  lib/Core/Check.cpp
  lib/Core/GeneralSolver.cpp
  lib/Core/Narrow.cpp
  lib/Core/Sat.cpp
  lib/Core/ShuffleSolver.cpp
  lib/Core/TernarySolver.cpp
  lib/Core/Vectors.cpp
  PROPERTIES
  COMPILE_OPTIONS "-O2"
  SKIP_PRECOMPILE_HEADERS ON
  )

# The only part that touches X86 machine code.
add_llvm_library(SuperoptX86 STATIC BUILDTREE_ONLY
  lib/X86/FinalCode.cpp
  lib/X86/X86Costs.cpp
  lib/X86/X86Evex.cpp
  lib/X86/X86Export.cpp
  lib/X86/X86Facts.cpp
  lib/X86/X86Forms.cpp
  lib/X86/X86Import.cpp
  lib/X86/X86Loads.cpp
  lib/X86/X86Masks.cpp
  lib/X86/X86Resources.cpp
  lib/X86/X86Shuffles.cpp
  lib/X86/X86UnfoldLoads.cpp
  lib/X86/X86WriteIR.cpp

  LINK_COMPONENTS
  Analysis
  CodeGen
  CodeGenTypes
  Core
  MC
  MIRParser
  Support
  Target
  TargetParser
  X86

  LINK_LIBS
  SuperoptCore

  DEPENDS
  intrinsics_gen
  X86CommonTableGen
  )
target_include_directories(SuperoptX86 PRIVATE
  ${LLVM_MAIN_SRC_DIR}/lib/Target/X86
  ${LLVM_BINARY_DIR}/lib/Target/X86
  )

set(LLVM_LINK_COMPONENTS
  CodeGen
  CodeGenTypes
  Core
  MC
  MIRParser
  Support
  Target
  TargetParser
  X86
  )
add_llvm_tool(superopt
  tool/superopt.cpp

  DEPENDS
  intrinsics_gen
  )
target_link_libraries(superopt PRIVATE SuperoptX86 SuperoptCore)

if(LLVM_INCLUDE_TESTS)
  add_subdirectory(unittests)
  add_subdirectory(test)
endif()
