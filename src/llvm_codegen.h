/* ------------------------------------------------------------------------- */
/*   "llvm_codegen.h" : interface between the LLVM modules: code generation  */
/*   (llvm_codegen.c), optimization across calls (llvm_calls.c) and the      */
/*   lowerer (llvm_lower.c). Only these include this file;                    */
/*   everything the rest of the compiler needs is declared in header.h.      */
/* ------------------------------------------------------------------------- */

#ifndef LLVM_CODEGEN_H
#define LLVM_CODEGEN_H

#include <llvm-c/Core.h>
#include <llvm/Config/llvm-config.h>

/* MemoryEffects bitmask values for the "memory" function attribute: two
   bits of ModRef (Ref=1, Mod=2) per memory location. LLVM 20 inserted the
   errno location, growing the mask from 3 locations to 4. */
#if LLVM_VERSION_MAJOR >= 20
#define MEMATTR_READONLY        0x55u   /* memory(read)  */
#else
#define MEMATTR_READONLY        0x15u
#endif
#define MEMATTR_INACCESSIBLE_RW 0x0Cu   /* memory(inaccessiblemem: readwrite) */

/* Optimize all routines, the called ones before those which call them. */
extern void llvm_optimize_calls(LLVMModuleRef mod, LLVMValueRef *fns,
    const int *stack_arguments, int count, const int *symbol_map,
    int (*optimize)(int));

/* Lower the optimized IR function back to Glulx. Phase B first builds a
   complete product with local labels; only a successful product is committed
   to asm.c. On success insts_out holds its static instruction count. */
extern int llvm_lower_routine(LLVMValueRef fn, const char **fail_reason,
    int *insts_out);

#endif
