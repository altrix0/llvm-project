add_llvm_library(LLVMInstructionSubstitution MODULE BUILDTREE_ONLY
  InstructionSubstitution.cpp

  PLUGIN_TOOL
  opt
)
