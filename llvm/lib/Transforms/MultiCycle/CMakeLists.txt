add_llvm_library(LLVMMultiCycle MODULE BUILDTREE_ONLY
  MultiCyclePass.cpp

  PLUGIN_TOOL
  opt
)
