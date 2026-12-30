import os

import lit.formats

from lit.llvm import llvm_config
from lit.llvm.subst import FindTool, ToolSubst

config.name = "superopt"
config.test_format = lit.formats.ShTest()
config.suffixes = [".mir", ".test"]
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = config.superopt_obj_root

# Functions of a test must not depend on each other. reuse.mir tests that they
# can, as superopt-with-reuse.
llvm_config.add_tool_substitutions(
    [
        ToolSubst("superopt-with-reuse", command=FindTool("superopt")),
        ToolSubst("superopt", extra_args=["--no-reuse"]),
        "FileCheck",
        "not",
    ],
    config.llvm_tools_dir,
)
config.substitutions.append(
    (
        "%unittests",
        os.path.join(config.superopt_obj_root, "..", "unittests", "SuperoptTests"),
    )
)
