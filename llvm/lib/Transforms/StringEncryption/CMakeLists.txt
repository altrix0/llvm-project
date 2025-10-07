add_llvm_library(LLVMStringEncryption MODULE BUILDTREE_ONLY
  StringEncryptionPass.cpp

  PLUGIN_TOOL
  opt
)

# Make this a true plugin that doesn't link LLVM libraries statically
# to avoid duplicate CommandLine option registration
set_target_properties(LLVMStringEncryption PROPERTIES
  LINK_FLAGS "-Wl,--as-needed"
)
