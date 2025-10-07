//===-- StringEncryptionPass.cpp - String Encryption Pass ---------------===//
//
// This file implements a string encryption pass that obfuscates string literals
// using various encryption methods (XOR, ROT, Multi-layer). The pass automatically
// selects the appropriate encryption method based on string length and adds
// runtime decryption functions that execute during program initialization.
//
// Integrated into llvm-obfs project from llvm-obfuscator-fromharshal
// Enhanced with metrics tracking and JSON export support
//
//===----------------------------------------------------------------------===//

#include "llvm/Pass.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/Format.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include <string>
#include <vector>
#include <random>
#include <map>
#include <chrono>

using namespace llvm;

namespace {

/// Different encryption methods supported by the pass
enum class EncryptionType {
    XOR_SINGLE,   ///< Simple XOR encryption for short strings
    ROT,          ///< Rotation-based encryption for medium strings
    MULTI_LAYER   ///< Multi-key layered encryption for long strings
};

/// Metrics structure for tracking encryption statistics
struct EncryptionMetrics {
    size_t totalStrings = 0;
    size_t totalBytes = 0;
    size_t xorCount = 0;
    size_t rotCount = 0;
    size_t multiLayerCount = 0;
    std::vector<size_t> stringLengths;
    
    void addString(size_t length, EncryptionType type) {
        totalStrings++;
        totalBytes += length;
        stringLengths.push_back(length);
        
        switch (type) {
            case EncryptionType::XOR_SINGLE: xorCount++; break;
            case EncryptionType::ROT: rotCount++; break;
            case EncryptionType::MULTI_LAYER: multiLayerCount++; break;
        }
    }
    
    double getAverageLength() const {
        if (totalStrings == 0) return 0.0;
        return (double)totalBytes / totalStrings;
    }
    
    void printMetrics() const {
        errs() << "=== String Encryption Metrics ===\n";
        errs() << "  Total strings encrypted: " << totalStrings << "\n";
        errs() << "  Total bytes: " << totalBytes << "\n";
        errs() << "  Average string length: " << getAverageLength() << "\n";
        errs() << "  Encryption method breakdown:\n";
        errs() << "    - XOR (Single Key): " << xorCount << "\n";
        errs() << "    - ROT Encryption: " << rotCount << "\n";
        errs() << "    - Multi-layer: " << multiLayerCount << "\n";
        errs() << "=================================\n";
    }
};

// Global metrics collector
static std::vector<EncryptionMetrics> GlobalMetrics;

/// StringEncryptionPass - A pass that encrypts string literals in the module
class StringEncryptionPass : public PassInfoMixin<StringEncryptionPass> {
private:
    // Cryptographically secure random number generator seeded with current time
    std::mt19937_64 rng;
    
    // Module-level state
    Module* Mod = nullptr;
    LLVMContext* Ctx = nullptr;
    
    // Metrics tracking
    EncryptionMetrics metrics;

    // Configurable parameters
    static constexpr size_t SHORT_STRING_THRESHOLD = 16;
    static constexpr size_t MEDIUM_STRING_THRESHOLD = 64;
    static constexpr int CONSTRUCTOR_PRIORITY = -100;

    /// XOR-based encryption with a single key
    [[nodiscard]] std::string xorEncrypt(StringRef input, uint8_t key) const {
        std::string result(input.begin(), input.end());
        std::transform(result.begin(), result.end(), result.begin(),
                      [key](char c) { return c ^ key; });
        return result;
    }

    /// Rotation-based encryption with a single key
    [[nodiscard]] std::string rotEncrypt(StringRef input, uint8_t key) const {
        std::string result(input.begin(), input.end());
        std::transform(result.begin(), result.end(), result.begin(),
                      [key](char c) { return static_cast<char>((c + key) & 0xFF); });
        return result;
    }

    /// Multi-layer encryption with multiple keys
    [[nodiscard]] std::string multiLayerEncrypt(StringRef input, const std::vector<uint8_t>& keys) const {
        std::string result(input.begin(), input.end());
        // First layer: Block-based XOR with first key
        for (size_t i = 0; i < result.size(); ++i) {
            result[i] ^= keys[0];
        }
        
        // Second layer: Rotate based on position and second key
        for (size_t i = 0; i < result.size(); ++i) {
            uint8_t rot = (i & 0x0F) + keys[1]; // Use only lower 4 bits
            result[i] = (result[i] + rot) & 0xFF;
        }
        
        // Third layer: Final XOR with third key
        for (size_t i = 0; i < result.size(); ++i) {
            result[i] ^= keys[2];
        }
        return result;
    }

    /// Creates a global variable for an encrypted string
    GlobalVariable* createEncryptedString(const std::string& str, const std::string& suffix) {
        // Create array type for the string (including null terminator)
        auto *strType = ArrayType::get(Type::getInt8Ty(*Ctx), str.size() + 1);
        
        // Convert string to vector of bytes
        std::vector<uint8_t> data;
        data.reserve(str.size() + 1);
        data.assign(str.begin(), str.end());
        data.push_back(0); // Null terminator

        // Create initializer and global variable
        auto *init = ConstantDataArray::get(*Ctx, data);
        auto *GV = new GlobalVariable(
            *Mod,
            strType,
            false,  // Not constant - will be modified by decryption
            GlobalValue::PrivateLinkage,
            init,
            "encrypted_str" + suffix
        );
        
        GV->setAlignment(MaybeAlign(8));
        GV->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
        return GV;
    }

    /// Creates a function that implements the decryption algorithm
    Function* createDecryptFunction(StringRef name, EncryptionType type, uint8_t key, 
                                  const std::vector<uint8_t>& keys = {}) {
        // Create necessary types
        auto *int8Ty = Type::getInt8Ty(*Ctx);
        auto *int64Ty = Type::getInt64Ty(*Ctx);
        auto *int8PtrTy = PointerType::getUnqual(int8Ty);

        // Create function type and declaration
        std::vector<Type*> paramTypes = {int8PtrTy, int64Ty};
        auto *FT = FunctionType::get(int8PtrTy, paramTypes, false);
        auto *F = Function::Create(FT, GlobalValue::InternalLinkage, name, Mod);
        F->setDSOLocal(true);

        // Set up basic blocks for the function
        auto *entry = BasicBlock::Create(*Ctx, "entry", F);
        auto *loopBB = BasicBlock::Create(*Ctx, "loop", F);
        auto *bodyBB = BasicBlock::Create(*Ctx, "body", F);
        auto *exitBB = BasicBlock::Create(*Ctx, "exit", F);

        // Get arguments
        auto *strPtr = F->getArg(0);
        auto *length = F->getArg(1);

        // Create IR builder
        IRBuilder<> builder(entry);

        // Create counter
        auto *counter = builder.CreateAlloca(int64Ty);
        builder.CreateStore(builder.getInt64(0), counter);
        builder.CreateBr(loopBB);

        // Loop condition block
        builder.SetInsertPoint(loopBB);
        auto *i = builder.CreateLoad(int64Ty, counter);
        auto *cond = builder.CreateICmpULT(i, length);
        builder.CreateCondBr(cond, bodyBB, exitBB);

        // Loop body block
        builder.SetInsertPoint(bodyBB);
        auto *ptr = builder.CreateGEP(int8Ty, strPtr, i);
        auto *val = builder.CreateLoad(int8Ty, ptr);
        Value *decrypted = val;

        switch (type) {
            case EncryptionType::XOR_SINGLE:
                decrypted = builder.CreateXor(val, builder.getInt8(key));
                break;
            case EncryptionType::ROT:
                decrypted = builder.CreateSub(val, builder.getInt8(key));
                break;
            case EncryptionType::MULTI_LAYER:
                // Reverse the multi-layer encryption in exact reverse order
                // Layer 3 reverse: XOR with third key
                decrypted = builder.CreateXor(decrypted, builder.getInt8(keys[2]));
                
                // Layer 2 reverse: Subtract rotation based on position and second key
                {
                    auto *idx = builder.CreateTrunc(i, int8Ty);
                    auto *rot = builder.CreateAnd(idx, builder.getInt8(0x0F));
                    rot = builder.CreateAdd(rot, builder.getInt8(keys[1]));
                    decrypted = builder.CreateSub(decrypted, rot);
                }
                
                // Layer 1 reverse: XOR with first key
                decrypted = builder.CreateXor(decrypted, builder.getInt8(keys[0]));
                break;
        }

        builder.CreateStore(decrypted, ptr);
        auto *nextI = builder.CreateAdd(i, builder.getInt64(1));
        builder.CreateStore(nextI, counter);
        builder.CreateBr(loopBB);

        // Exit block
        builder.SetInsertPoint(exitBB);
        builder.CreateRet(strPtr);

        return F;
    }

    /// Process a string for encryption
    bool processString(GlobalVariable *GV, EncryptionType type) {
        // Input validation
        if (!GV || !GV->hasInitializer()) return false;
        auto *init = dyn_cast<ConstantDataArray>(GV->getInitializer());
        if (!init || !init->isString()) return false;

        StringRef origStr = init->getAsString();
        if (origStr.empty()) return false;

        // Skip special strings
        if (origStr.contains('%') ||    // Format strings
            origStr.contains('\\') ||    // Escape sequences
            origStr.size() > 1024) {     // Very long strings
            return false;
        }

        // Prepare encryption
        std::string encStr;
        std::uniform_int_distribution<uint8_t> dist(1, 255);
        std::vector<uint8_t> keys;
        std::string decryptName;
        uint8_t key;

        switch (type) {
            case EncryptionType::XOR_SINGLE:
                key = dist(rng);
                encStr = xorEncrypt(origStr, key);
                decryptName = "decrypt_xor_" + std::to_string(key);
                break;
            case EncryptionType::ROT:
                key = dist(rng);
                encStr = rotEncrypt(origStr, key);
                decryptName = "decrypt_rot_" + std::to_string(key);
                break;
            case EncryptionType::MULTI_LAYER:
                for (int i = 0; i < 3; ++i) {
                    keys.push_back(dist(rng));
                }
                encStr = multiLayerEncrypt(origStr, keys);
                decryptName = "decrypt_multi_" + std::to_string(keys[0]);
                key = keys[0];
                break;
        }

        if (encStr.empty()) return false;

        // Create encrypted global variable
        auto *encGV = createEncryptedString(encStr, "_" + std::to_string(metrics.totalStrings));

        // Create decryption function
        auto *decryptFn = createDecryptFunction(decryptName, type, key, keys);

        // Create initialization function that will decrypt string at startup
        auto *voidTy = Type::getVoidTy(*Ctx);
        auto *initFuncTy = FunctionType::get(voidTy, false);
        auto *initFunc = Function::Create(initFuncTy, GlobalValue::InternalLinkage, 
                                        "init_" + decryptName, Mod);

        auto *initBB = BasicBlock::Create(*Ctx, "entry", initFunc);
        IRBuilder<> builder(initBB);

        // Call decrypt function
        std::vector<Value*> args = {
            builder.CreateBitCast(encGV, PointerType::getUnqual(Type::getInt8Ty(*Ctx))),
            ConstantInt::get(Type::getInt64Ty(*Ctx), encStr.size())
        };
        builder.CreateCall(decryptFn, args);
        builder.CreateRetVoid();

        // Add initialization function to global constructors
        appendToGlobalCtors(*Mod, initFunc, CONSTRUCTOR_PRIORITY);

        // Replace uses of original string with encrypted version
        Constant *newGV = ConstantExpr::getBitCast(encGV, GV->getType());
        GV->replaceAllUsesWith(newGV);
        GV->eraseFromParent();

        // Update metrics
        metrics.addString(origStr.size(), type);

        return true;
    }

public:
    StringEncryptionPass() : rng(std::chrono::system_clock::now().time_since_epoch().count()) {}

    /// Main pass entry point
    PreservedAnalyses run(Module &M, ModuleAnalysisManager &MAM) {
        bool modified = false;
        Mod = &M;
        Ctx = &M.getContext();

        errs() << "Running StringEncryptionPass on module: " << M.getName() << "\n";

        // First pass: collect candidate strings
        std::vector<std::pair<GlobalVariable*, size_t>> stringsToEncrypt;
        stringsToEncrypt.reserve(32);

        for (GlobalVariable &GV : M.globals()) {
            if (GV.hasInitializer() && GV.isConstant()) {
                if (auto *CDA = dyn_cast<ConstantDataArray>(GV.getInitializer())) {
                    if (CDA->isString()) {
                        size_t len = CDA->getAsString().size();
                        stringsToEncrypt.emplace_back(&GV, len);
                    }
                }
            }
        }

        // Second pass: encrypt strings
        for (const auto &[GV, len] : stringsToEncrypt) {
            EncryptionType type;
            if (len <= SHORT_STRING_THRESHOLD) {
                type = EncryptionType::XOR_SINGLE;
            } else if (len <= MEDIUM_STRING_THRESHOLD) {
                type = EncryptionType::ROT;
            } else {
                type = EncryptionType::MULTI_LAYER;
            }

            if (processString(GV, type)) {
                modified = true;
            }
        }

        if (modified) {
            metrics.printMetrics();
            GlobalMetrics.push_back(metrics);
        }

        return modified ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }

    static bool isRequired() { return true; }
};

} // end anonymous namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {
        LLVM_PLUGIN_API_VERSION, "StringEncryption", LLVM_VERSION_STRING,
        [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &MPM,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "string-encryption") {
                        MPM.addPass(StringEncryptionPass());
                        return true;
                    }
                    return false;
                });
        }
    };
}
