//===- MultiCyclePass.cpp - Multi-Cycle Obfuscation Wrapper ---------------===//
//
// LLVM Multi-Cycle Obfuscation Pass
// Applies obfuscation passes multiple times for layered protection
//
//===----------------------------------------------------------------------===//

#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

// Command-line option for cycle count
static cl::opt<unsigned> CycleCount(
    "multi-cycle-count",
    cl::desc("Number of obfuscation cycles to apply"),
    cl::init(2));

/// MultiCyclePass - Applies a sequence of passes multiple times
class MultiCyclePass : public PassInfoMixin<MultiCyclePass> {
public:
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &MAM);
  
  static bool isRequired() { return true; }
};

PreservedAnalyses MultiCyclePass::run(Module &M, ModuleAnalysisManager &MAM) {
  errs() << "\n========================================\n";
  errs() << "Multi-Cycle Obfuscation Pass\n";
  errs() << "========================================\n";
  errs() << "Cycles: " << CycleCount << "\n";
  errs() << "Module: " << M.getName() << "\n\n";

  // Note: This is a placeholder/documentation pass
  // In practice, multi-cycle execution should be done via:
  // 1. opt's repeat syntax: -passes='3x(bogus-code-module)'
  // 2. Python CLI tool (obfs_tool.py with --cycles flag)
  // 3. PassBuilder pipeline: PB.parsePassPipeline("repeat<3>(bogus-code-module)")
  
  errs() << "NOTE: For multi-cycle obfuscation, use:\n";
  errs() << "  1. opt: -passes='repeat<" << CycleCount << ">(bogus-code-module)'\n";
  errs() << "  2. Python CLI: obfs_tool.py -c " << CycleCount << "\n";
  errs() << "  3. Pipeline API: PB.parsePassPipeline(\"repeat<N>(pass-name)\")\n";
  errs() << "\nThis pass serves as documentation and wrapper for multi-cycle concepts.\n";
  errs() << "========================================\n\n";

  // Return preserved to indicate we didn't modify anything
  // Real multi-cycle is handled by pipeline composition
  return PreservedAnalyses::all();
}

} // anonymous namespace

//-----------------------------------------------------------------------------
// New PM Registration
//-----------------------------------------------------------------------------
extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
  return {LLVM_PLUGIN_API_VERSION, "MultiCycle", LLVM_VERSION_STRING,
          [](PassBuilder &PB) {
            // Register as module pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &MPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "multi-cycle") {
                    MPM.addPass(MultiCyclePass());
                    return true;
                  }
                  return false;
                });
          }};
}
