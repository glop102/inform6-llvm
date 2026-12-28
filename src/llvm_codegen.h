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

/* The "memory" attribute is laid out differently before LLVM 20. */
#if LLVM_VERSION_MAJOR < 20
#error "LLVM 20 or later is needed"
#endif

/* What a call may do, as flags. */
#define FX_READ   1     /* reads RAM or the i6 variables                     */
#define FX_WRITE  2
#define FX_RNG    4     /* changes state of the VM which is not in memory    */
#define FX_ALL    (FX_READ | FX_WRITE | FX_RNG)

/* The effects of a call, according to the "memory" attribute of the call
   itself or else of the function called: anything, if neither has one. And
   to say on a call what is known of it. Both in llvm_codegen.c. */
extern int  llvm_call_effects(LLVMValueRef call);
extern void llvm_set_call_effects(LLVMValueRef call, int effects);

/* Does the call do more with the VM stack than to take the arguments listed
   for it, or depend on the stack frame it is in? In llvm_lower.c. */
extern int  llvm_call_uses_stack(LLVMValueRef call);

/* One routine to optimize. */
typedef struct llvm_routine_s {
    LLVMValueRef fn;        /* NULL if there is no usable IR                 */
    int stack_arguments;    /* takes its arguments from the VM stack         */
    int keeps_locals;       /* has them in memory, for @catch                */
} llvm_routine;

/* Optimize all routines, the called ones before those which call them.
   symbol_map has the index of the routine which each symbol names, or -1, and
   optimize() runs the passes on one, returning whether that worked. */
extern void llvm_optimize_calls(LLVMModuleRef mod, const llvm_routine *list,
    int count, const int *symbol_map, int (*optimize)(int));

/* Lower the optimized IR function back to Glulx. Phase B first builds a
   complete product with local labels; only a successful product is committed
   to asm.c. On success insts_out holds its static instruction count. */
extern int llvm_lower_routine(LLVMValueRef fn, const char **fail_reason,
    int *insts_out);

#endif
