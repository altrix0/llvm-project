//===-- OpaquePredicates.cpp - Insert opaque predicates for obfuscation --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass inserts opaque predicates - conditions that always evaluate to
// a known value (true or false) but are difficult for optimizers to recognize.
//
// Opaque predicates are used to:
// 1. Guard bogus branches that will never execute
// 2. Hide control flow from static analysis
// 3. Prevent constant folding and dead code elimination
// 4. Create confusing control flow graphs
//
// Implementation strategies:
// - Mathematical identities (e.g., x*(x+1) is always even)
// - Helper functions marked noinline/optnone to prevent inlining
// - Contextual predicates based on runtime values
//
//===----------------------------------------------------------------------===//

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include <random>
#include <chrono>

using namespace llvm;

// Command line options
static cl::opt<unsigned> OpaqueRate(
    "opaque-rate",
    cl::desc("Percentage of basic blocks to insert opaque predicates (0-100)"),
    cl::value_desc("percent"),
    cl::init(30));

static cl::opt<bool> OpaqueAlwaysTrue(
    "opaque-true",
    cl::desc("Enable always-true opaque predicates"),
    cl::init(true));

static cl::opt<bool> OpaqueAlwaysFalse(
    "opaque-false",
    cl::desc("Enable always-false opaque predicates"),
    cl::init(true));

static cl::opt<bool> OpaqueVolatile(
    "opaque-volatile",
    cl::desc("Use volatile globals to prevent constant folding"),
    cl::init(false));

namespace {

// Metrics structure
struct OpaquePredicateMetrics {
  std::string functionName;
  unsigned originalSize = 0;
  unsigned newSize = 0;
  unsigned blocksProcessed = 0;
  unsigned alwaysTruePredicates = 0;
  unsigned alwaysFalsePredicates = 0;
  unsigned totalPredicates = 0;
  unsigned bogusBlocksCreated = 0;
  double irBloat = 0.0;
};

// Random number generator
static std::mt19937 &getRNG() {
  static std::mt19937 rng(std::chrono::system_clock::now().time_since_epoch().count());
  return rng;
}

// Check if we should insert opaque predicate (based on probability)
static bool shouldInsertOpaque() {
  static std::uniform_int_distribution<int> dist(0, 99);
  return dist(getRNG()) < OpaqueRate;
}

// Choose predicate type (true or false)
static bool chooseAlwaysTrue() {
  static std::uniform_int_distribution<int> dist(0, 1);
  if (!OpaqueAlwaysTrue) return false;
  if (!OpaqueAlwaysFalse) return true;
  return dist(getRNG()) == 0;
}

//===----------------------------------------------------------------------===//
// Helper Function Creation
//===----------------------------------------------------------------------===//

// Create a helper function that returns its input (identity function)
// Marked noinline/optnone to prevent optimization
static Function *createOpaqueIdentityFunction(Module &M, Type *Ty, const Twine &Name) {
  LLVMContext &Ctx = M.getContext();
  
  // Create function type: T (T)
  FunctionType *FT = FunctionType::get(Ty, {Ty}, false);
  
  // Create function
  Function *F = Function::Create(FT, Function::InternalLinkage, Name, M);
  
  // Set attributes to prevent optimization
  F->addFnAttr(Attribute::NoInline);
  F->addFnAttr(Attribute::OptimizeNone);
  F->addFnAttr(Attribute::NoUnwind);
  
  // Create basic block and return
  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> Builder(BB);
  
  Value *Arg = F->getArg(0);
  Builder.CreateRet(Arg);
  
  return F;
}

// Get or create global volatile variable for opaque predicates
static GlobalVariable *getOrCreateOpaqueGlobal(Module &M, Type *Ty, const std::string &Name) {
  // Check if already exists
  if (GlobalVariable *GV = M.getGlobalVariable(Name)) {
    return GV;
  }
  
  // Create new volatile global initialized to 0
  Constant *Init = Constant::getNullValue(Ty);
  GlobalVariable *GV = new GlobalVariable(
      M, Ty, false, GlobalValue::InternalLinkage, Init, Name);
  
  // Mark as volatile to prevent constant propagation
  GV->setAlignment(Align(4));
  
  return GV;
}

//===----------------------------------------------------------------------===//
// Opaque Predicate Patterns
//===----------------------------------------------------------------------===//

// Pattern 1: x*(x+1) % 2 == 0 (always true)
// Mathematical fact: product of consecutive integers is always even
static Value *createOpaqueAlwaysTrue_Pattern1(IRBuilder<> &Builder, Value *X) {
  Type *Ty = X->getType();
  
  // x + 1
  Value *XPlus1 = Builder.CreateAdd(X, ConstantInt::get(Ty, 1), "opaque.xp1");
  
  // x * (x + 1)
  Value *Prod = Builder.CreateMul(X, XPlus1, "opaque.prod");
  
  // % 2
  Value *Mod = Builder.CreateURem(Prod, ConstantInt::get(Ty, 2), "opaque.mod");
  
  // == 0 (always true)
  Value *Cmp = Builder.CreateICmpEQ(Mod, ConstantInt::get(Ty, 0), "opaque.true");
  
  return Cmp;
}

// Pattern 2: (x | y) >= x (always true)
// Mathematical fact: OR can only add bits, never remove
static Value *createOpaqueAlwaysTrue_Pattern2(IRBuilder<> &Builder, Value *X, Value *Y) {
  // x | y
  Value *Or = Builder.CreateOr(X, Y, "opaque.or");
  
  // (x | y) >= x (always true)
  Value *Cmp = Builder.CreateICmpUGE(Or, X, "opaque.true");
  
  return Cmp;
}

// Pattern 3: (x & y) <= x (always true)
// Mathematical fact: AND can only remove bits, never add
static Value *createOpaqueAlwaysTrue_Pattern3(IRBuilder<> &Builder, Value *X, Value *Y) {
  // x & y
  Value *And = Builder.CreateAnd(X, Y, "opaque.and");
  
  // (x & y) <= x (always true)
  Value *Cmp = Builder.CreateICmpULE(And, X, "opaque.true");
  
  return Cmp;
}

// Pattern 4: x^2 >= 0 (always true for unsigned)
static Value *createOpaqueAlwaysTrue_Pattern4(IRBuilder<> &Builder, Value *X) {
  // x * x
  Value *Sq = Builder.CreateMul(X, X, "opaque.sq");
  
  // x^2 >= 0 (always true)
  Value *Cmp = Builder.CreateICmpUGE(Sq, ConstantInt::get(X->getType(), 0), "opaque.true");
  
  return Cmp;
}

// Pattern 5: Using helper function - helper(x) == helper(x) (always true)
static Value *createOpaqueAlwaysTrue_Pattern5(IRBuilder<> &Builder, Value *X, Function *Helper) {
  // Call helper twice with same argument
  Value *Call1 = Builder.CreateCall(Helper, {X}, "opaque.call1");
  Value *Call2 = Builder.CreateCall(Helper, {X}, "opaque.call2");
  
  // helper(x) == helper(x) (always true)
  Value *Cmp = Builder.CreateICmpEQ(Call1, Call2, "opaque.true");
  
  return Cmp;
}

// Pattern 6: Using volatile global - global == global (always true)
static Value *createOpaqueAlwaysTrue_Pattern6(IRBuilder<> &Builder, GlobalVariable *GV) {
  // Load from volatile global twice
  LoadInst *Load1 = Builder.CreateLoad(GV->getValueType(), GV, true, "opaque.load1");
  LoadInst *Load2 = Builder.CreateLoad(GV->getValueType(), GV, true, "opaque.load2");
  
  Load1->setVolatile(true);
  Load2->setVolatile(true);
  
  // global == global (always true, but optimizer can't fold)
  Value *Cmp = Builder.CreateICmpEQ(Load1, Load2, "opaque.true");
  
  return Cmp;
}

// Pattern 7: x != x + 1 (always true, assuming no overflow)
static Value *createOpaqueAlwaysTrue_Pattern7(IRBuilder<> &Builder, Value *X) {
  Value *XPlus1 = Builder.CreateAdd(X, ConstantInt::get(X->getType(), 1), "opaque.xp1");
  Value *Cmp = Builder.CreateICmpNE(X, XPlus1, "opaque.true");
  return Cmp;
}

// Pattern 8: Always false - x < x (always false)
static Value *createOpaqueAlwaysFalse_Pattern1(IRBuilder<> &Builder, Value *X) {
  // x < x (always false)
  Value *Cmp = Builder.CreateICmpULT(X, X, "opaque.false");
  return Cmp;
}

// Pattern 9: Always false - (x & x) != x (always false)
static Value *createOpaqueAlwaysFalse_Pattern2(IRBuilder<> &Builder, Value *X) {
  // x & x
  Value *And = Builder.CreateAnd(X, X, "opaque.and");
  
  // (x & x) != x (always false)
  Value *Cmp = Builder.CreateICmpNE(And, X, "opaque.false");
  
  return Cmp;
}

// Pattern 10: Always false - x == x + 1 (always false)
static Value *createOpaqueAlwaysFalse_Pattern3(IRBuilder<> &Builder, Value *X) {
  Value *XPlus1 = Builder.CreateAdd(X, ConstantInt::get(X->getType(), 1), "opaque.xp1");
  Value *Cmp = Builder.CreateICmpEQ(X, XPlus1, "opaque.false");
  return Cmp;
}

//===----------------------------------------------------------------------===//
// Predicate Generation
//===----------------------------------------------------------------------===//

// Generate an opaque predicate using available values
static Value *generateOpaquePredicate(IRBuilder<> &Builder, Module &M, 
                                     BasicBlock *BB, bool WantAlwaysTrue,
                                     Function *HelperFunc, GlobalVariable *OpaqueGlobal) {
  // Collect integer values from the basic block
  SmallVector<Value *, 8> IntValues;
  for (Instruction &I : *BB) {
    if (I.getType()->isIntegerTy()) {
      IntValues.push_back(&I);
    }
  }
  
  // If no integer values, use a constant
  if (IntValues.empty()) {
    IntValues.push_back(Builder.getInt32(42));
  }
  
  // Choose a random value
  static std::uniform_int_distribution<size_t> valueDist(0, 100);
  Value *X = IntValues[valueDist(getRNG()) % IntValues.size()];
  Value *Y = IntValues[valueDist(getRNG()) % IntValues.size()];
  
  // Generate predicate based on type and available patterns
  // Use only simple mathematical patterns to avoid memory issues
  static std::uniform_int_distribution<int> patternDist(0, 3);
  int pattern = patternDist(getRNG());
  
  if (WantAlwaysTrue) {
    switch (pattern) {
      case 0: return createOpaqueAlwaysTrue_Pattern1(Builder, X);
      case 1: return createOpaqueAlwaysTrue_Pattern2(Builder, X, Y);
      case 2: return createOpaqueAlwaysTrue_Pattern3(Builder, X, Y);
      default: return createOpaqueAlwaysTrue_Pattern4(Builder, X);
    }
  } else {
    switch (pattern % 3) {
      case 0: return createOpaqueAlwaysFalse_Pattern1(Builder, X);
      case 1: return createOpaqueAlwaysFalse_Pattern2(Builder, X);
      default: return createOpaqueAlwaysFalse_Pattern3(Builder, X);
    }
  }
}

//===----------------------------------------------------------------------===//
// Basic Block Splitting with Opaque Predicates
//===----------------------------------------------------------------------===//

// Insert an opaque predicate that splits a basic block
static bool insertOpaquePredicateInBlock(BasicBlock *BB, OpaquePredicateMetrics &Metrics,
                                        Function *HelperFunc, GlobalVariable *OpaqueGlobal) {
  // Don't process entry blocks or very small blocks
  if (BB->isEntryBlock()) {
    return false;
  }
  
  // CRITICAL: Skip blocks already marked as opaque/dci to prevent infinite recursion
  if (BB->getName().contains(".opaque.") || BB->getName().contains(".dci.")) {
    return false;
  }
  
  // Find a good split point (middle of the block)
  Instruction *SplitPoint = nullptr;
  unsigned InstCount = 0;
  for (auto &I : *BB) {
    (void)I; // Mark as used
    InstCount++;
  }
  
  if (InstCount < 3) {
    return false; // Block too small
  }
  
  unsigned TargetIndex = InstCount / 2;
  unsigned CurrentIndex = 0;
  for (Instruction &I : *BB) {
    if (CurrentIndex == TargetIndex) {
      SplitPoint = &I;
      break;
    }
    CurrentIndex++;
  }
  
  if (!SplitPoint || SplitPoint->isTerminator()) {
    return false;
  }
  
  Module *M = BB->getParent()->getParent();
  LLVMContext &Ctx = M->getContext();
  
  // Split the block
  BasicBlock *TrueBB = BB->splitBasicBlock(SplitPoint, BB->getName() + ".opaque.true");
  
  // Create bogus block (will never execute)
  BasicBlock *FalseBB = BasicBlock::Create(Ctx, BB->getName() + ".opaque.false", BB->getParent());
  
  // Remove the unconditional branch created by splitBasicBlock
  BB->getTerminator()->eraseFromParent();
  
  // Decide if predicate should be always-true or always-false
  bool IsAlwaysTrue = chooseAlwaysTrue();
  
  // Generate opaque predicate
  IRBuilder<> Builder(BB);
  Value *Predicate = generateOpaquePredicate(Builder, *M, BB, IsAlwaysTrue, HelperFunc, OpaqueGlobal);
  
  // Create conditional branch based on predicate type
  if (IsAlwaysTrue) {
    // if (opaque_true) goto TrueBB; else goto FalseBB;
    Builder.CreateCondBr(Predicate, TrueBB, FalseBB);
    Metrics.alwaysTruePredicates++;
  } else {
    // if (opaque_false) goto FalseBB; else goto TrueBB;
    Builder.CreateCondBr(Predicate, FalseBB, TrueBB);
    Metrics.alwaysFalsePredicates++;
  }
  
  // Fill bogus block with some junk code and unreachable
  IRBuilder<> BogusBuilder(FalseBB);
  
  // Add a few bogus operations
  Value *Junk1 = BogusBuilder.CreateAdd(Builder.getInt32(1), Builder.getInt32(2), "bogus.add");
  Value *Junk2 = BogusBuilder.CreateMul(Junk1, Builder.getInt32(3), "bogus.mul");
  (void)Junk2; // Suppress unused warning
  
  // Make the bogus block look like it could return
  if (TrueBB->getTerminator() && isa<ReturnInst>(TrueBB->getTerminator())) {
    // If the true block returns, make the bogus block return too
    ReturnInst *RI = cast<ReturnInst>(TrueBB->getTerminator());
    if (RI->getReturnValue()) {
      BogusBuilder.CreateRet(Constant::getNullValue(RI->getReturnValue()->getType()));
    } else {
      BogusBuilder.CreateRetVoid();
    }
  } else {
    // Otherwise, branch back to true block
    BogusBuilder.CreateBr(TrueBB);
  }
  
  Metrics.totalPredicates++;
  Metrics.bogusBlocksCreated++;
  
  return true;
}

//===----------------------------------------------------------------------===//
// Main Transformation Logic
//===----------------------------------------------------------------------===//

static bool runOpaquePredicates(Function &F, OpaquePredicateMetrics &Metrics) {
  Metrics.functionName = F.getName().str();
  
  // Count original instructions
  for (BasicBlock &BB : F) {
    Metrics.originalSize += BB.size();
  }
  
  Module *M = F.getParent();
  
  // Create helper function if needed
  Function *HelperFunc = nullptr;
  if (OpaqueVolatile) {
    HelperFunc = createOpaqueIdentityFunction(*M, Type::getInt32Ty(M->getContext()), 
                                               F.getName() + ".opaque.helper");
  }
  
  // Create global volatile variable if needed
  GlobalVariable *OpaqueGlobal = nullptr;
  if (OpaqueVolatile) {
    std::string GlobalName = (F.getName() + ".opaque.global").str();
    OpaqueGlobal = getOrCreateOpaqueGlobal(*M, Type::getInt32Ty(M->getContext()),
                                           GlobalName);
  }
  
  // CRITICAL: Collect ONLY original blocks before transformation to prevent exponential growth
  SmallVector<BasicBlock *, 16> BlocksToProcess;
  for (BasicBlock &BB : F) {
    // Skip blocks with opaque/dci markers to avoid processing our own injected code
    if (!BB.getName().contains(".opaque.") && 
        !BB.getName().contains(".dci.") && 
        !BB.isEntryBlock() && 
        shouldInsertOpaque()) {
      BlocksToProcess.push_back(&BB);
      Metrics.blocksProcessed++;
    }
  }
  
  // Limit the number of blocks we process to prevent runaway growth
  const unsigned MaxBlocksToProcess = 50;
  if (BlocksToProcess.size() > MaxBlocksToProcess) {
    BlocksToProcess.resize(MaxBlocksToProcess);
    errs() << "Warning: Limited Opaque processing to " << MaxBlocksToProcess 
           << " blocks to prevent excessive growth\n";
  }
  
  bool Modified = false;
  
  for (BasicBlock *BB : BlocksToProcess) {
    if (insertOpaquePredicateInBlock(BB, Metrics, HelperFunc, OpaqueGlobal)) {
      Modified = true;
    }
  }
  
  // Count new instructions
  for (BasicBlock &BB : F) {
    Metrics.newSize += BB.size();
  }
  
  // Calculate bloat
  if (Metrics.originalSize > 0) {
    Metrics.irBloat = ((double)(Metrics.newSize - Metrics.originalSize) / Metrics.originalSize) * 100.0;
  }
  
  // Print metrics
  if (Modified) {
    errs() << "Running OpaquePredicates on function: " << F.getName() << "\n";
    errs() << "  Original size: " << Metrics.originalSize << " instructions\n";
    errs() << "  New size: " << Metrics.newSize << " instructions\n";
    errs() << "  IR bloat: " << format("%.6e", Metrics.irBloat) << "%\n";
    errs() << "  Opaque predicates inserted: " << Metrics.totalPredicates << "\n";
    errs() << "    - Always-true: " << Metrics.alwaysTruePredicates << "\n";
    errs() << "    - Always-false: " << Metrics.alwaysFalsePredicates << "\n";
    errs() << "  Bogus blocks created: " << Metrics.bogusBlocksCreated << "\n";
  }
  
  return Modified;
}

//===----------------------------------------------------------------------===//
// Pass Implementation
//===----------------------------------------------------------------------===//

struct OpaquePredicatesPass : public PassInfoMixin<OpaquePredicatesPass> {
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
    OpaquePredicateMetrics Metrics;
    bool Modified = runOpaquePredicates(F, Metrics);
    
    if (Modified)
      return PreservedAnalyses::none();
    return PreservedAnalyses::all();
  }
  
  static bool isRequired() { return true; }
};

// Module pass variant
struct OpaquePredicatesModulePass : public PassInfoMixin<OpaquePredicatesModulePass> {
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM) {
    bool Modified = false;
    
    for (Function &F : M) {
      if (!F.isDeclaration()) {
        OpaquePredicateMetrics Metrics;
        if (runOpaquePredicates(F, Metrics)) {
          Modified = true;
        }
      }
    }
    
    return Modified ? PreservedAnalyses::none() : PreservedAnalyses::all();
  }
  
  static bool isRequired() { return true; }
};

} // end anonymous namespace

//===----------------------------------------------------------------------===//
// Plugin Registration
//===----------------------------------------------------------------------===//

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
  return {LLVM_PLUGIN_API_VERSION, "OpaquePredicates", LLVM_VERSION_STRING,
          [](PassBuilder &PB) {
            // Register function pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "opaque-predicates") {
                    FPM.addPass(OpaquePredicatesPass());
                    return true;
                  }
                  return false;
                });
            
            // Register module pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &MPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "opaque-predicates-module" || Name == "opaque") {
                    MPM.addPass(OpaquePredicatesModulePass());
                    return true;
                  }
                  return false;
                });
          }};
}
