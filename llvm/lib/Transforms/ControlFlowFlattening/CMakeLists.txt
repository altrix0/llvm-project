add_llvm_library(LLVMControlFlowFlattening MODULE BUILDTREE_ONLY
  ControlFlowFlattening.cpp

  PLUGIN_TOOL
  opt
)
