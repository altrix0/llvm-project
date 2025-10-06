# LLVM BogusCode Pass - Test Results

## Overview
Successfully implemented and tested a custom LLVM obfuscation pass that inserts bogus (dead) code to make reverse engineering more difficult.

## Test Results

### Original Code (`test.c`)
```c
int main() {
    int x = 5;
    int y = x + 3;
    return y;
}
```

### Pass Execution
```bash
opt -load-pass-plugin=.../LLVMBogusCode.so -passes="bogus-code" test.bc -o transformed.bc
```

**Output:**
```
Running BogusCodePass on function: main
Inserted 6 bogus instructions.
```

### Transformation Results

The pass inserted 6 bogus instructions (3 pairs of mul+add operations):

**Before (original.ll):**
```llvm
%4 = load i32, ptr %2, align 4
%5 = add nsw i32 %4, 3
store i32 %5, ptr %3, align 4
%6 = load i32, ptr %3, align 4
ret i32 %6
```

**After (transformed.ll):**
```llvm
%4 = load i32, ptr %2, align 4
%bogus.mul = mul i32 %4, 1          ; Bogus instruction: x * 1
%bogus.add = add i32 %bogus.mul, 0  ; Bogus instruction: result + 0
%5 = add nsw i32 %4, 3
%bogus.mul1 = mul i32 %5, 1         ; Bogus instruction
%bogus.add2 = add i32 %bogus.mul1, 0 ; Bogus instruction
store i32 %5, ptr %3, align 4
%6 = load i32, ptr %3, align 4
%bogus.mul3 = mul i32 %6, 1         ; Bogus instruction
%bogus.add4 = add i32 %bogus.mul3, 0 ; Bogus instruction
ret i32 %6
```

### Program Correctness
Both original and transformed programs return the correct exit code: **8** (5 + 3)

## Key Implementation Details

### Pass Manager
- **Type**: New Pass Manager (NPM) plugin
- **Registration**: Via `llvmGetPassPluginInfo()` 
- **Pass Name**: `bogus-code`
- **Scope**: Function-level transformation

### Build Configuration
Modified `CMakeLists.txt` to build as a proper plugin:
```cmake
add_llvm_library(LLVMBogusCode MODULE BUILDTREE_ONLY
  BogusCodePass.cpp
  PLUGIN_TOOL
  opt
)
```

This configuration avoids command-line option registration conflicts.

### Transformation Logic
The pass:
1. Identifies all instructions that produce integer values
2. Inserts semantically-neutral operations after each:
   - `mul` by 1 (identity operation)
   - `add` 0 (identity operation)
3. Names them with "bogus" prefix for traceability

## Files Generated

- `test.c` - Original C source
- `test.bc` - Original LLVM bitcode
- `original.ll` - Original LLVM IR (human-readable)
- `transformed.bc` - Obfuscated bitcode
- `transformed.ll` - Obfuscated LLVM IR
- `original` - Compiled original executable
- `transformed` - Compiled obfuscated executable

## Next Steps for Enhanced Obfuscation

1. **Control Flow Flattening**: Restructure control flow to make it harder to follow
2. **Opaque Predicates**: Add always-true/false conditions that are hard to analyze
3. **Instruction Substitution**: Replace simple operations with complex equivalent ones
4. **String Encryption**: Encrypt string constants
5. **Function Splitting**: Break functions into smaller pieces

## Troubleshooting Notes

### Issue Encountered
Initial attempts to load the pass failed with:
```
CommandLine Error: Option 'use-constant-int-for-fixed-length-splat' registered more than once!
```

### Solution
Changed from `add_llvm_component_library` to `add_llvm_library` with `MODULE BUILDTREE_ONLY` to create a proper plugin that doesn't conflict with opt's command-line options.

## Command Reference

```bash
# Compile C to bitcode
clang -emit-llvm -c test.c -o test.bc

# Disassemble bitcode to IR
llvm-dis test.bc -o test.ll

# Run obfuscation pass
opt -load-pass-plugin=<path>/LLVMBogusCode.so -passes="bogus-code" test.bc -o transformed.bc

# Compile bitcode to assembly
llc transformed.bc -o transformed.s

# Assemble and link
gcc transformed.s -o transformed

# Execute
./transformed
echo $?  # Shows exit code
```

## Verification

✅ Pass loads successfully without errors  
✅ Pass runs and reports transformations  
✅ Bogus instructions visible in transformed IR  
✅ Program semantics preserved (same output)  
✅ Executable runs correctly  
