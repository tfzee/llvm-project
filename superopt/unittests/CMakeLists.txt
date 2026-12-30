add_custom_target(SuperoptUnitTests)

set(LLVM_LINK_COMPONENTS
  CodeGen
  CodeGenTypes
  Core
  MC
  Support
  Target
  TargetParser
  X86
  )
add_unittest(SuperoptUnitTests SuperoptTests
  BitsTest.cpp
  CheckTest.cpp
  EqualitiesTest.cpp
  FactsTest.cpp
  GeneralSolverTest.cpp
  HostSemanticsTest.cpp
  LimitsTest.cpp
  OptimizeTest.cpp
  ShuffleSolverTest.cpp
  VectorsTest.cpp
  WindowTest.cpp
  X86InstructionsTest.cpp
  X86ShuffleTest.cpp

  DEPENDS
  intrinsics_gen
  )
target_link_libraries(SuperoptTests PRIVATE SuperoptX86 SuperoptCore)
target_include_directories(SuperoptTests PRIVATE
  ${LLVM_EXTERNAL_SUPEROPT_SOURCE_DIR}/lib/Core
  ${LLVM_EXTERNAL_SUPEROPT_SOURCE_DIR}/lib/X86
  ${LLVM_MAIN_SRC_DIR}/lib/Target/X86
  ${LLVM_BINARY_DIR}/lib/Target/X86
  )
