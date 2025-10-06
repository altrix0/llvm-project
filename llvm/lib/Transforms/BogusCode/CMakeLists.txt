add_llvm_library(LLVMBogusCode MODULE BUILDTREE_ONLY
  BogusCodePass.cpp

  PLUGIN_TOOL
  opt
)
