/* ------------------------------------------------------------------------- */
/*   "llvm_codegen.h" : interface between the LLVM modules: code generation  */
/*   (llvm_codegen.c), the dialect it writes (llvm_dialect.c), what of the   */
/*   IR is defined (llvm_defined.c), optimization across calls               */
/*   (llvm_calls.c) and the lowerer (llvm_lower.c). Only these include this  */
/*   file; everything the rest of the compiler needs is declared in          */
/*   header.h.                                                               */
/* ------------------------------------------------------------------------- */

#ifndef LLVM_CODEGEN_H
#define LLVM_CODEGEN_H

#include <llvm-c/Core.h>
#include <llvm/Config/llvm-config.h>

/* The "memory" attribute is laid out differently before LLVM 20. */
#if LLVM_VERSION_MAJOR < 20
#error "LLVM 20 or later is needed"
#endif

/* ------------------------------------------------------------------------- */
/*   The dialect (llvm_dialect.c)                                            */
/*                                                                           */
/*   What LLVM has no word for is written in the IR as a call to a function  */
/*   named "i6...", and an Inform variable as a global named "i6.g<n>". What */
/*   such a name means is decided in llvm_dialect.c and nowhere else: the    */
/*   other modules get a description to build a call from, and the           */
/*   description of a call they find.                                        */
/* ------------------------------------------------------------------------- */

/* What a call may do, as flags. */
#define FX_READ   1     /* reads RAM or the i6 variables                     */
#define FX_WRITE  2
#define FX_RNG    4     /* changes state of the VM which is not in memory    */
#define FX_ALL    (FX_READ | FX_WRITE | FX_RNG)

typedef enum dialect_kind_e {
    DK_NONE,            /* not of the dialect: an LLVM intrinsic, a routine  */
    DK_SYM,             /* i6.sym(marker, value, symbol): a constant which   */
                        /*   the backpatcher has yet to fix                  */
    DK_DEREF,           /* i6.deref(address): the word there                 */
    DK_DEREF_STORE,     /* i6.deref.store(address, value)                    */
    DK_STKPUSH,         /* i6.stkpush(value)                                 */
    DK_STKPOP,          /* i6.stkpop()                                       */
    DK_CATCHTOK,        /* i6.catchtok(): the token of the @catch which the  */
    DK_CATCHFLAG,       /*   i6.catchflag(token) after it does; that answers */
                        /*   whether it branched                             */
    DK_CODEBYTES,       /* i6.codebytes.<n>(): code given as bytes           */
    DK_OPCODE,          /* i6.<opcode>: an instruction, its operands in      */
                        /*   whatever places the lowerer chooses             */
    DK_VERBATIM         /* i6.raw.<opcode>.<forms> or                        */
                        /*   i6.custom.<code>.<flags>.<forms>: one whose     */
                        /*   operands stay of the kind they were written as  */
} dialect_kind;

/* What a call does with the VM stack, besides taking the arguments listed. */
enum { DS_NONE,         /* nothing                                           */
       DS_USES,         /* something                                         */
       DS_COUNTED };    /* takes as many values as its second operand says:  */
                        /*   see llvm_dialect_uses_stack()                   */

/* The role of each operand of the Glulx instruction, in order:
     'v'  a value, the next argument of the call
     'g'  an Inform global which the instruction itself reads or writes: the
          next argument is the variable, not its value
     'p'  the VM stack, popped or pushed as the instruction does
     'r'  where the result goes, which is the value of the call
     'b'  where to branch to. The value of the call is whether it does.
   A name ending ".br" has a 'b', and one ending ".ss2" two results, both 'p'.
   One ending ".s" takes further arguments, which go on the VM stack with the
   first of them on top. */
#define DIALECT_MAX_OPERANDS 8
#define DIALECT_NAME_MAX 64

typedef struct dialect_op_s {
    dialect_kind kind;
    int32 opnum;        /* internal number of the opcode; -1 if custom       */
    int32 code;         /* of a custom opcode                                */
    int32 index;        /* DK_CODEBYTES: which                               */
    int  flags;         /* OPFLAG_ of the opcode                             */
    char roles[DIALECT_MAX_OPERANDS + 1];
    int  n_args;        /* arguments which the call must list                */
    int  more_on_stack; /* and may be followed by more (".s")                */
    int  has_result;    /* is an i32, not void                               */
    int  effects;       /* FX_: the most it does                             */
    int  total;         /* never faults, and always comes back               */
    int  stack;         /* DS_                                               */
    int  own_frame;     /* touches nothing but the stack of its routine      */
    int  calls;         /* its first argument is a routine which it calls    */
} dialect_op;

/* Describe a call to make. Each gives NULL, or the reason there is no such. */
extern const char *llvm_dialect_opcode(dialect_op *d, int32 opnum,
    int more_on_stack);
extern const char *llvm_dialect_verbatim(dialect_op *d, int32 opnum,
    int32 code, int flags, const char *forms);
extern void llvm_dialect_helper(dialect_op *d, dialect_kind kind, int32 index);

/* The function to call for it, declared with its type and attributes. */
extern LLVMValueRef llvm_dialect_function(LLVMModuleRef mod,
    const dialect_op *d);

/* Check one instruction: that any call in it is a well-formed one of the
   dialect, or of something else, and any variable it names a real one. Gives
   NULL, or what is wrong. *d describes the call, if it is one (DK_NONE for a
   call of something else, or no call). */
extern const char *llvm_dialect_check(LLVMValueRef in, dialect_op *d);
/* The same for every instruction of a routine. */
extern const char *llvm_dialect_check_function(LLVMValueRef fn);

/* Describe a call without checking it: DK_NONE if that cannot be done. */
extern dialect_kind llvm_dialect_describe(LLVMValueRef in, dialect_op *d);

/* Does the call do more with the VM stack than to take the arguments listed
   for it, or depend on the stack frame it is in? */
extern int  llvm_dialect_uses_stack(LLVMValueRef call, const dialect_op *d);
extern int  llvm_call_uses_stack(LLVMValueRef call);

/* The parts of an i6.sym constant, if v is one. */
extern int  llvm_dialect_symbol(LLVMValueRef v, int32 *marker, int32 *value,
    int32 *symindex);

/* An Inform variable: a global, or in a routine with a @catch a local, which
   has to be in memory there. */
enum { DV_NONE, DV_GLOBAL, DV_LOCAL };
extern int  llvm_dialect_variable(LLVMValueRef ptr, int *index);
extern LLVMValueRef llvm_dialect_variable_for(LLVMModuleRef mod, int kind,
    int index);

/* The effects of a call, according to the "memory" attribute of the call
   itself or else of the function called: anything, if neither has one. And
   to say on a call what is known of it. */
extern int  llvm_call_effects(LLVMValueRef call);
extern void llvm_set_call_effects(LLVMValueRef call, int effects);

extern void llvm_dialect_free(void);

/* ------------------------------------------------------------------------- */
/*   Undefined values (llvm_defined.c)                                       */
/* ------------------------------------------------------------------------- */

extern int  llvm_is_undefined(LLVMValueRef v);      /* undef or poison       */

/* Check that a routine, as it was built, does nothing which LLVM leaves
   undefined, whatever the program does. Gives NULL, or what might be. It has
   to pass llvm_dialect_check_function() first. */
extern const char *llvm_check_built(LLVMValueRef fn);

/* After the last of LLVM's passes: give any undefined value which makes no
   difference a fixed one, and remove each "freeze". Gives NULL, or what
   depends on an undefined value. */
extern const char *llvm_settle_undefined(LLVMValueRef fn);

/* One routine to optimize. */
typedef struct llvm_routine_s {
    LLVMValueRef fn;        /* NULL if there is no usable IR                 */
    LLVMValueRef original;  /* before predicate specialization, if tried    */
    int stack_arguments;    /* takes its arguments from the VM stack         */
    int keeps_locals;       /* has them in memory, for @catch                */
} llvm_routine;

/* Optimize all routines, the called ones before those which call them.
   symbol_map has the index of the routine which each symbol names, or -1, and
   optimize() runs the passes on one, returning whether that worked. The
   caller owns the returned module of originals, if any. */
extern LLVMModuleRef llvm_optimize_calls(LLVMModuleRef mod, llvm_routine *list,
    int count, const int *symbol_map, int (*optimize)(int));

/* Lower a legalized IR function to Glulx instructions. Gives NULL and a complete
   product, to be freed with llvm_dispose_lowered(), or else the reason there is
   none. This changes nothing in the assembler. asm.c can tell what the product
   comes to (llvm_measure_lowered_routine) and make it the code of the current
   routine (llvm_commit_lowered_routine). */
extern const char *llvm_lower_routine(LLVMValueRef fn,
    llvm_lowered_routine *product);
extern void llvm_dispose_lowered(llvm_lowered_routine *product);

#endif
