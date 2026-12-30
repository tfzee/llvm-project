#ifndef SUPEROPT_X86WRITEIR_H
#define SUPEROPT_X86WRITEIR_H

#include "superopt/Dag.h"

namespace llvm {
class Module;
} // namespace llvm

namespace superopt {

/// Adds a function to \p M that returns \p Root, as a program could compute it.
/// Uses intrinsics for X86 only if there is no other way. The inputs, with the
/// keys 0 .. \p NumInputs-1, are parameters. Returns false if an operation has
/// no counterpart.
bool writeFunction(llvm::Module &M, llvm::StringRef Name, llvm::StringRef CPU,
                   const Dag &D, NodeId Root, unsigned NumInputs);

} // namespace superopt

#endif
