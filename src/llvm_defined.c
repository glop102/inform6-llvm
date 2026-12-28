/* ------------------------------------------------------------------------- */
/*   "llvm_defined" : Keeping undefined values out of the generated code     */
/*                                                                           */
/*   Part of inform6-llvm. Not part of the upstream Inform 6 compiler.       */
/*                                                                           */
/*   Glulx says what every instruction does, whatever its operands. LLVM     */
/*   does not: some give an undefined value (undef, poison), and to branch   */
/*   on one, or to get to an "unreachable", is undefined behavior, which it  */
/*   may take to never happen. So:                                           */
/*                                                                           */
/*   1. The IR built for a routine has nothing undefined in it, whatever the */
/*      program does. llvm_check_built() makes sure, before anything is      */
/*      optimized.                                                           */
/*   2. LLVM keeps the meaning of what is defined. It may still leave an     */
/*      undefined value where it makes no difference: on the way into a phi, */
/*      say, which is not looked at when control has come that way. Any      */
/*      value will do there. But one which something outside the routine can */
/*      see, or which decides where control goes, means that a mistake has   */
/*      been made. llvm_settle_undefined() tells these apart: it makes the   */
/*      former 0, and refuses the latter.                                    */
/*   3. From there on no operand is undefined, which the lowerer insists on. */
/*                                                                           */
/*   A "freeze" stands for one value, the same wherever it is used, even if  */
/*   its operand is undefined. By 3 that operand is a constant, or computed  */
/*   by Glulx instructions, once, into one place. It might be poison by      */
/*   LLVM's rules (an "add nsw" which overflows), but the instructions give  */
/*   some definite number all the same. So the operand can take the place of */
/*   the freeze, provided that LLVM's passes are not run again.              */
/* ------------------------------------------------------------------------- */

#include "header.h"
#include "llvm_codegen.h"

#include <llvm-c/Core.h>

extern int llvm_is_undefined(LLVMValueRef v)
{
    return LLVMIsUndef(v) || LLVMIsPoison(v);
}

/* ------------------------------------------------------------------------- */
/*   What the builder makes                                                  */
/* ------------------------------------------------------------------------- */

/* Can the branch, as far as its condition is constant, go to bb? */
static int may_go_to(LLVMValueRef term, LLVMBasicBlockRef bb)
{
    unsigned i, n = LLVMGetNumSuccessors(term);
    if (LLVMIsABranchInst(term) && LLVMIsConditional(term)
        && LLVMIsAConstantInt(LLVMGetCondition(term)))
        return LLVMGetSuccessor(term,
            LLVMConstIntGetZExtValue(LLVMGetCondition(term)) ? 0 : 1) == bb;
    for (i = 0; i < n; i++)
        if (LLVMGetSuccessor(term, i) == bb) return TRUE;
    return FALSE;
}

/* Can control get to the block from the start of the routine? This goes back
   from the block, since there is seldom much which leads to dead code. */
static int can_be_entered(LLVMBasicBlockRef target)
{
    LLVMBasicBlockRef entry =
        LLVMGetEntryBasicBlock(LLVMGetBasicBlockParent(target));
    LLVMBasicBlockRef *found = malloc(sizeof(*found) * 16);
    int n = 1, cap = 16, done, i, entered = FALSE;

    if (!found) fatalerror("Out of memory checking for dead code");
    found[0] = target;
    for (done = 0; done < n && !entered; done++) {
        LLVMUseRef use;
        if (found[done] == entry) entered = TRUE;
        for (use = LLVMGetFirstUse(LLVMBasicBlockAsValue(found[done])); use;
             use = LLVMGetNextUse(use)) {
            LLVMValueRef user = LLVMGetUser(use);
            LLVMBasicBlockRef from;
            if (!LLVMIsATerminatorInst(user) || !may_go_to(user, found[done]))
                continue;
            from = LLVMGetInstructionParent(user);
            for (i = 0; i < n && found[i] != from; i++) ;
            if (i < n) continue;
            if (n == cap) {
                LLVMBasicBlockRef *more =
                    realloc(found, sizeof(*found) * (size_t)(cap *= 2));
                if (!more) fatalerror("Out of memory checking for dead code");
                found = more;
            }
            found[n++] = from;
        }
    }
    free(found);
    return entered;
}

/* Does the instruction never go on to the next one? */
static int never_goes_on(LLVMValueRef in)
{
    dialect_op d;
    return in && llvm_dialect_describe(in, &d) != DK_NONE
        && (d.flags & OPFLAG_RETURNS);
}

static const char *check_built(LLVMValueRef in)
{
    LLVMOpcode opc = LLVMGetInstructionOpcode(in);
    LLVMValueRef v;
    int i, n = LLVMGetNumOperands(in);

    for (i = 0; i < n; i++)
        if (llvm_is_undefined(LLVMGetOperand(in, (unsigned)i)))
            return "undefined value built";

    /* Anything which is not listed is unknown, so it may be undefined. */
    switch (opc) {
    case LLVMAnd: case LLVMXor: case LLVMSExt:
    case LLVMPHI: case LLVMSelect: case LLVMSwitch: case LLVMBr: case LLVMRet:
    case LLVMLoad: case LLVMStore:
        return NULL;

    /* These are fine as such, but not with a promise about the operands. */
    case LLVMAdd: case LLVMSub: case LLVMMul: case LLVMTrunc:
        return LLVMGetNSW(in) || LLVMGetNUW(in)
            ? "arithmetic built which must not overflow" : NULL;
    case LLVMOr:
        return LLVMGetIsDisjoint(in)
            ? "arithmetic built which must not overflow" : NULL;
    case LLVMZExt:
        return LLVMGetNNeg(in) ? "extension built for one sign only" : NULL;
    case LLVMICmp:
        return LLVMGetICmpSameSign(in)
            ? "comparison built for one sign only" : NULL;

    case LLVMShl: case LLVMLShr: case LLVMAShr:
        if (opc == LLVMShl ? LLVMGetNSW(in) || LLVMGetNUW(in)
                : LLVMGetExact(in))
            return "shift built which must not lose bits";
        v = LLVMGetOperand(in, 1);
        return LLVMIsAConstantInt(v) && LLVMConstIntGetZExtValue(v)
                < LLVMGetIntTypeWidth(LLVMTypeOf(v))
            ? NULL : "shift built by an unsafe amount";

    case LLVMSDiv: case LLVMSRem:
        /* By 0 it faults in Glulx, and by -1 it can overflow. */
        if (opc == LLVMSDiv && LLVMGetExact(in))
            return "division built which must be exact";
        v = LLVMGetOperand(in, 1);
        return LLVMIsAConstantInt(v) && LLVMConstIntGetSExtValue(v) != 0
                && LLVMConstIntGetSExtValue(v) != -1
            ? NULL : "division built by an unsafe divisor";

    case LLVMAlloca:
        /* A local has a value from the start. */
        v = LLVMGetNextInstruction(in);
        return v && LLVMIsAStoreInst(v) && LLVMGetOperand(v, 1) == in
            ? NULL : "local built without a value";

    case LLVMCall:
        {   dialect_op d;
            return llvm_dialect_describe(in, &d) == DK_NONE
                ? "call built of something unknown" : NULL;
        }

    case LLVMUnreachable:
        return never_goes_on(LLVMGetPreviousInstruction(in))
                || !can_be_entered(LLVMGetInstructionParent(in))
            ? NULL : "end of code built where control can get to";

    default:
        return "instruction built which may be undefined";
    }
}

extern const char *llvm_check_built(LLVMValueRef fn)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    const char *why;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in)) {
            why = check_built(in);
            if (why) return why;
        }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/*   What the optimizer leaves                                               */
/* ------------------------------------------------------------------------- */

/* Does it matter what operand i of the instruction is? NULL if it only goes
   into the result, which is then no more defined than the operand. */
static const char *observes(LLVMValueRef in, int i)
{
    dialect_op d;
    if (LLVMGetTypeKind(LLVMTypeOf(LLVMGetOperand(in, (unsigned)i)))
        == LLVMPointerTypeKind)
        return "undefined address";
    switch (LLVMGetInstructionOpcode(in)) {
    case LLVMAdd: case LLVMSub: case LLVMMul:
    case LLVMAnd: case LLVMOr: case LLVMXor:
    case LLVMShl: case LLVMLShr: case LLVMAShr:
    case LLVMICmp: case LLVMSelect: case LLVMPHI: case LLVMFreeze:
    case LLVMZExt: case LLVMSExt: case LLVMTrunc:
        return NULL;
    case LLVMSDiv: case LLVMSRem: case LLVMUDiv: case LLVMURem:
        return i == 1 ? "undefined divisor" : NULL;
    case LLVMBr: case LLVMSwitch:
        return "undefined condition";
    case LLVMRet:
        return "undefined value returned";
    case LLVMStore:
        return "undefined value stored";
    case LLVMCall:
        /* Those of LLVM's own which get through compute something. So do some
           opcodes: LLVM may move these to where the result is not needed. */
        if (llvm_dialect_describe(in, &d) == DK_NONE)
            return llvm_call_effects(in) ? "undefined argument" : NULL;
        return d.total && !d.effects ? NULL : "undefined operand";
    default:
        return "undefined value used";
    }
}

/* Leave no operand undefined, and no freeze. Returns NULL, or what depends on
   an undefined value. */
extern const char *llvm_settle_undefined(LLVMValueRef fn)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in, next, v;
    const char *why;
    int i, n;

    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in)) {
            n = LLVMGetNumOperands(in);
            for (i = 0; i < n; i++) {
                v = LLVMGetOperand(in, (unsigned)i);
                if (!llvm_is_undefined(v)) continue;
                why = observes(in, i);
                if (why) return why;
                LLVMSetOperand(in, (unsigned)i, LLVMConstNull(LLVMTypeOf(v)));
            }
        }
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in; in = next) {
            next = LLVMGetNextInstruction(in);
            if (LLVMGetInstructionOpcode(in) != LLVMFreeze) continue;
            LLVMReplaceAllUsesWith(in, LLVMGetOperand(in, 0));
            LLVMInstructionEraseFromParent(in);
        }
    return NULL;
}
