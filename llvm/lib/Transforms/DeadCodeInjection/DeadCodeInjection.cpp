//===-- DeadCodeInjection.cpp - Inject dead code with opaque predicates --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass injects dead code (bogus states/edges) guarded by opaque predicates.
// Dead code will never execute but appears reachable to static analysis tools.
//
// Features:
// 1. Insert bogus basic blocks with fake computations
// 2. Guard them with opaque predicates (always false)
// 3. Add irrelevant side computations that look meaningful
// 4. Create fake loops and conditionals
// 5. Add fake function calls (to non-existent or dummy functions)
//
// This complements control flow flattening and opaque predicates by adding
// noise to the CFG and making reverse engineering harder.
//
//===----------------------------------------------------------------------===//

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include <random>
#include <chrono>

using namespace llvm;

// Command line options
static cl::opt<unsigned> DCIRate(
    "dci-rate",
    cl::desc("Percentage of basic blocks to inject dead code (0-100)"),
    cl::value_desc("percent"),
    cl::init(30));

static cl::opt<unsigned> DCIComplexity(
    "dci-complexity",
    cl::desc("Complexity level of injected dead code (1-5)"),
    cl::value_desc("level"),
    cl::init(3));

static cl::opt<bool> DCIUseFakeCalls(
    "dci-fake-calls",
    cl::desc("Insert fake function calls in dead code"),
    cl::init(true));

static cl::opt<bool> DCIUseFakeLoops(
    "dci-fake-loops",
    cl::desc("Insert fake loops in dead code"),
    cl::init(true));

namespace {

// Metrics structure
struct DeadCodeInjectionMetrics {
  std::string functionName;
  unsigned originalSize = 0;
  unsigned newSize = 0;
  unsigned blocksProcessed = 0;
  unsigned deadBlocksInjected = 0;
  unsigned deadInstructionsInjected = 0;
  unsigned fakeCallsInjected = 0;
  unsigned fakeLoopsInjected = 0;
  double irBloat = 0.0;
};

// Random number generator
static std::mt19937 &getRNG() {
  static std::mt19937 rng(std::chrono::system_clock::now().time_since_epoch().count());
  return rng;
}

// Check if we should inject dead code (based on probability)
static bool shouldInjectDeadCode() {
  static std::uniform_int_distribution<int> dist(0, 99);
  return dist(getRNG()) < DCIRate;
}

//===----------------------------------------------------------------------===//
// Opaque Predicate Generation (always-false)
//===----------------------------------------------------------------------===//

// Create an always-false opaque predicate using mathematical identity
// Pattern: x < x (always false)
static Value *createOpaqueAlwaysFalse_Simple(IRBuilder<> &Builder, Value *X) {
  return Builder.CreateICmpULT(X, X, "dci.false");
}

// Pattern: (x & x) != x (always false)
static Value *createOpaqueAlwaysFalse_And(IRBuilder<> &Builder, Value *X) {
  Value *And = Builder.CreateAnd(X, X, "dci.and");
  return Builder.CreateICmpNE(And, X, "dci.false");
}

// Pattern: x == x + 1 (always false, assuming no overflow)
static Value *createOpaqueAlwaysFalse_AddOne(IRBuilder<> &Builder, Value *X) {
  Value *XPlus1 = Builder.CreateAdd(X, ConstantInt::get(X->getType(), 1), "dci.xp1");
  return Builder.CreateICmpEQ(X, XPlus1, "dci.false");
}

// Pattern: (x | 0) != x (always false)
static Value *createOpaqueAlwaysFalse_Or(IRBuilder<> &Builder, Value *X) {
  Value *Or = Builder.CreateOr(X, ConstantInt::get(X->getType(), 0), "dci.or");
  return Builder.CreateICmpNE(Or, X, "dci.false");
}

// Generate an always-false opaque predicate
static Value *generateOpaqueAlwaysFalse(IRBuilder<> &Builder, BasicBlock *BB) {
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
  
  // Choose a random pattern
  static std::uniform_int_distribution<int> patternDist(0, 3);
  int pattern = patternDist(getRNG());
  
  switch (pattern) {
    case 0: return createOpaqueAlwaysFalse_Simple(Builder, X);
    case 1: return createOpaqueAlwaysFalse_And(Builder, X);
    case 2: return createOpaqueAlwaysFalse_AddOne(Builder, X);
    default: return createOpaqueAlwaysFalse_Or(Builder, X);
  }
}

//===----------------------------------------------------------------------===//
// Dead Code Generation Patterns
//===----------------------------------------------------------------------===//

// Generate random arithmetic operations
static Value *generateBogusArithmetic(IRBuilder<> &Builder, Value *V1, Value *V2, 
                                     unsigned &InstrCount) {
  static std::uniform_int_distribution<int> opDist(0, 5);
  int op = opDist(getRNG());
  
  Value *Result = nullptr;
  switch (op) {
    case 0:
      Result = Builder.CreateAdd(V1, V2, "dci.add");
      break;
    case 1:
      Result = Builder.CreateMul(V1, V2, "dci.mul");
      break;
    case 2:
      Result = Builder.CreateXor(V1, V2, "dci.xor");
      break;
    case 3:
      Result = Builder.CreateAnd(V1, V2, "dci.and");
      break;
    case 4:
      Result = Builder.CreateOr(V1, V2, "dci.or");
      break;
    default:
      Result = Builder.CreateSub(V1, V2, "dci.sub");
      break;
  }
  
  InstrCount++;
  return Result;
}

// Generate complex bogus computation
static void generateComplexBogusCode(IRBuilder<> &Builder, BasicBlock *DeadBB,
                                    unsigned Complexity, unsigned &InstrCount) {
  LLVMContext &Ctx = Builder.getContext();
  
  // Start with some constants
  Value *V1 = Builder.getInt32(getRNG()() % 100);
  Value *V2 = Builder.getInt32(getRNG()() % 100);
  InstrCount += 2;
  
  // Generate a chain of operations based on complexity
  for (unsigned i = 0; i < Complexity; ++i) {
    V1 = generateBogusArithmetic(Builder, V1, V2, InstrCount);
    
    // Add some comparisons
    Value *Cmp = Builder.CreateICmpSGT(V1, V2, "dci.cmp");
    InstrCount++;
    
    // Add select instruction (looks like conditional logic)
    Value *Sel = Builder.CreateSelect(Cmp, V1, V2, "dci.sel");
    V2 = Sel;
    InstrCount++;
    
    // Add pointer operations if complexity is high
    if (Complexity >= 3 && i % 2 == 0) {
      // Allocate memory (looks suspicious but harmless since never executed)
      Type *I32Ty = Type::getInt32Ty(Ctx);
      AllocaInst *Alloca = Builder.CreateAlloca(I32Ty, nullptr, "dci.alloca");
      Builder.CreateStore(V1, Alloca);
      Value *Load = Builder.CreateLoad(I32Ty, Alloca, "dci.load");
      V1 = Load;
      InstrCount += 3;
    }
  }
}

// Generate a fake loop structure
static void generateFakeLoop(IRBuilder<> &Builder, BasicBlock *DeadBB,
                            BasicBlock *ExitBB, unsigned &InstrCount,
                            unsigned &LoopCount) {
  LLVMContext &Ctx = DeadBB->getContext();
  Function *F = DeadBB->getParent();
  
  // Create loop blocks
  BasicBlock *LoopHeader = BasicBlock::Create(Ctx, "dci.loop.header", F);
  BasicBlock *LoopBody = BasicBlock::Create(Ctx, "dci.loop.body", F);
  BasicBlock *LoopLatch = BasicBlock::Create(Ctx, "dci.loop.latch", F);
  
  // Entry: jump to loop header
  IRBuilder<> EntryBuilder(DeadBB);
  EntryBuilder.CreateBr(LoopHeader);
  InstrCount++;
  
  // Loop header: set up loop counter
  IRBuilder<> HeaderBuilder(LoopHeader);
  Type *I32Ty = Type::getInt32Ty(Ctx);
  AllocaInst *Counter = HeaderBuilder.CreateAlloca(I32Ty, nullptr, "dci.counter");
  HeaderBuilder.CreateStore(HeaderBuilder.getInt32(0), Counter);
  HeaderBuilder.CreateBr(LoopBody);
  InstrCount += 3;
  
  // Loop body: do some fake work
  IRBuilder<> BodyBuilder(LoopBody);
  Value *Count = BodyBuilder.CreateLoad(I32Ty, Counter, "dci.count");
  Value *V1 = BodyBuilder.getInt32(getRNG()() % 50);
  Value *V2 = generateBogusArithmetic(BodyBuilder, Count, V1, InstrCount);
  BodyBuilder.CreateStore(V2, Counter);
  BodyBuilder.CreateBr(LoopLatch);
  InstrCount += 3;
  
  // Loop latch: check condition and branch
  IRBuilder<> LatchBuilder(LoopLatch);
  Value *LoadCount = LatchBuilder.CreateLoad(I32Ty, Counter, "dci.load");
  Value *Cmp = LatchBuilder.CreateICmpSLT(LoadCount, 
                                          LatchBuilder.getInt32(10), 
                                          "dci.cmp");
  LatchBuilder.CreateCondBr(Cmp, LoopBody, ExitBB);
  InstrCount += 3;
  
  LoopCount++;
}

// Create a fake function and call it
static void generateFakeCall(IRBuilder<> &Builder, Module *M, unsigned &InstrCount,
                            unsigned &CallCount) {
  LLVMContext &Ctx = Builder.getContext();
  
  // Create a fake function signature
  Type *I32Ty = Type::getInt32Ty(Ctx);
  FunctionType *FT = FunctionType::get(I32Ty, {I32Ty, I32Ty}, false);
  
  // Create or get fake function
  static unsigned FakeIdx = 0;
  std::string FakeName = "dci_fake_func_" + std::to_string(FakeIdx++);
  
  Function *FakeFunc = M->getFunction(FakeName);
  if (!FakeFunc) {
    FakeFunc = Function::Create(FT, Function::InternalLinkage, FakeName, M);
    
    // Mark it as no inline to make it look real
    FakeFunc->addFnAttr(Attribute::NoInline);
    FakeFunc->addFnAttr(Attribute::OptimizeNone);
    
    // Create a stub body (just return a value)
    BasicBlock *StubBB = BasicBlock::Create(Ctx, "entry", FakeFunc);
    IRBuilder<> StubBuilder(StubBB);
    Value *Arg0 = FakeFunc->getArg(0);
    Value *Arg1 = FakeFunc->getArg(1);
    Value *Result = StubBuilder.CreateAdd(Arg0, Arg1, "stub.add");
    StubBuilder.CreateRet(Result);
  }
  
  // Call the fake function with random arguments
  Value *Arg1 = Builder.getInt32(getRNG()() % 100);
  Value *Arg2 = Builder.getInt32(getRNG()() % 100);
  Builder.CreateCall(FakeFunc, {Arg1, Arg2}, "dci.call");
  
  InstrCount += 3;
  CallCount++;
}

//===----------------------------------------------------------------------===//
// Dead Code Injection Logic
//===----------------------------------------------------------------------===//

// Inject dead code into a basic block
static bool injectDeadCodeInBlock(BasicBlock *BB, DeadCodeInjectionMetrics &Metrics) {
  // Don't process entry blocks or very small blocks
  if (BB->isEntryBlock()) {
    return false;
  }
  
  // CRITICAL: Skip blocks already marked as dead code injection to prevent infinite recursion
  if (BB->getName().contains(".dci.")) {
    return false;
  }
  
  // Find a good split point (middle of the block)
  Instruction *SplitPoint = nullptr;
  unsigned InstCount = 0;
  for (auto &I : *BB) {
    (void)I;
    InstCount++;
  }
  
  if (InstCount < 2) {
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
  Function *F = BB->getParent();
  
  // Split the block
  BasicBlock *ContinueBB = BB->splitBasicBlock(SplitPoint, BB->getName() + ".dci.continue");
  
  // Create dead code block
  BasicBlock *DeadBB = BasicBlock::Create(Ctx, BB->getName() + ".dci.dead", F);
  
  // Remove the unconditional branch created by splitBasicBlock
  BB->getTerminator()->eraseFromParent();
  
  // Generate opaque always-false predicate
  IRBuilder<> Builder(BB);
  Value *FalsePredicate = generateOpaqueAlwaysFalse(Builder, BB);
  
  // Create conditional branch: if (false) goto DeadBB; else goto ContinueBB;
  Builder.CreateCondBr(FalsePredicate, DeadBB, ContinueBB);
  
  // Fill dead block with bogus code
  IRBuilder<> DeadBuilder(DeadBB);
  unsigned DeadInstrCount = 0;
  
  // Determine what to inject based on complexity
  bool UseFakeLoop = DCIUseFakeLoops && DCIComplexity >= 3 && (getRNG()() % 2 == 0);
  bool UseFakeCall = DCIUseFakeCalls && DCIComplexity >= 2 && (getRNG()() % 2 == 0);
  
  if (UseFakeLoop) {
    // Create a fake loop that branches to continue block
    BasicBlock *LoopExitBB = BasicBlock::Create(Ctx, BB->getName() + ".dci.loopexit", F);
    generateFakeLoop(DeadBuilder, DeadBB, LoopExitBB, DeadInstrCount, Metrics.fakeLoopsInjected);
    
    // Loop exit branches to continue
    IRBuilder<> ExitBuilder(LoopExitBB);
    ExitBuilder.CreateBr(ContinueBB);
    DeadInstrCount++;
  } else {
    // Generate complex bogus computations
    generateComplexBogusCode(DeadBuilder, DeadBB, DCIComplexity, DeadInstrCount);
    
    // Maybe add a fake call
    if (UseFakeCall) {
      generateFakeCall(DeadBuilder, M, DeadInstrCount, Metrics.fakeCallsInjected);
    }
    
    // Branch to continue block
    DeadBuilder.CreateBr(ContinueBB);
    DeadInstrCount++;
  }
  
  Metrics.deadBlocksInjected++;
  Metrics.deadInstructionsInjected += DeadInstrCount;
  
  return true;
}

//===----------------------------------------------------------------------===//
// Main Transformation Logic
//===----------------------------------------------------------------------===//

static bool runDeadCodeInjection(Function &F, DeadCodeInjectionMetrics &Metrics) {
  Metrics.functionName = F.getName().str();
  
  // Count original instructions
  for (BasicBlock &BB : F) {
    Metrics.originalSize += BB.size();
  }
  
  // CRITICAL: Collect ONLY original blocks before transformation to prevent exponential growth
  SmallVector<BasicBlock *, 16> BlocksToProcess;
  for (BasicBlock &BB : F) {
    // Skip blocks with DCI markers to avoid processing our own injected code
    if (!BB.getName().contains(".dci.") && 
        !BB.getName().contains(".opaque.") && 
        !BB.isEntryBlock() && 
        shouldInjectDeadCode()) {
      BlocksToProcess.push_back(&BB);
      Metrics.blocksProcessed++;
    }
  }
  
  // Limit the number of blocks we process to prevent runaway growth
  const unsigned MaxBlocksToProcess = 50;
  if (BlocksToProcess.size() > MaxBlocksToProcess) {
    BlocksToProcess.resize(MaxBlocksToProcess);
    errs() << "Warning: Limited DCI processing to " << MaxBlocksToProcess 
           << " blocks to prevent excessive growth\n";
  }
  
  bool Modified = false;
  
  for (BasicBlock *BB : BlocksToProcess) {
    if (injectDeadCodeInBlock(BB, Metrics)) {
      Modified = true;
    }
  }
  
  // Count new instructions
  for (BasicBlock &BB : F) {
    Metrics.newSize += BB.size();
  }
  
  // Calculate bloat
  if (Metrics.originalSize > 0) {
    Metrics.irBloat = ((double)(Metrics.newSize - Metrics.originalSize) / 
                       Metrics.originalSize) * 100.0;
  }
  
  // Print metrics
  if (Modified) {
    errs() << "Running DeadCodeInjection on function: " << F.getName() << "\n";
    errs() << "  Original size: " << Metrics.originalSize << " instructions\n";
    errs() << "  New size: " << Metrics.newSize << " instructions\n";
    errs() << "  IR bloat: " << format("%.2f", Metrics.irBloat) << "%\n";
    errs() << "  Dead blocks injected: " << Metrics.deadBlocksInjected << "\n";
    errs() << "  Dead instructions injected: " << Metrics.deadInstructionsInjected << "\n";
    if (Metrics.fakeCallsInjected > 0) {
      errs() << "  Fake calls injected: " << Metrics.fakeCallsInjected << "\n";
    }
    if (Metrics.fakeLoopsInjected > 0) {
      errs() << "  Fake loops injected: " << Metrics.fakeLoopsInjected << "\n";
    }
  }
  
  return Modified;
}

//===----------------------------------------------------------------------===//
// Pass Implementation
//===----------------------------------------------------------------------===//

struct DeadCodeInjectionPass : public PassInfoMixin<DeadCodeInjectionPass> {
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
    DeadCodeInjectionMetrics Metrics;
    bool Modified = runDeadCodeInjection(F, Metrics);
    
    if (Modified)
      return PreservedAnalyses::none();
    return PreservedAnalyses::all();
  }
  
  static bool isRequired() { return true; }
};

// Module pass variant
struct DeadCodeInjectionModulePass : public PassInfoMixin<DeadCodeInjectionModulePass> {
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM) {
    bool Modified = false;
    
    for (Function &F : M) {
      if (!F.isDeclaration()) {
        DeadCodeInjectionMetrics Metrics;
        if (runDeadCodeInjection(F, Metrics)) {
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
  return {LLVM_PLUGIN_API_VERSION, "DeadCodeInjection", LLVM_VERSION_STRING,
          [](PassBuilder &PB) {
            // Register function pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "dead-code-injection") {
                    FPM.addPass(DeadCodeInjectionPass());
                    return true;
                  }
                  return false;
                });
            
            // Register module pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &MPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "dead-code-injection-module" || Name == "dci") {
                    MPM.addPass(DeadCodeInjectionModulePass());
                    return true;
                  }
                  return false;
                });
          }};
}
