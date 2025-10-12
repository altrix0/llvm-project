#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/CommandLine.h"
#include <random>
#include <chrono>

using namespace llvm;

// Command line option for JSON export
static cl::opt<std::string> MetricsOutputFile(
    "bogus-metrics-file",
    cl::desc("Output file for BogusCode pass metrics (JSON format)"),
    cl::value_desc("filename"),
    cl::init(""));

namespace {

// Metrics structure for tracking obfuscation statistics
struct ObfuscationMetrics {
  unsigned originalSize = 0;
  unsigned newSize = 0;
  unsigned mulCount = 0;
  unsigned addCount = 0;
  unsigned xorCount = 0;
  unsigned subCount = 0;
  unsigned totalJunkInserted = 0;
  
  double getIRBloatPercent() const {
    if (originalSize == 0) return 0.0;
    return ((double)(newSize - originalSize) / originalSize) * 100.0;
  }
  
  void printMetrics(StringRef functionName) const {
    errs() << "=== BogusCode Metrics for " << functionName << " ===\n";
    errs() << "  Original size: " << originalSize << " instructions\n";
    errs() << "  New size: " << newSize << " instructions\n";
    errs() << "  IR bloat: " << getIRBloatPercent() << "%\n";
    errs() << "  Junk inserted: " << totalJunkInserted << " instructions\n";
    errs() << "    - Mul ops: " << mulCount << "\n";
    errs() << "    - Add ops: " << addCount << "\n";
    errs() << "    - Xor ops: " << xorCount << "\n";
    errs() << "    - Sub ops: " << subCount << "\n";
    errs() << "============================================\n";
  }
  
  json::Object toJSON(StringRef functionName) const {
    json::Object obj;
    obj["function"] = functionName.str();
    obj["original_size"] = originalSize;
    obj["new_size"] = newSize;
    obj["ir_bloat_percent"] = getIRBloatPercent();
    obj["total_junk_inserted"] = totalJunkInserted;
    
    json::Object junkTypes;
    junkTypes["mul"] = mulCount;
    junkTypes["add"] = addCount;
    junkTypes["xor"] = xorCount;
    junkTypes["sub"] = subCount;
    obj["junk_types"] = std::move(junkTypes);
    
    return obj;
  }
};

// Global metrics aggregator
static std::vector<ObfuscationMetrics> GlobalMetrics;

// Random number generator for junk variety
static std::mt19937 &getRNG() {
  static std::mt19937 rng(std::chrono::system_clock::now().time_since_epoch().count());
  return rng;
}

// Core transformation logic with enhanced metrics and junk variety
static bool runBogusCodeTransformation(Function &F, ObfuscationMetrics &metrics) {
  errs() << "Running BogusCodePass on function: " << F.getName() << "\n";
  
  // Count original instructions
  for (auto &B : F) {
    metrics.originalSize += B.size();
  }
  
  // Collect instructions to process (to avoid iterator invalidation)
  // Skip PHI nodes - they must remain grouped at the top of basic blocks
  SmallVector<Instruction *, 16> ToProcess;
  for (auto &B : F) {
    for (auto &I : B) {
      // Skip PHI nodes to avoid breaking LLVM IR invariants
      if (isa<PHINode>(I))
        continue;
      
      if (I.getType()->isIntegerTy()) {
        ToProcess.push_back(&I);
      }
    }
  }

  // Random distribution for junk variety (0-3 for different junk types)
  std::uniform_int_distribution<int> junkTypeDist(0, 3);
  auto &rng = getRNG();

  // Insert junk operations after integer-producing instructions
  for (auto *I : ToProcess) {
    IRBuilder<> builder(I->getParent());
    
    // Ensure we insert after all PHI nodes in the block
    Instruction *insertPoint = I->getNextNode();
    if (!insertPoint) {
      // If this is the last instruction (terminator), skip it
      continue;
    }
    
    builder.SetInsertPoint(insertPoint);
    
    // Randomly select junk type for variety
    int junkType = junkTypeDist(rng);
    
    switch (junkType) {
      case 0: {
        // Type 1: (value * 1) + 0
        auto *mul = builder.CreateMul(I, ConstantInt::get(I->getType(), 1), "bogus.mul");
        auto *add = builder.CreateAdd(mul, ConstantInt::get(I->getType(), 0), "bogus.add");
        (void)add;
        metrics.mulCount++;
        metrics.addCount++;
        metrics.totalJunkInserted += 2;
        break;
      }
      case 1: {
        // Type 2: value XOR 0
        auto *xorOp = builder.CreateXor(I, ConstantInt::get(I->getType(), 0), "bogus.xor");
        (void)xorOp;
        metrics.xorCount++;
        metrics.totalJunkInserted++;
        break;
      }
      case 2: {
        // Type 3: (value - 0) * 1
        auto *sub = builder.CreateSub(I, ConstantInt::get(I->getType(), 0), "bogus.sub");
        auto *mul = builder.CreateMul(sub, ConstantInt::get(I->getType(), 1), "bogus.mul");
        (void)mul;
        metrics.subCount++;
        metrics.mulCount++;
        metrics.totalJunkInserted += 2;
        break;
      }
      case 3: {
        // Type 4: (value + 0) XOR 0
        auto *add = builder.CreateAdd(I, ConstantInt::get(I->getType(), 0), "bogus.add");
        auto *xorOp = builder.CreateXor(add, ConstantInt::get(I->getType(), 0), "bogus.xor");
        (void)xorOp;
        metrics.addCount++;
        metrics.xorCount++;
        metrics.totalJunkInserted += 2;
        break;
      }
    }
  }

  // Count new instructions
  for (auto &B : F) {
    metrics.newSize += B.size();
  }

  metrics.printMetrics(F.getName());
  return metrics.totalJunkInserted > 0; // IR modified if we inserted something
}

// New Pass Manager implementation
struct BogusCodePass : public PassInfoMixin<BogusCodePass> {
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
    ObfuscationMetrics metrics;
    bool modified = runBogusCodeTransformation(F, metrics);
    
    // Store metrics globally for JSON export
    GlobalMetrics.push_back(metrics);
    
    if (modified)
      return PreservedAnalyses::none();
    return PreservedAnalyses::all();
  }
  
  static bool isRequired() { return true; }
};

// Function to export all metrics to JSON file
static void exportMetricsToJSON(StringRef filename) {
  std::error_code EC;
  raw_fd_ostream OS(filename, EC, sys::fs::OF_Text);
  
  if (EC) {
    errs() << "Error opening metrics file: " << EC.message() << "\n";
    return;
  }
  
  json::Array metricsArray;
  unsigned funcIdx = 0;
  for (const auto &m : GlobalMetrics) {
    std::string funcName = "function_" + std::to_string(funcIdx++);
    metricsArray.push_back(m.toJSON(funcName));
  }
  
  json::Object root;
  root["obfuscation_metrics"] = std::move(metricsArray);
  
  // Calculate aggregate stats
  unsigned totalOrigSize = 0, totalNewSize = 0, totalJunk = 0;
  unsigned totalMul = 0, totalAdd = 0, totalXor = 0, totalSub = 0;
  for (const auto &m : GlobalMetrics) {
    totalOrigSize += m.originalSize;
    totalNewSize += m.newSize;
    totalJunk += m.totalJunkInserted;
    totalMul += m.mulCount;
    totalAdd += m.addCount;
    totalXor += m.xorCount;
    totalSub += m.subCount;
  }
  
  json::Object summary;
  summary["total_functions_processed"] = (int64_t)GlobalMetrics.size();
  summary["total_original_instructions"] = totalOrigSize;
  summary["total_new_instructions"] = totalNewSize;
  summary["total_junk_inserted"] = totalJunk;
  summary["overall_bloat_percent"] = totalOrigSize > 0 
    ? ((double)(totalNewSize - totalOrigSize) / totalOrigSize) * 100.0 
    : 0.0;
  
  json::Object junkTypeSummary;
  junkTypeSummary["mul"] = totalMul;
  junkTypeSummary["add"] = totalAdd;
  junkTypeSummary["xor"] = totalXor;
  junkTypeSummary["sub"] = totalSub;
  summary["junk_type_totals"] = std::move(junkTypeSummary);
  
  root["summary"] = std::move(summary);
  
  OS << json::Value(std::move(root)) << "\n";
  errs() << "Metrics exported to " << filename << "\n";
}

// Module pass to finalize and export metrics
struct BogusCodeModulePass : public PassInfoMixin<BogusCodeModulePass> {
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM) {
    // Run the function pass on all functions
    bool modified = false;
    for (auto &F : M) {
      if (!F.isDeclaration()) {
        ObfuscationMetrics metrics;
        if (runBogusCodeTransformation(F, metrics)) {
          GlobalMetrics.push_back(metrics);
          modified = true;
        }
      }
    }
    
    // Export metrics if filename is specified
    if (!MetricsOutputFile.empty()) {
      exportMetricsToJSON(MetricsOutputFile);
    }
    
    return modified ? PreservedAnalyses::none() : PreservedAnalyses::all();
  }
};

} // end anonymous namespace

// Plugin registration for new pass manager
extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
  return {LLVM_PLUGIN_API_VERSION, "BogusCode", LLVM_VERSION_STRING,
          [](PassBuilder &PB) {
            // Register function pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "bogus-code") {
                    FPM.addPass(BogusCodePass());
                    return true;
                  }
                  return false;
                });
            
            // Register module pass (for batch processing with metrics export)
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &MPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "bogus-code-module") {
                    MPM.addPass(BogusCodeModulePass());
                    return true;
                  }
                  return false;
                });
          }};
}
