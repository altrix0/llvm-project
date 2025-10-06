add_llvm_library(LLVMStringEncryption MODULE
  StringEncryptionPass.cpp

  PLUGIN_TOOL
  opt
)

# Minimal linking - only what we absolutely need
target_link_libraries(LLVMStringEncryption PRIVATE
  LLVMCore
  LLVMSupport
)
