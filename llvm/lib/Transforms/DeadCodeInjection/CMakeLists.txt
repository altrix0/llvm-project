add_llvm_library(LLVMDeadCodeInjection MODULE BUILDTREE_ONLY
  DeadCodeInjection.cpp

  PLUGIN_TOOL
  opt
)
