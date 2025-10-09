add_llvm_library(LLVMOpaquePredicates MODULE BUILDTREE_ONLY
  OpaquePredicates.cpp

  PLUGIN_TOOL
  opt
)
