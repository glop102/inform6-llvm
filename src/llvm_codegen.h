/* ------------------------------------------------------------------------- */
/*   "llvm_codegen.h" : interface between direct codegen and the lowerer     */
/*   the lowerer (llvm_lower.c). Only these two modules include this file;   */
/*   everything the rest of the compiler needs is declared in header.h.      */
/* ------------------------------------------------------------------------- */

#ifndef LLVM_CODEGEN_H
#define LLVM_CODEGEN_H

#include <llvm-c/Core.h>

/* Lower the optimized IR function back to Glulx. Phase B first builds a
   complete product with local labels; only a successful product is committed
   to asm.c. On success insts_out holds its static instruction count. */
extern int llvm_lower_routine(LLVMModuleRef mod, LLVMValueRef fn,
    const char **fail_reason, int *insts_out);

#endif
