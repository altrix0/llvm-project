//===-- InstructionSubstitution.cpp - Replace instructions with equivalents --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass performs instruction substitution by replacing simple operations
// with equivalent but more complex sequences. This obfuscation technique makes
// the code harder to analyze while preserving semantics.
//
// Supported substitutions:
// - Addition: a + b => (a ^ b) + 2*(a & b)
// - Subtraction: a - b => (a ^ b) - 2*(b & ~a)  
// - XOR: a ^ b => (a | b) & ~(a & b)
// - Multiplication by constants => shift+add sequences
//
//===----------------------------------------------------------------------===//

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/CommandLine.h"
#include <random>
#include <chrono>

using namespace llvm;

// Command line options
static cl::opt<unsigned> SubstitutionRate(
    "subst-rate",
    cl::desc("Percentage of instructions to substitute (0-100)"),
    cl::value_desc("percent"),
    cl::init(30));

static cl::opt<bool> SubstAdd(
    "subst-add",
    cl::desc("Enable addition substitution"),
    cl::init(true));

static cl::opt<bool> SubstSub(
    "subst-sub",
    cl::desc("Enable subtraction substitution"),
    cl::init(true));

static cl::opt<bool> SubstXor(
    "subst-xor",
    cl::desc("Enable XOR substitution"),
    cl::init(true));

static cl::opt<bool> SubstMul(
    "subst-mul",
    cl::desc("Enable multiplication substitution"),
    cl::init(true));

namespace {

// Metrics structure
struct SubstitutionMetrics {
  std::string functionName;
  unsigned originalSize = 0;
  unsigned newSize = 0;
  unsigned addSubstitutions = 0;
  unsigned subSubstitutions = 0;
  unsigned xorSubstitutions = 0;
  unsigned mulSubstitutions = 0;
  unsigned totalSubstitutions = 0;
  double irBloat = 0.0;
};

// Random number generator
static std::mt19937 &getRNG() {
  static std::mt19937 rng(std::chrono::system_clock::now().time_since_epoch().count());
  return rng;
}

// Check if we should substitute this instruction (based on probability)
static bool shouldSubstitute() {
  static std::uniform_int_distribution<int> dist(0, 99);
  return dist(getRNG()) < SubstitutionRate;
}

//===----------------------------------------------------------------------===//
// Substitution Implementations
//===----------------------------------------------------------------------===//

// Substitute: a + b => (a ^ b) + 2*(a & b)
// This uses the identity: a + b = (a XOR b) + 2*(a AND b)
static Value *substituteAdd(BinaryOperator *Add, IRBuilder<> &Builder) {
  Value *A = Add->getOperand(0);
  Value *B = Add->getOperand(1);
  
  // (a ^ b)
  Value *Xor = Builder.CreateXor(A, B, "subst.xor");
  
  // (a & b)
  Value *And = Builder.CreateAnd(A, B, "subst.and");
  
  // 2 * (a & b) = (a & b) << 1
  Value *Shl = Builder.CreateShl(And, ConstantInt::get(And->getType(), 1), "subst.shl");
  
  // (a ^ b) + 2*(a & b)
  Value *Result = Builder.CreateAdd(Xor, Shl, "subst.add.result");
  
  return Result;
}

// Substitute: a - b => (a ^ b) - 2*(b & ~a)
// This uses the identity: a - b = (a XOR b) - 2*(b AND NOT a)
static Value *substituteSub(BinaryOperator *Sub, IRBuilder<> &Builder) {
  Value *A = Sub->getOperand(0);
  Value *B = Sub->getOperand(1);
  
  // ~a
  Value *NotA = Builder.CreateNot(A, "subst.not");
  
  // (b & ~a)
  Value *And = Builder.CreateAnd(B, NotA, "subst.and");
  
  // 2 * (b & ~a) = (b & ~a) << 1
  Value *Shl = Builder.CreateShl(And, ConstantInt::get(And->getType(), 1), "subst.shl");
  
  // (a ^ b)
  Value *Xor = Builder.CreateXor(A, B, "subst.xor");
  
  // (a ^ b) - 2*(b & ~a)
  Value *Result = Builder.CreateSub(Xor, Shl, "subst.sub.result");
  
  return Result;
}

// Substitute: a ^ b => (a | b) & ~(a & b)
// This uses the identity: a XOR b = (a OR b) AND NOT(a AND b)
static Value *substituteXor(BinaryOperator *Xor, IRBuilder<> &Builder) {
  Value *A = Xor->getOperand(0);
  Value *B = Xor->getOperand(1);
  
  // (a | b)
  Value *Or = Builder.CreateOr(A, B, "subst.or");
  
  // (a & b)
  Value *And = Builder.CreateAnd(A, B, "subst.and");
  
  // ~(a & b)
  Value *NotAnd = Builder.CreateNot(And, "subst.not");
  
  // (a | b) & ~(a & b)
  Value *Result = Builder.CreateAnd(Or, NotAnd, "subst.xor.result");
  
  return Result;
}

// Substitute multiplication by small constants with shift+add sequences
// Examples:
//   x * 3 => (x << 1) + x
//   x * 5 => (x << 2) + x
//   x * 7 => (x << 3) - x
//   x * 9 => (x << 3) + x
static Value *substituteMul(BinaryOperator *Mul, IRBuilder<> &Builder) {
  Value *A = Mul->getOperand(0);
  Value *B = Mul->getOperand(1);
  
  // Check if one operand is a constant
  ConstantInt *CI = nullptr;
  Value *X = nullptr;
  
  if ((CI = dyn_cast<ConstantInt>(B))) {
    X = A;
  } else if ((CI = dyn_cast<ConstantInt>(A))) {
    X = B;
  } else {
    return nullptr; // Both operands are variables, can't substitute easily
  }
  
  int64_t C = CI->getSExtValue();
  
  // Only substitute for small constants to avoid excessive bloat
  if (C < 0 || C > 15) {
    return nullptr;
  }
  
  // Special cases for efficient shift+add patterns
  switch (C) {
    case 0:
      return ConstantInt::get(X->getType(), 0);
      
    case 1:
      return X;
      
    case 2: // x * 2 => x << 1
      return Builder.CreateShl(X, ConstantInt::get(X->getType(), 1), "subst.mul2");
      
    case 3: // x * 3 => (x << 1) + x
      {
        Value *Shl = Builder.CreateShl(X, ConstantInt::get(X->getType(), 1), "subst.shl");
        return Builder.CreateAdd(Shl, X, "subst.mul3");
      }
      
    case 4: // x * 4 => x << 2
      return Builder.CreateShl(X, ConstantInt::get(X->getType(), 2), "subst.mul4");
      
    case 5: // x * 5 => (x << 2) + x
      {
        Value *Shl = Builder.CreateShl(X, ConstantInt::get(X->getType(), 2), "subst.shl");
        return Builder.CreateAdd(Shl, X, "subst.mul5");
      }
      
    case 6: // x * 6 => (x << 2) + (x << 1)
      {
        Value *Shl2 = Builder.CreateShl(X, ConstantInt::get(X->getType(), 2), "subst.shl");
        Value *Shl1 = Builder.CreateShl(X, ConstantInt::get(X->getType(), 1), "subst.shl");
        return Builder.CreateAdd(Shl2, Shl1, "subst.mul6");
      }
      
    case 7: // x * 7 => (x << 3) - x
      {
        Value *Shl = Builder.CreateShl(X, ConstantInt::get(X->getType(), 3), "subst.shl");
        return Builder.CreateSub(Shl, X, "subst.mul7");
      }
      
    case 8: // x * 8 => x << 3
      return Builder.CreateShl(X, ConstantInt::get(X->getType(), 3), "subst.mul8");
      
    case 9: // x * 9 => (x << 3) + x
      {
        Value *Shl = Builder.CreateShl(X, ConstantInt::get(X->getType(), 3), "subst.shl");
        return Builder.CreateAdd(Shl, X, "subst.mul9");
      }
      
    case 10: // x * 10 => (x << 3) + (x << 1)
      {
        Value *Shl3 = Builder.CreateShl(X, ConstantInt::get(X->getType(), 3), "subst.shl");
        Value *Shl1 = Builder.CreateShl(X, ConstantInt::get(X->getType(), 1), "subst.shl");
        return Builder.CreateAdd(Shl3, Shl1, "subst.mul10");
      }
      
    default:
      // For other constants, use generic shift+add decomposition
      // This is a simplified version; a full implementation would use
      // algorithms like binary method or addition chains
      return nullptr;
  }
}

//===----------------------------------------------------------------------===//
// Main Transformation Logic
//===----------------------------------------------------------------------===//

static bool runInstructionSubstitution(Function &F, SubstitutionMetrics &metrics) {
  metrics.functionName = F.getName().str();
  
  // Count original instructions
  for (auto &BB : F) {
    metrics.originalSize += BB.size();
  }
  
  // Collect instructions to substitute (to avoid iterator invalidation)
  SmallVector<BinaryOperator *, 32> ToSubstitute;
  
  for (auto &BB : F) {
    for (auto &I : BB) {
      if (auto *BinOp = dyn_cast<BinaryOperator>(&I)) {
        // Only substitute integer operations
        if (BinOp->getType()->isIntegerTy()) {
          // Check if we should substitute based on probability
          if (shouldSubstitute()) {
            ToSubstitute.push_back(BinOp);
          }
        }
      }
    }
  }
  
  bool Modified = false;
  
  for (auto *BinOp : ToSubstitute) {
    IRBuilder<> Builder(BinOp->getContext());
    Builder.SetInsertPoint(BinOp);
    
    Value *Replacement = nullptr;
    
    switch (BinOp->getOpcode()) {
      case Instruction::Add:
        if (SubstAdd) {
          Replacement = substituteAdd(BinOp, Builder);
          metrics.addSubstitutions++;
        }
        break;
        
      case Instruction::Sub:
        if (SubstSub) {
          Replacement = substituteSub(BinOp, Builder);
          metrics.subSubstitutions++;
        }
        break;
        
      case Instruction::Xor:
        if (SubstXor) {
          Replacement = substituteXor(BinOp, Builder);
          metrics.xorSubstitutions++;
        }
        break;
        
      case Instruction::Mul:
        if (SubstMul) {
          Replacement = substituteMul(BinOp, Builder);
          if (Replacement) {
            metrics.mulSubstitutions++;
          }
        }
        break;
        
      default:
        break;
    }
    
    if (Replacement) {
      BinOp->replaceAllUsesWith(Replacement);
      BinOp->eraseFromParent();
      metrics.totalSubstitutions++;
      Modified = true;
    }
  }
  
  // Count new instructions
  for (auto &BB : F) {
    metrics.newSize += BB.size();
  }
  
  // Calculate bloat
  if (metrics.originalSize > 0) {
    metrics.irBloat = ((double)(metrics.newSize - metrics.originalSize) / metrics.originalSize) * 100.0;
  }
  
  // Print metrics
  if (Modified) {
    errs() << "Running InstructionSubstitution on function: " << F.getName() << "\n";
    errs() << "  Original size: " << metrics.originalSize << " instructions\n";
    errs() << "  New size: " << metrics.newSize << " instructions\n";
    errs() << "  IR bloat: " << format("%.6e", metrics.irBloat) << "%\n";
    errs() << "  Substitutions: " << metrics.totalSubstitutions << " instructions\n";
    errs() << "    - Add: " << metrics.addSubstitutions << "\n";
    errs() << "    - Sub: " << metrics.subSubstitutions << "\n";
    errs() << "    - Xor: " << metrics.xorSubstitutions << "\n";
    errs() << "    - Mul: " << metrics.mulSubstitutions << "\n";
  }
  
  return Modified;
}

//===----------------------------------------------------------------------===//
// Pass Implementation
//===----------------------------------------------------------------------===//

struct InstructionSubstitutionPass : public PassInfoMixin<InstructionSubstitutionPass> {
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
    SubstitutionMetrics metrics;
    bool Modified = runInstructionSubstitution(F, metrics);
    
    if (Modified)
      return PreservedAnalyses::none();
    return PreservedAnalyses::all();
  }
  
  static bool isRequired() { return true; }
};

// Module pass variant
struct InstructionSubstitutionModulePass : public PassInfoMixin<InstructionSubstitutionModulePass> {
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM) {
    bool Modified = false;
    
    for (auto &F : M) {
      if (!F.isDeclaration()) {
        SubstitutionMetrics metrics;
        if (runInstructionSubstitution(F, metrics)) {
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
  return {LLVM_PLUGIN_API_VERSION, "InstructionSubstitution", LLVM_VERSION_STRING,
          [](PassBuilder &PB) {
            // Register function pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, FunctionPassManager &FPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "instruction-substitution") {
                    FPM.addPass(InstructionSubstitutionPass());
                    return true;
                  }
                  return false;
                });
            
            // Register module pass
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &MPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "instruction-substitution-module" || Name == "instsub") {
                    MPM.addPass(InstructionSubstitutionModulePass());
                    return true;
                  }
                  return false;
                });
          }};
}
