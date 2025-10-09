//===-- ControlFlowFlattening.cpp - Flatten control flow for obfuscation -===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass implements control flow flattening, a powerful obfuscation technique
// that transforms the natural control flow structure into a flat, switch-based
// dispatcher pattern.
//
// Traditional control flow:
//   BB1 -> BB2 -> BB3 -> BB4
//
// Flattened control flow:
//   switch(state) {
//     case 1: BB1; state = 2; break;
//     case 2: BB2; state = 3; break;
//     case 3: BB3; state = 4; break;
//     case 4: BB4; state = 0; break;
//   }
//
// This transformation:
// 1. Creates a dispatch variable to track execution state
// 2. Wraps all basic blocks in switch cases
// 3. Replaces direct branches with state updates
// 4. Makes control flow analysis significantly harder
// 5. Increases cyclomatic complexity
//
//===----------------------------------------------------------------------===//

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Dominators.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Transforms/Utils/Local.h"
#include <random>
#include <chrono>
#include <map>

using namespace llvm;

// Command line options
static cl::opt<bool> CFFEnable(
    "cff",
    cl::desc("Enable control flow flattening"),
    cl::init(true));

static cl::opt<bool> CFFRandomizeStates(
    "cff-randomize",
    cl::desc("Randomize state values instead of sequential"),
    cl::init(true));

static cl::opt<bool> CFFSplitBlocks(
    "cff-split",
    cl::desc("Split basic blocks before flattening"),
    cl::init(false));

static cl::opt<unsigned> CFFMinBlocks(
    "cff-min-blocks",
    cl::desc("Minimum number of blocks required for flattening"),
    cl::value_desc("num"),
    cl::init(3));

namespace {

// Metrics structure
struct ControlFlowFlatteningMetrics {
  std::string functionName;
  unsigned originalBlocks = 0;
  unsigned originalInstructions = 0;
  unsigned newBlocks = 0;
  unsigned newInstructions = 0;
  unsigned flattenedBlocks = 0;
  unsigned switchCases = 0;
  double cyclomaticIncrease = 0.0;
  double irBloat = 0.0;
};

// Random number generator
static std::mt19937 &getRNG() {
  static std::mt19937 rng(std::chrono::system_clock::now().time_since_epoch().count());
  return rng;
}

//===----------------------------------------------------------------------===//
// Block Analysis and Selection
//===----------------------------------------------------------------------===//

// Check if a block is suitable for flattening
static bool isFlattenableBlock(BasicBlock *BB) {
  // Skip entry blocks
  if (BB->isEntryBlock()) {
    return false;
  }
  
  // Skip blocks with names indicating they're from other obfuscation passes
  StringRef Name = BB->getName();
  if (Name.contains(".dci.") || Name.contains(".opaque.") || 
      Name.contains(".cff.") || Name.contains(".bogus.")) {
    return false;
  }
  
  // Skip blocks with PHI nodes (complex to handle)
  if (!BB->phis().empty()) {
    return false;
  }
  
  // Skip blocks with return instructions - handle them separately
  if (isa<ReturnInst>(BB->getTerminator())) {
    return false;
  }
  
  // Skip blocks with indirect branches or invoke instructions
  Instruction *Terminator = BB->getTerminator();
  if (isa<IndirectBrInst>(Terminator) || isa<InvokeInst>(Terminator)) {
    return false;
  }
  
  // Skip blocks with landingpad instructions
  if (BB->isLandingPad()) {
    return false;
  }
  
  // Skip blocks with unreachable terminators
  if (isa<UnreachableInst>(Terminator)) {
    return false;
  }
  
  return true;
}

// Collect blocks that can be flattened
static void collectFlattenableBlocks(Function &F, 
                                     SmallVectorImpl<BasicBlock *> &Blocks) {
  for (BasicBlock &BB : F) {
    if (isFlattenableBlock(&BB)) {
      Blocks.push_back(&BB);
    }
  }
}

//===----------------------------------------------------------------------===//
// State Value Generation
//===----------------------------------------------------------------------===//

// Generate state values for blocks
static std::map<BasicBlock *, unsigned> 
generateStateValues(SmallVectorImpl<BasicBlock *> &Blocks, bool Randomize) {
  std::map<BasicBlock *, unsigned> StateMap;
  
  if (Randomize) {
    // Generate random unique state values
    std::set<unsigned> UsedValues;
    UsedValues.insert(0); // Reserve 0 for exit state
    
    for (BasicBlock *BB : Blocks) {
      unsigned StateValue;
      do {
        StateValue = getRNG()() % 10000 + 1; // 1-10000
      } while (UsedValues.count(StateValue));
      
      UsedValues.insert(StateValue);
      StateMap[BB] = StateValue;
    }
  } else {
    // Sequential state values
    unsigned StateValue = 1;
    for (BasicBlock *BB : Blocks) {
      StateMap[BB] = StateValue++;
    }
  }
  
  return StateMap;
}

//===----------------------------------------------------------------------===//
// Control Flow Flattening Implementation
//===----------------------------------------------------------------------===//

// Clone a basic block's instructions into a new block (without terminator)
static BasicBlock *cloneBlockWithoutTerminator(BasicBlock *BB, 
                                               const Twine &Name,
                                               Function *F) {
  BasicBlock *NewBB = BasicBlock::Create(BB->getContext(), Name, F);
  IRBuilder<> Builder(NewBB);
  
  // Clone all instructions except the terminator
  for (Instruction &I : *BB) {
    if (!I.isTerminator()) {
      Instruction *Clone = I.clone();
      Builder.Insert(Clone);
      
      // Update uses within the cloned block
      for (Use &U : I.uses()) {
        if (Instruction *UserInst = dyn_cast<Instruction>(U.getUser())) {
          if (UserInst->getParent() == BB && !UserInst->isTerminator()) {
            // Will be handled by the cloning process
          }
        }
      }
    }
  }
  
  return NewBB;
}

// Flatten the control flow of a function
static bool flattenControlFlow(Function &F, ControlFlowFlatteningMetrics &Metrics) {
  // Don't flatten functions that are too small
  if (F.size() < CFFMinBlocks) {
    return false;
  }
  
  // Collect flattenable blocks
  SmallVector<BasicBlock *, 16> FlattenableBlocks;
  collectFlattenableBlocks(F, FlattenableBlocks);
  
  if (FlattenableBlocks.size() < CFFMinBlocks) {
    return false;
  }
  
  Metrics.flattenedBlocks = FlattenableBlocks.size();
  
  LLVMContext &Ctx = F.getContext();
  BasicBlock &EntryBlock = F.getEntryBlock();
  
  // Create the dispatcher block (will contain the switch statement)
  BasicBlock *DispatchBlock = BasicBlock::Create(Ctx, "cff.dispatch", &F);
  
  // Create the exit block  
  BasicBlock *ExitBlock = BasicBlock::Create(Ctx, "cff.exit", &F);
  
  // Create state variable (dispatch variable) at the beginning of entry block
  IRBuilder<> EntryBuilder(&EntryBlock, EntryBlock.getFirstInsertionPt());
  AllocaInst *StateVar = EntryBuilder.CreateAlloca(
      Type::getInt32Ty(Ctx), nullptr, "cff.state");
  
  // Generate state values for each block
  std::map<BasicBlock *, unsigned> StateMap = 
      generateStateValues(FlattenableBlocks, CFFRandomizeStates);
  
  // Determine initial state (first block after entry)
  unsigned InitialState = 0;
  Instruction *OrigEntryTerm = EntryBlock.getTerminator();
  if (BranchInst *BI = dyn_cast<BranchInst>(OrigEntryTerm)) {
    if (BI->isUnconditional()) {
      BasicBlock *FirstTarget = BI->getSuccessor(0);
      if (StateMap.count(FirstTarget)) {
        InitialState = StateMap[FirstTarget];
      }
    }
  }
  
  // If we couldn't determine initial state, use first flattenable block
  if (InitialState == 0 && !FlattenableBlocks.empty()) {
    InitialState = StateMap[FlattenableBlocks[0]];
  }
  
  // Initialize state variable and replace entry terminator with branch to dispatch
  OrigEntryTerm->eraseFromParent();
  EntryBuilder.SetInsertPoint(&EntryBlock);
  EntryBuilder.CreateStore(EntryBuilder.getInt32(InitialState), StateVar);
  EntryBuilder.CreateBr(DispatchBlock);
  
  // Build the dispatch block with switch statement  
  IRBuilder<> DispatchBuilder(DispatchBlock);
  LoadInst *CurrentState = DispatchBuilder.CreateLoad(
      Type::getInt32Ty(Ctx), StateVar, "cff.state.load");
  
  SwitchInst *Dispatcher = DispatchBuilder.CreateSwitch(
      CurrentState, ExitBlock, FlattenableBlocks.size());
  
  Metrics.switchCases = FlattenableBlocks.size();
  
  // Process each flattenable block - modify terminators to update state and loop back
  for (BasicBlock *OrigBB : FlattenableBlocks) {
    unsigned StateValue = StateMap[OrigBB];
    
    // Add this block as a switch case
    Dispatcher->addCase(ConstantInt::get(Type::getInt32Ty(Ctx), StateValue), OrigBB);
    
    // Modify the block's terminator to update state and branch back to dispatch
    Instruction *OrigTerm = OrigBB->getTerminator();
    IRBuilder<> Builder(OrigBB);
    Builder.SetInsertPoint(OrigTerm);
    
    if (ReturnInst *RI = dyn_cast<ReturnInst>(OrigTerm)) {
      // Return instruction - leave as is (exits the function)
      // This shouldn't happen since we filter returns, but just in case
      continue;
    } else if (BranchInst *BI = dyn_cast<BranchInst>(OrigTerm)) {
      if (BI->isUnconditional()) {
        BasicBlock *Target = BI->getSuccessor(0);
        
        // Check if target is in our flattened blocks
        if (StateMap.count(Target)) {
          unsigned NextState = StateMap[Target];
          Builder.CreateStore(Builder.getInt32(NextState), StateVar);
          Builder.CreateBr(DispatchBlock);
          OrigTerm->eraseFromParent();
        } else {
          // Target is not flattened (e.g., return block) - branch directly to it
          // Leave the original branch intact
        }
      } else {
        // Conditional branch
        Value *Cond = BI->getCondition();
        BasicBlock *TrueTarget = BI->getSuccessor(0);
        BasicBlock *FalseTarget = BI->getSuccessor(1);
        
        bool TrueIsFlattened = StateMap.count(TrueTarget);
        bool FalseIsFlattened = StateMap.count(FalseTarget);
        
        if (TrueIsFlattened && FalseIsFlattened) {
          // Both targets are flattened - use select to choose next state
          unsigned TrueState = StateMap[TrueTarget];
          unsigned FalseState = StateMap[FalseTarget];
          
          Value *NextStateVal = Builder.CreateSelect(
              Cond,
              Builder.getInt32(TrueState),
              Builder.getInt32(FalseState),
              "cff.next");
          
          Builder.CreateStore(NextStateVal, StateVar);
          Builder.CreateBr(DispatchBlock);
          OrigTerm->eraseFromParent();
        } else {
          // One or both targets are not flattened - leave original branch intact
          // This preserves correct control flow to return blocks
        }
      }
    } else {
      // Other terminators - set state to 0 (exit) and branch to dispatch
      Builder.CreateStore(Builder.getInt32(0), StateVar);
      Builder.CreateBr(DispatchBlock);
      OrigTerm->eraseFromParent();
    }
  }
  
  // Handle exit block (when state is 0 or unmatched)
  IRBuilder<> ExitBuilder(ExitBlock);
  
  // Find an original return instruction to mimic
  ReturnInst *SampleReturn = nullptr;
  for (BasicBlock &BB : F) {
    if (ReturnInst *RI = dyn_cast<ReturnInst>(BB.getTerminator())) {
      SampleReturn = RI;
      break;
    }
  }
  
  if (SampleReturn && SampleReturn->getReturnValue()) {
    // Return default value of the return type
    Type *RetTy = SampleReturn->getReturnValue()->getType();
    ExitBuilder.CreateRet(Constant::getNullValue(RetTy));
  } else {
    ExitBuilder.CreateRetVoid();
  }
  
  return true;
}

//===----------------------------------------------------------------------===//
// Main Pass Logic
//===----------------------------------------------------------------------===//

static bool runControlFlowFlattening(Function &F, ControlFlowFlatteningMetrics &Metrics) {
  if (!CFFEnable) {
    return false;
  }
  
  Metrics.functionName = F.getName().str();
  
  // Count original blocks and instructions
  for (BasicBlock &BB : F) {
    Metrics.originalBlocks++;
    Metrics.originalInstructions += BB.size();
  }
  
  // Don't flatten very small functions
  if (Metrics.originalBlocks < CFFMinBlocks) {
    return false;
  }
  
  // Apply control flow flattening
  bool Modified = flattenControlFlow(F, Metrics);
  
  if (!Modified) {
    return false;
  }
  
  // Count new blocks and instructions
  for (BasicBlock &BB : F) {
    Metrics.newBlocks++;
    Metrics.newInstructions += BB.size();
  }
  
  // Calculate metrics
  if (Metrics.originalInstructions > 0) {
    Metrics.irBloat = ((double)(Metrics.newInstructions - Metrics.originalInstructions) / 
                       Metrics.originalInstructions) * 100.0;
  }
  
  // Cyclomatic complexity increases by number of switch cases
  Metrics.cyclomaticIncrease = (double)Metrics.switchCases;
  
  // Print metrics
  errs() << "Running ControlFlowFlattening on function: " << F.getName() << "\n";
  errs() << "  Original: " << Metrics.originalBlocks << " blocks, " 
         << Metrics.originalInstructions << " instructions\n";
  errs() << "  Flattened: " << Metrics.newBlocks << " blocks, "
         << Metrics.newInstructions << " instructions\n";
  errs() << "  IR bloat: " << format("%.2f", Metrics.irBloat) << "%\n";
  errs() << "  Blocks flattened: " << Metrics.flattenedBlocks << "\n";
  errs() << "  Switch cases: " << Metrics.switchCases << "\n";
  errs() << "  Cyclomatic complexity increase: +" 
         << format("%.0f", Metrics.cyclomaticIncrease) << "\n";
  
  return true;
}

//===----------------------------------------------------------------------===//
// Pass Implementation
//===----------------------------------------------------------------------===//

struct ControlFlowFlatteningPass : public PassInfoMixin<ControlFlowFlatteningPass> {
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
    // Skip declarations
    if (F.isDeclaration()) {
      return PreservedAnalyses::all();
    }
    
    ControlFlowFlatteningMetrics Metrics;
    bool Modified = runControlFlowFlattening(F, Metrics);
    
    if (Modified) {
      // Control flow structure has changed significantly
      return PreservedAnalyses::none();
    }
    return PreservedAnalyses::all();
  }
  
  static bool isRequired() { return true; }
};

} // end anonymous namespace

//===----------------------------------------------------------------------===//
// Plugin Registration
//===----------------------------------------------------------------------===//

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
  return {LLVM_PLUGIN_API_VERSION, "ControlFlowFlattening", LLVM_VERSION_STRING,
          [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "control-flow-flattening" || Name == "cff" || Name == "flatten") {
                    FPM.addPass(ControlFlowFlatteningPass());
                    return true;
                  }
                  return false;
                });
          }};
}
