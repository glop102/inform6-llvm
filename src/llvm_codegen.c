/* ------------------------------------------------------------------------- */
/*   "llvm_codegen" : Direct Glulx LLVM IR generation                        */
/*                                                                           */
/*   Part of inform6-llvm. Not part of the upstream Inform 6 compiler.       */
/*                                                                           */
/*   Expression and statement parsing build one LLVM function per routine,   */
/*   all in a single module shared by the whole compile. At the end of the   */
/*   pass llvm_calls.c has every function verified and run through LLVM's    */
/*   passes, the called routines before those which call them. Then each in  */
/*   turn is legalized into shapes the lowerer accepts and handed to         */
/*   llvm_lower.c, which turns it into Glulx instructions for the encoder    */
/*   in asm.c.                                                               */
/* ------------------------------------------------------------------------- */

#include "header.h"
#include "llvm_codegen.h"

#include <llvm-c/Core.h>
#ifdef LOWERER_TEST
#include <llvm-c/IRReader.h>
#endif
#include <llvm-c/Analysis.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Error.h>
#include <llvm-c/Transforms/PassBuilder.h>

static LLVMContextRef llctx;        /* created lazily, lives all compile     */
static LLVMModuleRef  llmod;        /* the one module holding every routine  */
/* For debugging files (-k), instructions carry debug locations whose "line"
   is a source position number from asm.c. LLVM knows how to maintain those
   through optimization. They need a dummy compile unit to hang from. */
static LLVMDIBuilderRef dibuilder;
static LLVMMetadataRef  difile, difntype;

static LLVMModuleRef  baseline_module;    /* unoptimized, for diagnostics */
static LLVMModuleRef  before_predicates;  /* shared by all frame checks */

static FILE *dump_file;             /* diagnostics dump, opened lazily       */

static int no_routines_direct;
static int no_routines_rejected;    /* could not be compiled               */

static int llvm_diagnostics_enabled(void)
{
    const char *value = getenv("I6_LLVM_DIAGNOSTICS");
    return value && value[0] && strcmp(value, "0") != 0;
}

static int llvm_dump_enabled(void)
{
    const char *value = getenv("I6_LLVM_DIAGNOSTICS");
    return value && strcmp(value, "ir") == 0;
}

/* The optimization pipeline (new pass manager syntax), run on one routine's
   function at a time, in the order llvm_calls.c decides. All IR-level
   optimization belongs here, or in the legalization after it; the lowerer only
   decides what depends on the target.

   By default instcombine aborts the process if one iteration does not reach
   a fixpoint, a self-check meant for LLVM's own tests.

   simplifycfg must not turn control flow into arithmetic. Left to itself it
   evaluates both sides of a condition and combines them, which is good for a
   processor with a branch predictor. In Glulx every instruction costs about the
   same and a comparison can only branch, so that is a loss. Let LLVM
   unroll within its size limits, without generating runtime trip checks
   and a remainder loop for an unknown trip count. */
#define SIMPLIFYCFG \
    "simplifycfg<no-speculate-blocks;no-simplify-cond-branch>"
#define LLVM_PASS_PIPELINE \
    "mem2reg,instcombine<no-verify-fixpoint>," SIMPLIFYCFG "," \
    "loop-simplify,lcssa,loop(loop-rotate),loop-mssa(licm),gvn,jump-threading,dse,adce," \
    SIMPLIFYCFG ",instsimplify,loop-unroll<partial;no-runtime>"

/* The i32 type; context-owned, so it is stable for the whole compile. */
static LLVMTypeRef    i32t;

enum direct_state_e {
    DIRECT_INACTIVE, DIRECT_BUILDING, DIRECT_REJECTED, DIRECT_READY
};

/* Inline assembly's "sp" operands ride a parse-time symbolic stack of
   SSA values. A symbolic value has no runtime stack presence, so
   wherever control flow diverges or joins the pending values are
   spilled to the real VM stack (real pushes at the same source point
   upstream pushed); sp reads past the symbolic window then pop the real
   stack, exactly as upstream's would.

   Stack-argument (Glulx C0) routines instead run in real-stack mode:
   their VM stack holds a dynamic number of caller arguments at entry,
   which no compile-time model can count, so every sp operand becomes a
   real, ordered push or pop (DK_STKPUSH, DK_STKPOP) and the explicit stack opcodes
   (@stkcopy and friends, calls with computed argument counts) emit
   verbatim. The opaque stack operations carry full side effects, so
   optimization preserves their order exactly as upstream executed it. */

/* All per-routine IR-build state, gathered into one container. Exactly
   one routine is being built at a time (`direct_ru`, reset at each
   routine_begin); a finished routine's function is retained past parse
   time as one of these so it can be lowered at end of pass. */
typedef struct routine_unit_s {
    enum direct_state_e state;
    LLVMBuilderRef bld;
    LLVMValueRef   fn;
    LLVMValueRef   original;
    LLVMMetadataRef subprogram;   /* scope of the debug locations, or NULL */
    LLVMValueRef  *locals;
    int            local_count;
    LLVMBasicBlockRef *labels;
    int            label_count;
    LLVMBasicBlockRef *entered;   /* blocks reachable source code transfers
                                     into (branch targets and the decided
                                     side of folded constant conditions)    */
    int            entered_count, entered_cap;
    const char    *reason;
    LLVMValueRef  *symstack;
    int            symstack_cap;
    int            symstack_depth;
    int            spilled;      /* values our code left on the real stack */
    int            stack_entry;  /* C0 routine: sp operands are real ops    */
    int            has_catch;    /* contains @catch: locals stay in memory  */
    int            insts_in;     /* size before optimization                */
    const char    *failed_stage; /* where optimization failed, or NULL      */
} routine_unit;

/* The one routine currently being built. */
static routine_unit direct_ru;

/* Those which are finished, to be lowered at the end of the pass. */
static routine_unit *retained_units;
static int retained_unit_count, retained_unit_cap;

static LLVMValueRef direct_helper_call(dialect_kind kind, LLVMValueRef *args,
    int count);

static int direct_symstack_spill(void);

/* ------------------------------------------------------------------------- */
/*   Parser-visible reachability                                              */
/*                                                                            */
/*   The parser reads two pieces of assembler state while still parsing the   */
/*   rest of the routine: execution_never_reaches_here (implicit returns,     */
/*   unreachable-statement handling) and labeluse[] (materializing forward    */
/*   labels). While a routine is parsed, this module is the only writer of    */
/*   both: returns, jumps and noreturn opcodes make the position unreachable, */
/*   binding a label or an entered continuation block makes it reachable, and */
/*   each reachable branch to a source label counts as a use.                 */
/*                                                                            */
/*   Reachability here is the source language's notion, which folds literal   */
/*   constant conditions; the IR keeps both sides of those. Code the parser   */
/*   considers unreachable may therefore still be built, for LLVM to delete.  */
/*   It must not mark anything as used or reachable.                          */
/* ------------------------------------------------------------------------- */

static void direct_model_close(void)
{
    if (direct_ru.state == DIRECT_BUILDING)
        asm_parser_note_flow_end();
}

static void direct_model_open(void)
{
    if (direct_ru.state == DIRECT_BUILDING)
        asm_parser_note_label();
}

/* Does reachable code transfer into bb? */
static int direct_model_entered(LLVMBasicBlockRef bb)
{
    int i;
    if (!bb) return FALSE;
    for (i = 0; i < direct_ru.entered_count; i++)
        if (direct_ru.entered[i] == bb) return TRUE;
    return FALSE;
}

/* Record that control transfers into bb (a branch target, or the decided
   side of a folded constant condition). If bb is a source label's block,
   this is also a use of the label. Branches out of unreachable code do not
   count. */
static void direct_model_branch_block(LLVMBasicBlockRef bb)
{
    int i;
    if (direct_ru.state != DIRECT_BUILDING || !bb
        || execution_never_reaches_here)
        return;
    if (!direct_model_entered(bb)) {
        if (direct_ru.entered_count >= direct_ru.entered_cap) {
            int nc = direct_ru.entered_cap ? direct_ru.entered_cap * 2 : 32;
            LLVMBasicBlockRef *n = realloc(direct_ru.entered,
                (size_t)nc * sizeof(*n));
            if (!n)
                fatalerror("Out of memory growing entered-block set");
            direct_ru.entered = n;
            direct_ru.entered_cap = nc;
        }
        direct_ru.entered[direct_ru.entered_count++] = bb;
    }
    if (direct_ru.labels)
        for (i = 0; i < direct_ru.label_count; i++)
            if (direct_ru.labels[i] == bb) {
                asm_parser_note_branch(i);
                return;
            }
}

/* Record an explicit branch to source label n. */
static void direct_model_branch_label(int n)
{
    if (direct_ru.state != DIRECT_BUILDING)
        return;
    if (n >= 0 && n < direct_ru.label_count && direct_ru.labels)
        direct_model_branch_block(direct_ru.labels[n]);
}

/* Escalate the routine to real-stack mode mid-build: once every
   pending symbolic value is spilled, the real VM stack holds exactly
   what upstream's would (elided push/pop pairs were net zero), so sp
   operands and the explicit stack opcodes can run verbatim from here
   on, exactly as they do in a stack-argument routine. FALSE only when
   the pending values cannot be spilled (terminated block). */
static int direct_stack_escalate(void)
{
    if (direct_ru.stack_entry) return TRUE;
    if (!direct_symstack_spill()) return FALSE;
    direct_ru.stack_entry = TRUE;
    return TRUE;
}

static LLVMValueRef direct_sympop(void)
{
    if (direct_ru.stack_entry)
        return direct_helper_call(DK_STKPOP, NULL, 0);
    if (direct_ru.symstack_depth > 0)
        return direct_ru.symstack[--direct_ru.symstack_depth];
    if (direct_ru.spilled > 0) {
        direct_ru.spilled--;
        return direct_helper_call(DK_STKPOP, NULL, 0);
    }
    /* Popping past everything this routine pushed: upstream emits the
       pop and lets the runtime stack answer, so run the rest of the
       routine against the real stack too. */
    if (!direct_stack_escalate()) {
        llvm_direct_reject("sp read with empty symbolic stack");
        return NULL;
    }
    return direct_helper_call(DK_STKPOP, NULL, 0);
}

static void direct_sympush(LLVMValueRef v)
{
    if (direct_ru.stack_entry) {
        (void)direct_helper_call(DK_STKPUSH, &v, 1);
        return;
    }
    if (direct_ru.symstack_depth >= direct_ru.symstack_cap) {
        int nc = direct_ru.symstack_cap ? direct_ru.symstack_cap * 2 : 64;
        LLVMValueRef *ns = realloc(direct_ru.symstack,
            (size_t)nc * sizeof(*ns));
        if (!ns)
            fatalerror("Out of memory growing direct symbolic stack");
        direct_ru.symstack = ns;
        direct_ru.symstack_cap = nc;
    }
    direct_ru.symstack[direct_ru.symstack_depth++] = v;
}

/* Materialize pending symbolic values onto the real VM stack (bottom
   first) ahead of a control-flow point. TRUE if the stack is clear. */
static int direct_symstack_spill(void)
{
    LLVMBasicBlockRef bb;
    int i;
    if (direct_ru.symstack_depth == 0) return TRUE;
    bb = LLVMGetInsertBlock(direct_ru.bld);
    if (!bb || LLVMGetBasicBlockTerminator(bb)) {
        llvm_direct_reject("VM stack value carried across control flow");
        return FALSE;
    }
    for (i = 0; i < direct_ru.symstack_depth; i++)
        (void)direct_helper_call(DK_STKPUSH, &direct_ru.symstack[i], 1);
    direct_ru.spilled += direct_ru.symstack_depth;
    direct_ru.symstack_depth = 0;
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/*   Legalization: IR-to-IR rewrites, run after the pass pipeline, that      */
/*   turn shapes LLVM likes into shapes the lowerer accepts. Any future      */
/*   shape normalization belongs here (or as a real LLVM pass), not in the   */
/*   lowerer.                                                                */
/* ------------------------------------------------------------------------- */

/* The optimizer merges accesses of different globals into a load/store
   through a select or phi of global POINTERS (instcombine,
   jump-threading and simplifycfg all do it).  The lowerer's operand
   model has no indirect global access, so this rewrite de-pointerizes
   them: every select/phi network whose leaves are all Inform variables is
   mirrored by an i32 "tag" network carrying the leaf's index, loads
   become tag-driven select chains of direct loads, and stores write
   every candidate global with either the new value or its own current
   value.  Extra reads/rewrites of plain VM globals are unobservable. */

static LLVMValueRef *unm_nodes;    /* ptr selects and phis */
static LLVMValueRef *unm_tags;     /* their i32 mirrors */
static int unm_node_count, unm_node_cap, unm_tag_cap;
static LLVMValueRef *unm_globals;  /* distinct leaf globals */
static int unm_global_count, unm_global_cap;

static void unm_grow(LLVMValueRef **list, int *cap, int need)
{
    LLVMValueRef *n;
    int nc = *cap ? *cap : 24;
    if (need <= *cap) return;
    while (nc < need) nc *= 2;
    n = realloc(*list, (size_t)nc * sizeof(*n));
    if (!n)
        fatalerror("Out of memory growing unmerge network");
    *list = n;
    *cap = nc;
}

static int unm_node_index(LLVMValueRef p)
{
    int i;
    for (i = 0; i < unm_node_count; i++)
        if (unm_nodes[i] == p) return i;
    return -1;
}

static int unm_global_index(LLVMValueRef g)
{
    int i;
    for (i = 0; i < unm_global_count; i++)
        if (unm_globals[i] == g) return i;
    return -1;
}

/* Validate the network reachable from p, registering nodes and leaf
   globals. Phis may be cyclic; a node being visited counts as valid. */
static int unm_validate(LLVMValueRef p)
{
    int idx, i, n;
    if (LLVMIsAGlobalVariable(p)) {
        if (llvm_dialect_variable(p, NULL) == DV_NONE) return FALSE;
        if (unm_global_index(p) < 0) {
            unm_grow(&unm_globals, &unm_global_cap, unm_global_count + 1);
            unm_globals[unm_global_count++] = p;
        }
        return TRUE;
    }
    if (!LLVMIsASelectInst(p) && !LLVMIsAPHINode(p)) return FALSE;
    idx = unm_node_index(p);
    if (idx >= 0) return TRUE;
    unm_grow(&unm_nodes, &unm_node_cap, unm_node_count + 1);
    unm_grow(&unm_tags, &unm_tag_cap, unm_node_count + 1);
    idx = unm_node_count++;
    unm_nodes[idx] = p;
    unm_tags[idx] = NULL;
    if (LLVMIsASelectInst(p))
        return unm_validate(LLVMGetOperand(p, 1))
            && unm_validate(LLVMGetOperand(p, 2));
    n = LLVMCountIncoming(p);
    for (i = 0; i < n; i++)
        if (!unm_validate(LLVMGetIncomingValue(p, i))) return FALSE;
    return TRUE;
}

/* The i32 tag mirroring pointer value p, built beside p's definition.
   Phi tags are created empty by the caller before any operands are
   resolved, so cycles terminate here. */
static LLVMValueRef unm_tag_of(LLVMBuilderRef b, LLVMValueRef p)
{
    int idx;
    if (LLVMIsAGlobalVariable(p))
        return LLVMConstInt(i32t, (unsigned)unm_global_index(p), FALSE);
    idx = unm_node_index(p);
    if (unm_tags[idx]) return unm_tags[idx];
    /* Selects only: phi tags were pre-created.  Resolve both child
       tags before positioning: recursion moves the builder, and the
       mirror select must sit exactly at p to keep dominance. */
    {   LLVMValueRef t1 = unm_tag_of(b, LLVMGetOperand(p, 1));
        LLVMValueRef t2 = unm_tag_of(b, LLVMGetOperand(p, 2));
        LLVMPositionBuilderBefore(b, p);
        unm_tags[idx] = LLVMBuildSelect(b, LLVMGetOperand(p, 0),
            t1, t2, "unmerge.tag");
    }
    return unm_tags[idx];
}

/* Prepare the tag network for the already-validated pointer p. */
static LLVMValueRef unm_build_tags(LLVMBuilderRef b, LLVMValueRef root)
{
    int i, j, n;
    /* Empty phi tags first, so cyclic references resolve. */
    for (i = 0; i < unm_node_count; i++) {
        if (!LLVMIsAPHINode(unm_nodes[i]) || unm_tags[i]) continue;
        LLVMPositionBuilderBefore(b, unm_nodes[i]);
        unm_tags[i] = LLVMBuildPhi(b, i32t, "unmerge.tag");
    }
    for (i = 0; i < unm_node_count; i++) {
        if (!LLVMIsAPHINode(unm_nodes[i])) continue;
        if (LLVMCountIncoming(unm_tags[i]) > 0) continue;
        n = LLVMCountIncoming(unm_nodes[i]);
        for (j = 0; j < n; j++) {
            LLVMValueRef iv = unm_tag_of(b,
                LLVMGetIncomingValue(unm_nodes[i], j));
            LLVMBasicBlockRef ib = LLVMGetIncomingBlock(unm_nodes[i], j);
            LLVMAddIncoming(unm_tags[i], &iv, &ib, 1);
        }
    }
    return unm_tag_of(b, root);
}

static void unmerge_pointer_selects(LLVMValueRef f)
{
    LLVMBuilderRef b = LLVMCreateBuilderInContext(llctx);
    LLVMBasicBlockRef bb;
    LLVMValueRef in, next;
    int changed, i;

    for (bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb)) {
        for (in = LLVMGetFirstInstruction(bb); in; in = next) {
            LLVMValueRef ptr, tag, v;
            int is_load;
            next = LLVMGetNextInstruction(in);
            if (LLVMIsALoadInst(in)) {
                if (LLVMTypeOf(in) != i32t) continue;
                ptr = LLVMGetOperand(in, 0);
                is_load = TRUE;
            }
            else if (LLVMIsAStoreInst(in)) {
                if (LLVMTypeOf(LLVMGetOperand(in, 0)) != i32t) continue;
                ptr = LLVMGetOperand(in, 1);
                is_load = FALSE;
            }
            else continue;
            if (LLVMIsAGlobalVariable(ptr)) continue;
            unm_node_count = 0;
            unm_global_count = 0;
            if (!unm_validate(ptr) || unm_global_count < 1) continue;
            tag = unm_build_tags(b, ptr);
            LLVMPositionBuilderBefore(b, in);
            if (is_load) {
                /* select(tag==0, load g0, select(tag==1, load g1, ...)) */
                v = LLVMBuildLoad2(b, i32t,
                    unm_globals[unm_global_count - 1], "");
                for (i = unm_global_count - 2; i >= 0; i--) {
                    LLVMValueRef cmp = LLVMBuildICmp(b, LLVMIntEQ, tag,
                        LLVMConstInt(i32t, (unsigned)i, FALSE), "");
                    v = LLVMBuildSelect(b, cmp,
                        LLVMBuildLoad2(b, i32t, unm_globals[i], ""),
                        v, "");
                }
                LLVMReplaceAllUsesWith(in, v);
            }
            else {
                /* Each candidate takes the new value or keeps its own. */
                LLVMValueRef stored = LLVMGetOperand(in, 0);
                for (i = 0; i < unm_global_count; i++) {
                    LLVMValueRef cmp = LLVMBuildICmp(b, LLVMIntEQ, tag,
                        LLVMConstInt(i32t, (unsigned)i, FALSE), "");
                    LLVMValueRef cur = LLVMBuildLoad2(b, i32t,
                        unm_globals[i], "");
                    v = LLVMBuildSelect(b, cmp, stored, cur, "");
                    LLVMBuildStore(b, v, unm_globals[i]);
                }
            }
            LLVMInstructionEraseFromParent(in);
        }
    }
    /* Sweep the now-dead pointer selects and phis (innermost last). */
    do {
        changed = FALSE;
        for (bb = LLVMGetFirstBasicBlock(f); bb;
             bb = LLVMGetNextBasicBlock(bb)) {
            for (in = LLVMGetFirstInstruction(bb); in; in = next) {
                next = LLVMGetNextInstruction(in);
                if ((LLVMIsASelectInst(in) || LLVMIsAPHINode(in))
                    && !LLVMGetFirstUse(in)
                    && LLVMGetTypeKind(LLVMTypeOf(in))
                       == LLVMPointerTypeKind) {
                    LLVMInstructionEraseFromParent(in);
                    changed = TRUE;
                }
            }
        }
    } while (changed);
    LLVMDisposeBuilder(b);
}

/* The optimizer recognizes bit-twiddling idioms and replaces them with
   intrinsics which Glulx has no opcodes for. Spell them out again. */

static LLVMValueRef build_shl(LLVMBuilderRef b, LLVMValueRef x, unsigned n)
{   return LLVMBuildShl(b, x, LLVMConstInt(i32t, n, FALSE), "");
}
static LLVMValueRef build_lshr(LLVMBuilderRef b, LLVMValueRef x, unsigned n)
{   return LLVMBuildLShr(b, x, LLVMConstInt(i32t, n, FALSE), "");
}
static LLVMValueRef build_and(LLVMBuilderRef b, LLVMValueRef x, uint32_t m)
{   return LLVMBuildAnd(b, x, LLVMConstInt(i32t, m, FALSE), "");
}

/* Exchange adjacent groups of n bits; mask selects every other group. */
static LLVMValueRef build_bit_swap(LLVMBuilderRef b, LLVMValueRef x,
    unsigned n, uint32_t mask)
{
    return LLVMBuildOr(b, build_shl(b, build_and(b, x, mask), n),
        build_and(b, build_lshr(b, x, n), mask), "");
}

static LLVMValueRef build_byte_swap(LLVMBuilderRef b, LLVMValueRef x)
{
    x = build_bit_swap(b, x, 8, 0x00FF00FFu);
    return LLVMBuildOr(b, build_shl(b, x, 16), build_lshr(b, x, 16), "");
}

/* Comparisons of a population count with 1 are how "is x a power of two?"
   comes back: rewrite those users with x & (x-1), and leave any others. */
static void expand_power_of_two_tests(LLVMBuilderRef b, LLVMValueRef call,
    LLVMValueRef x)
{
    LLVMTypeRef t = LLVMTypeOf(x);
    LLVMUseRef use, next;
    for (use = LLVMGetFirstUse(call); use; use = next) {
        LLVMValueRef cmp = LLVMGetUser(use), less, r, k;
        uint64_t c;
        next = LLVMGetNextUse(use);
        if (!LLVMIsAICmpInst(cmp)) continue;
        k = LLVMGetOperand(cmp, 1);
        if (LLVMGetOperand(cmp, 0) != call || !LLVMIsAConstantInt(k)) continue;
        c = LLVMConstIntGetZExtValue(k);
        LLVMPositionBuilderBefore(b, cmp);
        less = LLVMBuildAdd(b, x, LLVMConstAllOnes(t), "");
        switch (LLVMGetICmpPredicate(cmp)) {
        case LLVMIntULT:
        case LLVMIntUGT:
            /* At most one bit set, or more than one. */
            if (c != (LLVMGetICmpPredicate(cmp) == LLVMIntULT ? 2u : 1u))
                continue;
            r = LLVMBuildICmp(b, LLVMGetICmpPredicate(cmp) == LLVMIntULT
                    ? LLVMIntEQ : LLVMIntNE,
                LLVMBuildAnd(b, x, less, ""), LLVMConstNull(t), "");
            break;
        case LLVMIntEQ:
        case LLVMIntNE:
            /* Exactly one bit set, or not. */
            if (c != 1) continue;
            r = LLVMBuildICmp(b, LLVMGetICmpPredicate(cmp) == LLVMIntEQ
                    ? LLVMIntUGT : LLVMIntULE,
                LLVMBuildXor(b, x, less, ""), less, "");
            break;
        default:
            continue;
        }
        LLVMReplaceAllUsesWith(cmp, r);
        LLVMInstructionEraseFromParent(cmp);
        /* The list of uses has changed. */
        next = LLVMGetFirstUse(call);
    }
}

static void expand_intrinsics(LLVMValueRef f)
{
    LLVMBuilderRef b = LLVMCreateBuilderInContext(llctx);
    LLVMBasicBlockRef bb;
    LLVMValueRef in, next;

    for (bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb)) {
        for (in = LLVMGetFirstInstruction(bb); in; in = next) {
            LLVMValueRef callee, x, y, r;
            LLVMTypeRef t;
            const char *name;
            size_t len;
            unsigned w;

            next = LLVMGetNextInstruction(in);
            if (!LLVMIsACallInst(in)) continue;
            callee = LLVMGetCalledValue(in);
            if (!LLVMIsAFunction(callee)) continue;
            name = LLVMGetValueName2(callee, &len);
            if (strncmp(name, "llvm.", 5) != 0) continue;
            name += 5;
            t = LLVMTypeOf(in);
            if (LLVMGetTypeKind(t) != LLVMIntegerTypeKind) continue;
            w = LLVMGetIntTypeWidth(t);
            x = LLVMGetOperand(in, 0);
            if (strncmp(name, "ctpop.", 6) == 0) {
                expand_power_of_two_tests(b, in, x);
                next = LLVMGetNextInstruction(in);
            }
            LLVMPositionBuilderBefore(b, in);
            if (strncmp(name, "scmp.", 5) == 0
                || strncmp(name, "ucmp.", 5) == 0) {
                int is_signed = name[0] == 's';
                y = LLVMGetOperand(in, 1);
                r = LLVMBuildSub(b,
                    LLVMBuildZExt(b, LLVMBuildICmp(b,
                        is_signed ? LLVMIntSGT : LLVMIntUGT, x, y, ""),
                        i32t, ""),
                    LLVMBuildZExt(b, LLVMBuildICmp(b,
                        is_signed ? LLVMIntSLT : LLVMIntULT, x, y, ""),
                        i32t, ""), "");
            }
            else if (w > 32)
                continue;
            else if (strncmp(name, "ctpop.", 6) == 0) {
                x = LLVMBuildZExtOrBitCast(b, x, i32t, "");
                r = LLVMBuildSub(b, x,
                    build_and(b, build_lshr(b, x, 1), 0x55555555u), "");
                r = LLVMBuildAdd(b, build_and(b, r, 0x33333333u),
                    build_and(b, build_lshr(b, r, 2), 0x33333333u), "");
                r = build_and(b, LLVMBuildAdd(b, r, build_lshr(b, r, 4), ""),
                    0x0F0F0F0Fu);
                r = build_lshr(b, LLVMBuildMul(b, r,
                    LLVMConstInt(i32t, 0x01010101u, FALSE), ""), 24);
            }
            else if (strncmp(name, "bswap.", 6) == 0) {
                r = build_byte_swap(b,
                    LLVMBuildZExtOrBitCast(b, x, i32t, ""));
                if (w < 32) r = build_lshr(b, r, 32 - w);
            }
            else if (strncmp(name, "bitreverse.", 11) == 0) {
                r = LLVMBuildZExtOrBitCast(b, x, i32t, "");
                r = build_bit_swap(b, r, 1, 0x55555555u);
                r = build_bit_swap(b, r, 2, 0x33333333u);
                r = build_byte_swap(b, build_bit_swap(b, r, 4, 0x0F0F0F0Fu));
                if (w < 32) r = build_lshr(b, r, 32 - w);
            }
            else if (w == 32 && strncmp(name, "usub.sat.", 9) == 0) {
                y = LLVMGetOperand(in, 1);
                r = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntUGT, x, y, ""),
                    LLVMBuildSub(b, x, y, ""), LLVMConstNull(i32t), "");
            }
            else if (w == 32 && strncmp(name, "uadd.sat.", 9) == 0) {
                y = LLVMGetOperand(in, 1);
                r = LLVMBuildAdd(b, x, y, "");
                r = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, r, x, ""),
                    LLVMConstAllOnes(i32t), r, "");
            }
            else
                continue;
            if (w < 32) r = LLVMBuildTrunc(b, r, t, "");
            LLVMReplaceAllUsesWith(in, r);
            LLVMInstructionEraseFromParent(in);
        }
    }
    LLVMDisposeBuilder(b);
}

/* InstCombine turns "x is one of two constants" into arithmetic and a single
   comparison when it can: (x & ~4) == 1, or (x - 3) <u 2. Two comparisons are
   never slower in Glulx, and faster if the first one settles it. */
static void split_pair_tests(LLVMValueRef f)
{
    LLVMBuilderRef b = LLVMCreateBuilderInContext(llctx);
    LLVMBasicBlockRef bb;
    LLVMValueRef in, next;

    for (bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb)) {
        for (in = LLVMGetFirstInstruction(bb); in; in = next) {
            LLVMValueRef math, x, m, k, r;
            LLVMIntPredicate p;
            uint32_t c, n, first, second;
            int either;

            next = LLVMGetNextInstruction(in);
            if (!LLVMIsAICmpInst(in)) continue;
            math = LLVMGetOperand(in, 0);
            k = LLVMGetOperand(in, 1);
            if (LLVMTypeOf(k) != i32t || !LLVMIsAConstantInt(k)
                || !LLVMIsABinaryOperator(math)
                || LLVMGetNextUse(LLVMGetFirstUse(math)))
                continue;
            x = LLVMGetOperand(math, 0);
            m = LLVMGetOperand(math, 1);
            if (!LLVMIsAConstantInt(m)) continue;
            p = LLVMGetICmpPredicate(in);
            c = (uint32_t)LLVMConstIntGetZExtValue(m);
            n = (uint32_t)LLVMConstIntGetZExtValue(k);

            if (LLVMGetInstructionOpcode(math) == LLVMAnd
                && (p == LLVMIntEQ || p == LLVMIntNE)) {
                uint32_t bit = ~c;
                if (bit == 0 || (bit & (bit - 1)) || (n & bit)) continue;
                first = n;
                second = n | bit;
                either = p == LLVMIntEQ;
            }
            else if (LLVMGetInstructionOpcode(math) == LLVMAdd
                && (p == LLVMIntULT || p == LLVMIntUGT)) {
                /* The sum is below n, or not. */
                if (p == LLVMIntUGT) n++;
                if (n == 2) first = 0 - c;                  /* 0 or 1 */
                else if (n == 0xFFFFFFFEu) first = n - c;   /* the last two */
                else continue;
                second = first + 1;
                either = (p == LLVMIntULT) == (n == 2);
            }
            else continue;

            LLVMPositionBuilderBefore(b, in);
            p = either ? LLVMIntEQ : LLVMIntNE;
            r = LLVMBuildICmp(b, p, x, LLVMConstInt(i32t, first, FALSE), "");
            m = LLVMBuildICmp(b, p, x, LLVMConstInt(i32t, second, FALSE), "");
            r = either ? LLVMBuildOr(b, r, m, "") : LLVMBuildAnd(b, r, m, "");
            LLVMReplaceAllUsesWith(in, r);
            LLVMInstructionEraseFromParent(in);
            LLVMInstructionEraseFromParent(math);
        }
    }
    LLVMDisposeBuilder(b);
}

/* Is v a condition when used by this instruction, not a value? */
static int tests_condition(LLVMValueRef user, LLVMValueRef v)
{
    if (LLVMIsABranchInst(user)) return TRUE;
    if (LLVMIsASelectInst(user) && LLVMGetOperand(user, 0) == v) return TRUE;
    return !LLVMIsAPHINode(user) && !LLVMIsAICmpInst(user)
        && LLVMTypeOf(user) == LLVMTypeOf(v);
}

/* LICM and GVN compute a comparison early, to keep the result for later. In
   Glulx that takes several instructions and a local, and then another to test
   it, while a branch can just as well do the comparison itself. So move each
   comparison back to where it is tested. For repeated branches comparing
   an argument to a constant, each can test the argument directly without
   keeping a second computed operand alive. */
static void sink_comparisons(LLVMValueRef f)
{
    LLVMBuilderRef b = LLVMCreateBuilderInContext(llctx);
    LLVMBasicBlockRef bb;
    LLVMValueRef in, next;

    for (bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb)) {
        for (in = LLVMGetFirstInstruction(bb); in; in = next) {
            LLVMUseRef use = LLVMGetFirstUse(in);
            next = LLVMGetNextInstruction(in);
            if (!LLVMIsAICmpInst(in) || !use) continue;
            if (LLVMGetNextUse(use)) {
                LLVMUseRef u;
                if (!LLVMIsAArgument(LLVMGetOperand(in, 0))
                    || !LLVMIsAConstantInt(LLVMGetOperand(in, 1))) continue;
                for (u = use; u; u = LLVMGetNextUse(u))
                    if (!LLVMIsABranchInst(LLVMGetUser(u))) break;
                if (u) continue;
                while (LLVMGetNextUse(use)) {
                    LLVMValueRef branch = LLVMGetUser(use);
                    LLVMValueRef cmp = LLVMInstructionClone(in);
                    LLVMPositionBuilderBefore(b, branch);
                    LLVMInsertIntoBuilder(b, cmp);
                    LLVMSetCondition(branch, cmp);
                    use = LLVMGetFirstUse(in);
                }
            }
            if (LLVMGetInstructionParent(LLVMGetUser(use)) == bb
                || !tests_condition(LLVMGetUser(use), in))
                continue;
            LLVMInstructionRemoveFromParent(in);
            LLVMPositionBuilderBefore(b, LLVMGetUser(use));
            LLVMInsertIntoBuilder(b, in);
        }
    }
    LLVMDisposeBuilder(b);
}

/* The optimizer shrinks arithmetic to 8, 16 or stranger numbers of bits when
   only the low bits matter. Glulx has only 32-bit registers, so do it all in
   32 bits again: each narrow value gets a wide counterpart, whose bits above
   the narrow width are garbage until something needs them. (i1 is not
   "narrow" here. The lowerer represents that as 0 or 1.) */

static struct wide_pair { LLVMValueRef narrow, wide; } *wide_map;
static int wide_count, wide_cap;

/* The width of v if it is a narrow integer, or otherwise 0. */
static unsigned narrow_width(LLVMValueRef v)
{
    LLVMTypeRef t = LLVMTypeOf(v);
    unsigned w;
    if (LLVMGetTypeKind(t) != LLVMIntegerTypeKind) return 0;
    w = LLVMGetIntTypeWidth(t);
    return w > 1 && w < 32 ? w : 0;
}

static LLVMValueRef wide_note(LLVMValueRef narrow, LLVMValueRef wide)
{
    if (wide_count >= wide_cap) {
        int nc = wide_cap ? wide_cap * 2 : 64;
        struct wide_pair *n = realloc(wide_map, (size_t)nc * sizeof(*n));
        if (!n)
            fatalerror("Out of memory widening integers");
        wide_map = n;
        wide_cap = nc;
    }
    wide_map[wide_count].narrow = narrow;
    wide_map[wide_count++].wide = wide;
    return wide;
}

static LLVMValueRef zero_high_bits(LLVMBuilderRef b, LLVMValueRef x,
    unsigned w)
{   return build_and(b, x, (1u << w) - 1);
}

static LLVMValueRef sign_high_bits(LLVMBuilderRef b, LLVMValueRef x,
    unsigned w)
{
    if (w == 8 || w == 16)     /* Glulx has opcodes for these */
        return LLVMBuildSExt(b, LLVMBuildTrunc(b, x,
            LLVMIntTypeInContext(llctx, w), ""), i32t, "");
    return LLVMBuildAShr(b, build_shl(b, x, 32 - w),
        LLVMConstInt(i32t, 32 - w, FALSE), "");
}

/* The wide counterpart of a narrow value, built beside its definition; NULL
   if it comes from something unknown. The counterpart of a phi is made empty,
   for the caller to fill in. */
static LLVMValueRef wide_of(LLVMBuilderRef b, LLVMValueRef v)
{
    LLVMValueRef x, y = NULL, r;
    LLVMOpcode op;
    unsigned w = narrow_width(v);
    int i, is_signed;

    if (LLVMIsAConstantInt(v))
        return LLVMConstInt(i32t, LLVMConstIntGetZExtValue(v), FALSE);
    if (!LLVMIsAInstruction(v)) return NULL;
    for (i = 0; i < wide_count; i++)
        if (wide_map[i].narrow == v) return wide_map[i].wide;

    op = LLVMGetInstructionOpcode(v);
    if (op == LLVMPHI) {
        LLVMPositionBuilderBefore(b, v);
        return wide_note(v, LLVMBuildPhi(b, i32t, "wide"));
    }

    x = LLVMGetOperand(v, op == LLVMSelect ? 1 : 0);
    if (narrow_width(x)) x = wide_of(b, x);
    else if (LLVMTypeOf(x) != i32t && op != LLVMZExt && op != LLVMSExt)
        return NULL;
    if (LLVMGetNumOperands(v) > 1) {
        y = LLVMGetOperand(v, op == LLVMSelect ? 2 : 1);
        if (!narrow_width(y) || !(y = wide_of(b, y))) return NULL;
    }
    if (!x) return NULL;
    LLVMPositionBuilderBefore(b, v);

    switch (op) {
    case LLVMTrunc:
        r = x;
        break;
    case LLVMZExt:
        w = narrow_width(LLVMGetOperand(v, 0));
        r = w ? zero_high_bits(b, x, w) : LLVMBuildZExt(b, x, i32t, "");
        break;
    case LLVMSExt:
        w = narrow_width(LLVMGetOperand(v, 0));
        r = w ? sign_high_bits(b, x, w) : LLVMBuildSExt(b, x, i32t, "");
        break;
    case LLVMAdd: case LLVMSub: case LLVMMul:
    case LLVMAnd: case LLVMOr: case LLVMXor:
        r = LLVMBuildBinOp(b, op, x, y, "");
        break;
    case LLVMShl:
        r = LLVMBuildShl(b, x, zero_high_bits(b, y, w), "");
        break;
    case LLVMLShr: case LLVMUDiv: case LLVMURem:
        r = LLVMBuildBinOp(b, op, zero_high_bits(b, x, w),
            zero_high_bits(b, y, w), "");
        break;
    case LLVMAShr:
        r = LLVMBuildAShr(b, sign_high_bits(b, x, w),
            zero_high_bits(b, y, w), "");
        break;
    case LLVMSDiv: case LLVMSRem:
        r = LLVMBuildBinOp(b, op, sign_high_bits(b, x, w),
            sign_high_bits(b, y, w), "");
        break;
    case LLVMSelect:
        r = LLVMBuildSelect(b, LLVMGetOperand(v, 0), x, y, "");
        break;
    case LLVMCall:
        {   size_t len;
            LLVMValueRef callee = LLVMGetCalledValue(v);
            const char *name = LLVMIsAFunction(callee)
                ? LLVMGetValueName2(callee, &len) : "";
            LLVMIntPredicate p;
            if (strncmp(name, "llvm.smax.", 10) == 0) p = LLVMIntSGT;
            else if (strncmp(name, "llvm.smin.", 10) == 0) p = LLVMIntSLT;
            else if (strncmp(name, "llvm.umax.", 10) == 0) p = LLVMIntUGT;
            else if (strncmp(name, "llvm.umin.", 10) == 0) p = LLVMIntULT;
            else return NULL;
            is_signed = name[5] == 's';
            x = is_signed ? sign_high_bits(b, x, w) : zero_high_bits(b, x, w);
            y = is_signed ? sign_high_bits(b, y, w) : zero_high_bits(b, y, w);
            r = LLVMBuildSelect(b, LLVMBuildICmp(b, p, x, y, ""), x, y, "");
        }
        break;
    default:
        return NULL;
    }
    return wide_note(v, r);
}

/* Returns FALSE if the function has a narrow value which is not understood. */
static int widen_narrow_integers(LLVMValueRef f)
{
    LLVMBuilderRef b = LLVMCreateBuilderInContext(llctx);
    LLVMBasicBlockRef bb;
    LLVMValueRef in, next, x, y, r;
    int i, changed, ok = TRUE;

    wide_count = 0;
    for (bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb)) {
        for (in = LLVMGetFirstInstruction(bb); in; in = next) {
            LLVMOpcode op = LLVMGetInstructionOpcode(in);
            unsigned w;
            next = LLVMGetNextInstruction(in);
            /* Loop unrolling can introduce arithmetic on a one-bit
               induction variable after InstCombine. Work modulo two. */
            if ((op == LLVMAdd || op == LLVMSub || op == LLVMMul)
                && LLVMGetIntTypeWidth(LLVMTypeOf(in)) == 1) {
                LLVMPositionBuilderBefore(b, in);
                r = LLVMBuildBinOp(b, op == LLVMMul ? LLVMAnd : LLVMXor,
                    LLVMGetOperand(in, 0), LLVMGetOperand(in, 1), "");
                LLVMReplaceAllUsesWith(in, r);
                LLVMInstructionEraseFromParent(in);
                continue;
            }
            if (narrow_width(in)
                || (op != LLVMZExt && op != LLVMSExt && op != LLVMTrunc
                    && op != LLVMICmp && op != LLVMSwitch))
                continue;
            w = narrow_width(LLVMGetOperand(in, 0));
            if (!w || !(x = wide_of(b, LLVMGetOperand(in, 0)))) continue;
            y = op == LLVMICmp ? wide_of(b, LLVMGetOperand(in, 1)) : x;
            if (!y) continue;
            LLVMPositionBuilderBefore(b, in);
            if (op == LLVMZExt)
                r = zero_high_bits(b, x, w);
            else if (op == LLVMSExt)
                r = sign_high_bits(b, x, w);
            else if (op == LLVMTrunc)
                r = LLVMBuildTrunc(b, x, LLVMTypeOf(in), "");
            else if (op == LLVMICmp) {
                LLVMIntPredicate p = LLVMGetICmpPredicate(in);
                if (p == LLVMIntSLT || p == LLVMIntSLE
                    || p == LLVMIntSGT || p == LLVMIntSGE) {
                    x = sign_high_bits(b, x, w);
                    /* A constant folds to one. */
                    y = sign_high_bits(b, y, w);
                }
                else {
                    x = zero_high_bits(b, x, w);
                    y = zero_high_bits(b, y, w);
                }
                r = LLVMBuildICmp(b, p, x, y, "");
            }
            else {
                int n = LLVMGetNumOperands(in) / 2 - 1;
                r = LLVMBuildSwitch(b, zero_high_bits(b, x, w),
                    LLVMGetSuccessor(in, 0), (unsigned)n);
                for (i = 1; i <= n; i++)
                    LLVMAddCase(r, wide_of(b, LLVMGetOperand(in, 2 * i)),
                        LLVMGetSuccessor(in, i));
                LLVMInstructionEraseFromParent(in);
                continue;
            }
            LLVMReplaceAllUsesWith(in, r);
            LLVMInstructionEraseFromParent(in);
        }
    }
    /* Filling in one phi may make another. */
    for (i = 0; i < wide_count; i++) {
        LLVMValueRef phi = wide_map[i].narrow;
        unsigned k, n;
        if (!LLVMIsAPHINode(phi)) continue;
        n = LLVMCountIncoming(phi);
        for (k = 0; k < n; k++) {
            LLVMValueRef v = wide_of(b, LLVMGetIncomingValue(phi, k));
            LLVMBasicBlockRef from = LLVMGetIncomingBlock(phi, k);
            if (!v) {
                ok = FALSE;
                v = LLVMGetUndef(i32t);
            }
            LLVMAddIncoming(wide_map[i].wide, &v, &from, 1);
        }
    }
    /* Remove the narrow originals. Phis may refer to each other in a cycle,
       so cut those first. */
    for (i = 0; i < wide_count; i++)
        if (LLVMIsAPHINode(wide_map[i].narrow))
            LLVMReplaceAllUsesWith(wide_map[i].narrow,
                LLVMGetUndef(LLVMTypeOf(wide_map[i].narrow)));
    do {
        changed = FALSE;
        for (i = 0; i < wide_count; i++) {
            in = wide_map[i].narrow;
            if (in && !LLVMGetFirstUse(in)) {
                LLVMInstructionEraseFromParent(in);
                wide_map[i].narrow = NULL;
                changed = TRUE;
            }
        }
    } while (changed);
    for (i = 0; i < wide_count; i++)
        if (wide_map[i].narrow) ok = FALSE;
    LLVMDisposeBuilder(b);
    return ok;
}

/* ------------------------------------------------------------------------- */
/*   Entry points (called from asm.c)                                        */
/* ------------------------------------------------------------------------- */

/* Discard the routine being built (or just lowered): its function is
   deleted from the shared module. Routines never reference each other's
   functions directly (calls are opaque operations of the dialect), so a
   deletion is always safe. */
static void direct_dispose_ir(void)
{
    if (direct_ru.bld) {
        LLVMDisposeBuilder(direct_ru.bld);
        direct_ru.bld = NULL;
    }
    if (direct_ru.fn) {
        LLVMDeleteFunction(direct_ru.fn);
        direct_ru.fn = NULL;
    }
    free(direct_ru.locals);
    direct_ru.locals = NULL;
    free(direct_ru.labels);
    direct_ru.labels = NULL;
    free(direct_ru.entered);
    direct_ru.entered = NULL;
    direct_ru.entered_count = direct_ru.entered_cap = 0;
    free(direct_ru.symstack);
    direct_ru.symstack = NULL;
    direct_ru.local_count = 0;
    direct_ru.label_count = 0;
    direct_ru.symstack_cap = 0;
    direct_ru.symstack_depth = 0;
}

extern void llvm_direct_reject(const char *reason)
{
    if (direct_ru.state != DIRECT_BUILDING)
        return;
    direct_ru.reason = reason;
    direct_dispose_ir();
    direct_ru.state = DIRECT_REJECTED;
    /* The routine will be an error, so its flow no longer matters. Don't
       leave the parser believing that the rest of it is unreachable. */
    asm_parser_note_label();
}

extern void llvm_direct_routine_begin(const char *name, int local_count,
    int embedded_flag, int stack_arguments)
{
    (void)embedded_flag;
    direct_ru.state = DIRECT_INACTIVE;
    direct_ru.reason = NULL;
    direct_ru.symstack_depth = 0;
    direct_ru.spilled = 0;
    direct_ru.has_catch = FALSE;
    /* C0 routines receive the count and arguments on the VM stack. */
    direct_ru.stack_entry = stack_arguments;
    llvm_direct_expression_reset();

    if (!llctx) {
        llctx = LLVMContextCreate();
        i32t = LLVMInt32TypeInContext(llctx);
        llmod = LLVMModuleCreateWithNameInContext("i6", llctx);
        LLVMSetDataLayout(llmod, "e-p:32:32-i32:32-n32");
        if (debugfile_switch) {
            dibuilder = LLVMCreateDIBuilder(llmod);
            difile = LLVMDIBuilderCreateFile(dibuilder, "i6", 2, "", 0);
            (void)LLVMDIBuilderCreateCompileUnit(dibuilder,
                LLVMDWARFSourceLanguageC, difile, "", 0, TRUE, "", 0, 0,
                "", 0, LLVMDWARFEmissionFull, 0, FALSE, FALSE, "", 0, "", 0);
            difntype = LLVMDIBuilderCreateSubroutineType(dibuilder, difile,
                NULL, 0, LLVMDIFlagZero);
        }
    }
    {   LLVMTypeRef *params = local_count
            ? malloc((size_t)local_count * sizeof(*params)) : NULL;
        LLVMTypeRef ft;
        char *fname;
        int i;
        if (local_count && !params)
            fatalerror("Out of memory creating direct LLVM parameters");
        for (i = 0; i < local_count; i++)
            params[i] = i32t;
        ft = LLVMFunctionType(i32t, params, (unsigned)local_count, FALSE);
        /* The "i6fn." prefix keeps routine names out of the "i6.*"
           helper-declaration namespace; LLVM uniquifies duplicates. */
        fname = malloc(strlen(name) + 7);
        if (!fname)
            fatalerror("Out of memory creating direct LLVM function");
        sprintf(fname, "i6fn.%s", name);
        direct_ru.fn = LLVMAddFunction(llmod, fname, ft);
        direct_ru.subprogram = NULL;
        if (dibuilder) {
            direct_ru.subprogram = LLVMDIBuilderCreateFunction(dibuilder,
                difile, fname, strlen(fname), "", 0, difile, 0, difntype,
                TRUE, TRUE, 0, LLVMDIFlagZero, TRUE);
            LLVMSetSubprogram(direct_ru.fn, direct_ru.subprogram);
        }
        free(fname);
        free(params);
    }
    direct_ru.bld = LLVMCreateBuilderInContext(llctx);
    LLVMPositionBuilderAtEnd(direct_ru.bld,
        LLVMAppendBasicBlockInContext(llctx, direct_ru.fn, "entry"));
    direct_ru.local_count = local_count;
    direct_ru.locals = local_count
        ? calloc((size_t)local_count + 1, sizeof(*direct_ru.locals)) : NULL;
    if (local_count && !direct_ru.locals)
        fatalerror("Out of memory creating direct LLVM locals");
    {   int i;
        for (i = 1; i <= local_count; i++) {
            direct_ru.locals[i] = LLVMBuildAlloca(direct_ru.bld, i32t, "local");
            LLVMBuildStore(direct_ru.bld,
                LLVMGetParam(direct_ru.fn, (unsigned)(i-1)), direct_ru.locals[i]);
        }
    }
    /* Make the initial pop visible to the lowerer. Its consumer can often
       read sp directly, just as for an explicit @pull. */
    if (stack_arguments)
        LLVMBuildStore(direct_ru.bld, direct_helper_call(DK_STKPOP, NULL, 0),
            direct_ru.locals[1]);
    direct_ru.state = DIRECT_BUILDING;
}

/* @throw resumes at the matching @catch with the locals as they are at the
   throw, which may happen inside any call made in between. No CFG edge shows
   that, so in SSA form the resumed code would see the values from before the
   catch. In a routine with a @catch, therefore, each local becomes a global
   (DV_LOCAL): memory which every opaque call may read and write. The lowerer puts
   it in the slot of the argument, so that need not be stored first. */
static void direct_home_locals(void)
{
    int i;
    for (i = 1; i <= direct_ru.local_count; i++) {
        LLVMValueRef home, arg = LLVMGetParam(direct_ru.fn, (unsigned)(i-1));
        LLVMInstructionEraseFromParent(LLVMGetUser(LLVMGetFirstUse(arg)));
        home = llvm_dialect_variable_for(llmod, DV_LOCAL, i);
        LLVMReplaceAllUsesWith(direct_ru.locals[i], home);
        LLVMInstructionEraseFromParent(direct_ru.locals[i]);
        direct_ru.locals[i] = NULL;
    }
}

extern void llvm_direct_routine_finish(int embedded_flag,
    int fallthrough_reachable)
{
    LLVMBasicBlockRef bb;
    if (direct_ru.state != DIRECT_BUILDING)
        return;
    bb = LLVMGetInsertBlock(direct_ru.bld);
    if (fallthrough_reachable) {
        if (!bb || LLVMGetBasicBlockTerminator(bb)) {
            llvm_direct_reject("invalid fallthrough block");
            return;
        }
        LLVMBuildRet(direct_ru.bld, LLVMConstInt(i32t,
            embedded_flag ? 0 : 1, FALSE));
    }
    else if (!bb || !LLVMGetBasicBlockTerminator(bb)) {
        /* The front end says fallthrough is unreachable, but the builder is
           parked on an open block.  Two benign shapes end this way: a
           compiler label bound at an unreachable point (if/else where both
           arms return) and a continuation only entered through branches the
           front end folded to constants.  Upstream emitted no code on these
           paths, so sealing the block with unreachable is exact.  A single
           empty entry block instead means the body was raw-assembled behind
           the builder's back, which every emitter must announce; reject so
           a missed announcement cannot silently drop a routine body. */
        if (!bb || (LLVMGetEntryBasicBlock(direct_ru.fn) == bb
                && !LLVMGetNextBasicBlock(bb))) {
            llvm_direct_reject("empty direct body");
            return;
        }
        LLVMBuildUnreachable(direct_ru.bld);
    }
    LLVMDisposeBuilder(direct_ru.bld);
    direct_ru.bld = NULL;
    if (direct_ru.has_catch)
        direct_home_locals();
    direct_ru.state = DIRECT_READY;
}

extern void llvm_direct_routine_abandon(void)
{
    if (direct_ru.state != DIRECT_INACTIVE) {
        if (llvm_diagnostics_enabled())
            printf("LLVM-BACKEND\tname=%s\tbackend=none"
                   "\tstage=direct-abandon\tinput=-1\temitted=-1"
                   "\treason=source-errors\n",
                llvm_current_routine_name());
    }
    direct_dispose_ir();
    direct_ru.state = DIRECT_INACTIVE;
    direct_ru.reason = NULL;
}

static int direct_can_emit(void)
{
    LLVMBasicBlockRef bb;
    if (direct_ru.state != DIRECT_BUILDING)
        return FALSE;
    bb = LLVMGetInsertBlock(direct_ru.bld);
    if (!bb || LLVMGetBasicBlockTerminator(bb)) {
        if (bb && execution_never_reaches_here)
            return FALSE;
        llvm_direct_reject("operation after terminator");
        return FALSE;
    }
    {   int point = asm_parser_take_sequence_point();
        if (point && direct_ru.subprogram)
            LLVMSetCurrentDebugLocation2(direct_ru.bld,
                LLVMDIBuilderCreateDebugLocation(llctx, (unsigned)point, 0,
                    direct_ru.subprogram, NULL));
    }
    return TRUE;
}

extern int llvm_direct_can_generate(void)
{
    LLVMBasicBlockRef bb;
    if (direct_ru.state != DIRECT_BUILDING)
        return FALSE;
    bb = LLVMGetInsertBlock(direct_ru.bld);
    if (!bb)
        return FALSE;
    if (!LLVMGetBasicBlockTerminator(bb))
        return TRUE;
    return !execution_never_reaches_here;
}

static LLVMValueRef direct_global_var(int32 index)
{
    return llvm_dialect_variable_for(llmod, DV_GLOBAL, (int)index);
}

/* An operand whose value will be fixed up by the backpatcher (a routine
   address, string address, etc.) must survive optimization as an opaque
   token, not fold as an integer. */
extern llvm_direct_value llvm_direct_constant(int32 value, int marker,
    int32 symindex)
{
    LLVMValueRef args[3];
    if (!direct_can_emit()) return NULL;
    if (!marker)
        return LLVMConstInt(i32t, (uint32_t)value, FALSE);
    args[0] = LLVMConstInt(i32t, (unsigned)marker, FALSE);
    args[1] = LLVMConstInt(i32t, (uint32_t)value, FALSE);
    args[2] = LLVMConstInt(i32t, (uint32_t)symindex, FALSE);
    return direct_helper_call(DK_SYM, args, 3);
}

extern llvm_direct_value llvm_direct_load_local(int source)
{
    if (!direct_can_emit()) return NULL;
    if (source < 1 || source > direct_ru.local_count) {
        llvm_direct_reject("invalid local expression");
        return NULL;
    }
    return LLVMBuildLoad2(direct_ru.bld, i32t, direct_ru.locals[source], "local");
}

extern llvm_direct_value llvm_direct_load_global(int source)
{
    if (!direct_can_emit()) return NULL;
    if (source < MAX_LOCAL_VARIABLES) {
        llvm_direct_reject("invalid global expression");
        return NULL;
    }
    return LLVMBuildLoad2(direct_ru.bld, i32t,
        direct_global_var(source - MAX_LOCAL_VARIABLES), "global");
}

extern llvm_direct_value llvm_direct_unary(int operator_number,
    llvm_direct_value operand)
{
    if (!direct_can_emit() || !operand) return NULL;
    switch (operator_number) {
    case UNARY_MINUS_OP:
        return LLVMBuildNeg(direct_ru.bld, operand, "neg");
    case ARTNOT_OP:
        return LLVMBuildNot(direct_ru.bld, operand, "not");
    default:
        llvm_direct_reject("unsupported unary expression operator");
        return NULL;
    }
}

extern llvm_direct_value llvm_direct_binary(int operator_number,
    llvm_direct_value left, llvm_direct_value right)
{
    if (!direct_can_emit() || !left || !right) return NULL;
    switch (operator_number) {
    case PLUS_OP:
        return LLVMBuildAdd(direct_ru.bld, left, right, "add");
    case MINUS_OP:
        return LLVMBuildSub(direct_ru.bld, left, right, "sub");
    case TIMES_OP:
        return LLVMBuildMul(direct_ru.bld, left, right, "mul");
    case ARTAND_OP:
        return LLVMBuildAnd(direct_ru.bld, left, right, "and");
    case ARTOR_OP:
        return LLVMBuildOr(direct_ru.bld, left, right, "or");
    default:
        llvm_direct_reject("unsupported binary expression operator");
        return NULL;
    }
}

/* Build a call of the dialect: of the function which llvm_dialect.c declares
   for the description, with the type and attributes that follow from it. NULL,
   with the routine rejected, if the arguments are not those it asks for. */
static LLVMValueRef direct_dialect_call(const dialect_op *d, LLVMValueRef *args,
    int count)
{
    LLVMValueRef f;
    if (d->more_on_stack ? count < d->n_args : count != d->n_args) {
        llvm_direct_reject("dialect call argument count mismatch");
        return NULL;
    }
    f = llvm_dialect_function(llmod, d);
    return LLVMBuildCall2(direct_ru.bld, LLVMGlobalGetValueType(f), f, args,
        (unsigned)count, d->has_result ? "opaque" : "");
}

static LLVMValueRef direct_helper_call(dialect_kind kind, LLVMValueRef *args,
    int count)
{
    dialect_op d;
    llvm_dialect_helper(&d, kind, -1);
    return direct_dialect_call(&d, args, count);
}

/* A Glulx instruction with its operands in no particular places. Any
   arguments after those it reads go on the VM stack (more_on_stack). */
static LLVMValueRef direct_opcode_call(int32 opnum, int more_on_stack,
    LLVMValueRef *args, int count)
{
    dialect_op d;
    const char *why = llvm_dialect_opcode(&d, opnum, more_on_stack);
    if (why) {
        llvm_direct_reject(why);
        return NULL;
    }
    return direct_dialect_call(&d, args, count);
}

extern llvm_direct_value llvm_direct_division(int operator_number,
    llvm_direct_value left, llvm_direct_value right, int check_zero)
{
    LLVMValueRef args[3], condition, error_fn, divisor = right;
    if (!direct_can_emit() || !left || !right) return NULL;
    if (operator_number != DIVIDE_OP && operator_number != REMAINDER_OP) {
        llvm_direct_reject("invalid division operator");
        return NULL;
    }
    if (check_zero) {
        assembly_operand error_routine = veneer_routine(RT__Err_VR);
        LLVMBasicBlockRef error = LLVMAppendBasicBlockInContext(
            llctx, direct_ru.fn, "divide.zero");
        LLVMBasicBlockRef valid = LLVMAppendBasicBlockInContext(
            llctx, direct_ru.fn, "divide.valid");
        LLVMBasicBlockRef join = LLVMAppendBasicBlockInContext(
            llctx, direct_ru.fn, "divide.join");
        LLVMValueRef incoming[2];
        LLVMBasicBlockRef blocks[2];

        condition = LLVMBuildICmp(direct_ru.bld, LLVMIntEQ, right,
            LLVMConstInt(i32t, 0, FALSE), "divide.iszero");
        LLVMBuildCondBr(direct_ru.bld, condition, error, valid);

        LLVMPositionBuilderAtEnd(direct_ru.bld, error);
        error_fn = llvm_direct_constant(error_routine.value,
            error_routine.marker, error_routine.symindex);
        args[0] = error_fn;
        args[1] = LLVMConstInt(i32t, 1, FALSE);
        args[2] = LLVMConstInt(i32t, DBYZERO_RTE, FALSE);
        (void)direct_opcode_call(call_gc, TRUE, args, 3);
        LLVMBuildBr(direct_ru.bld, join);

        LLVMPositionBuilderAtEnd(direct_ru.bld, valid);
        LLVMBuildBr(direct_ru.bld, join);

        LLVMPositionBuilderAtEnd(direct_ru.bld, join);
        divisor = LLVMBuildPhi(direct_ru.bld, i32t, "divide.divisor");
        incoming[0] = LLVMConstInt(i32t, 1, FALSE);
        incoming[1] = right;
        blocks[0] = error;
        blocks[1] = valid;
        LLVMAddIncoming(divisor, incoming, blocks, 2);
    }
    else if (LLVMIsAConstantInt(right)) {
        int32 value = (int32)LLVMConstIntGetSExtValue(right);
        if (value != 0 && value != -1)
            return LLVMBuildBinOp(direct_ru.bld,
                operator_number == DIVIDE_OP ? LLVMSDiv : LLVMSRem,
                left, right, "arithmetic");
    }
    args[0] = left; args[1] = divisor;
    return direct_opcode_call(operator_number == DIVIDE_OP ? div_gc : mod_gc,
        FALSE, args, 2);
}

/* Array bounds are nonnegative. With wrapping subtraction, indices below
   low (including negative ones) compare above the range as unsigned. */
extern llvm_direct_value llvm_direct_in_bounds(llvm_direct_value index,
    int32 low, int32 limit)
{
    LLVMValueRef offset, test;
    if (!direct_can_emit() || !index) return NULL;
    offset = low ? LLVMBuildSub(direct_ru.bld, index,
        LLVMConstInt(i32t, low, FALSE), "offset") : index;
    test = LLVMBuildICmp(direct_ru.bld, LLVMIntULT, offset,
        LLVMConstInt(i32t, limit > low ? limit - low : 0, FALSE), "in.bounds");
    return LLVMBuildZExt(direct_ru.bld, test, i32t, "boolean");
}

extern llvm_direct_value llvm_direct_compare(int operator_number,
    llvm_direct_value left, llvm_direct_value right)
{
    LLVMIntPredicate predicate;
    LLVMValueRef condition;
    if (!direct_can_emit() || !left || !right) return NULL;
    switch (operator_number) {
    case CONDEQUALS_OP: predicate = LLVMIntEQ;  break;
    case NOTEQUAL_OP:   predicate = LLVMIntNE;  break;
    case GE_OP:         predicate = LLVMIntSGE; break;
    case GREATER_OP:    predicate = LLVMIntSGT; break;
    case LE_OP:         predicate = LLVMIntSLE; break;
    case LESS_OP:       predicate = LLVMIntSLT; break;
    default:
        llvm_direct_reject("unsupported comparison operator");
        return NULL;
    }
    condition = LLVMBuildICmp(direct_ru.bld, predicate, left, right, "compare");
    return LLVMBuildZExt(direct_ru.bld, condition, i32t, "boolean");
}

/* A source-level function call. Glulx has dedicated opcodes for zero to
   three arguments; larger calls pass every argument on the VM stack, which
   the opaque-call scheme carries as explicit ".s" arguments in runtime pop
   order (first argument popped first). Calls have unknown effects, so the
   opaque declaration stays unmarked and acts as a full barrier. */
extern llvm_direct_value llvm_direct_call(llvm_direct_value function,
    llvm_direct_value *arguments, int count)
{
    static const int32 direct_call_opcodes[4] =
        { callf_gc, callfi_gc, callfii_gc, callfiii_gc };
    LLVMValueRef stackargs[6], *args, result;
    int i;
    if (!direct_can_emit() || !function) return NULL;
    if (count < 0) {
        llvm_direct_reject("unsupported call arity");
        return NULL;
    }
    for (i = 0; i < count; i++)
        if (!arguments[i]) return NULL;
    if (count <= 3) {
        args = stackargs;
        args[0] = function;
        for (i = 0; i < count; i++)
            args[1 + i] = arguments[i];
        return direct_opcode_call(direct_call_opcodes[count], FALSE, args,
            count + 1);
    }
    args = malloc((size_t)(count + 2) * sizeof(*args));
    if (!args)
        fatalerror("Out of memory building direct call arguments");
    args[0] = function;
    args[1] = LLVMConstInt(i32t, (uint32_t)count, FALSE);
    for (i = 0; i < count; i++)
        args[2 + i] = arguments[i];
    result = direct_opcode_call(call_gc, TRUE, args, count + 2);
    free(args);
    return result;
}

/* A Glulx opcode with no native IR form, emitted as a typed opaque call
   whose centralized effect grading pins its ordering. Store-form opcodes
   return the stored value; void opcodes return a non-NULL sentinel so
   callers can distinguish success from rejection. */
extern llvm_direct_value llvm_direct_glulx_op(const char *opcode,
    llvm_direct_value *arguments, int count)
{
    LLVMValueRef args[16], result;
    int32 opnum;
    int flags, n_src, i;
    if (!direct_can_emit()) return NULL;
    opnum = glulx_opcode_by_name(opcode);
    if (opnum < 0) {
        llvm_direct_reject("unknown direct opcode");
        return NULL;
    }
    flags = glulx_opcode_flags(opnum);
    if ((flags & (OPFLAG_STORE2 | OPFLAG_BRANCH))) {
        llvm_direct_reject("unsupported direct opcode shape");
        return NULL;
    }
    n_src = glulx_opcode_operand_count(opnum)
        - ((flags & OPFLAG_STORE) ? 1 : 0);
    if (count != n_src || count > 16) {
        llvm_direct_reject("direct opcode arity mismatch");
        return NULL;
    }
    for (i = 0; i < count; i++) {
        if (!arguments[i]) return NULL;
        args[i] = arguments[i];
    }
    result = direct_opcode_call(opnum, FALSE, args, count);
    if (!result) return NULL;
    /* Opcodes that never return (quit, restart...) end the block. */
    if (flags & OPFLAG_RETURNS) {
        LLVMBuildUnreachable(direct_ru.bld);
        direct_model_close();
    }
    return (flags & OPFLAG_STORE) ? result : (llvm_direct_value)direct_ru.fn;
}

extern llvm_direct_value llvm_direct_store_local_value(int destination,
    llvm_direct_value value)
{
    if (!direct_can_emit() || !value) return NULL;
    if (destination < 1 || destination > direct_ru.local_count) {
        llvm_direct_reject("invalid local assignment");
        return NULL;
    }
    LLVMBuildStore(direct_ru.bld, value, direct_ru.locals[destination]);
    return value;
}

extern llvm_direct_value llvm_direct_store_global_value(int destination,
    llvm_direct_value value)
{
    if (!direct_can_emit() || !value) return NULL;
    if (destination < MAX_LOCAL_VARIABLES) {
        llvm_direct_reject("invalid global assignment");
        return NULL;
    }
    LLVMBuildStore(direct_ru.bld, value,
        direct_global_var(destination - MAX_LOCAL_VARIABLES));
    return value;
}

extern void llvm_direct_adjust_variable(int variable, int amount)
{
    LLVMValueRef pointer, value;
    if (!direct_can_emit()) return;
    if (variable >= 1 && variable <= direct_ru.local_count)
        pointer = direct_ru.locals[variable];
    else if (variable >= MAX_LOCAL_VARIABLES)
        pointer = direct_global_var(variable - MAX_LOCAL_VARIABLES);
    else {
        llvm_direct_reject("invalid adjusted variable");
        return;
    }
    value = LLVMBuildLoad2(direct_ru.bld, i32t, pointer, "adjust.value");
    value = LLVMBuildAdd(direct_ru.bld, value,
        LLVMConstInt(i32t, (uint32_t)amount, FALSE), "adjust");
    LLVMBuildStore(direct_ru.bld, value, pointer);
}

/* Anything still pending on the symbolic stack dies with the call
   frame, exactly as upstream's physically pushed values would. */
static void direct_discard_symstack(void)
{
    direct_ru.symstack_depth = 0;
    direct_ru.spilled = 0;
}

extern void llvm_direct_return_value(llvm_direct_value value)
{
    if (!direct_can_emit() || !value) return;
    direct_discard_symstack();
    LLVMBuildRet(direct_ru.bld, value);
    direct_model_close();
}

extern void llvm_direct_note_statement(int statement_code)
{
    if (direct_ru.state != DIRECT_BUILDING)
        return;
    if (statement_code != RETURN_CODE && statement_code != BOX_CODE
        && statement_code != RTRUE_CODE
        && statement_code != RFALSE_CODE && statement_code != JUMP_CODE
        && statement_code != IF_CODE && statement_code != BREAK_CODE
        && statement_code != CONTINUE_CODE && statement_code != DO_CODE
        && statement_code != FOR_CODE && statement_code != WHILE_CODE
        && statement_code != SWITCH_CODE && statement_code != PRINT_CODE
        && statement_code != PRINT_RET_CODE
        && statement_code != NEW_LINE_CODE && statement_code != GIVE_CODE
        && statement_code != MOVE_CODE && statement_code != REMOVE_CODE
        && statement_code != FONT_CODE && statement_code != STYLE_CODE
        && statement_code != STRING_CODE && statement_code != QUIT_CODE
        && statement_code != OBJECTLOOP_CODE
        && statement_code != SPACES_CODE
        && statement_code != INVERSION_CODE)
        llvm_direct_reject("unsupported statement");
}

extern void llvm_direct_return_constant(int32 value)
{
    if (!direct_can_emit()) return;
    direct_discard_symstack();
    LLVMBuildRet(direct_ru.bld, LLVMConstInt(i32t, (uint32_t)value, FALSE));
    direct_model_close();
}

static LLVMBasicBlockRef direct_label_block(int label)
{
    int i;
    if (label < 0) {
        llvm_direct_reject("invalid source label");
        return NULL;
    }
    if (label >= direct_ru.label_count) {
        int new_count = label + 1;
        LLVMBasicBlockRef *new_labels = realloc(direct_ru.labels,
            (size_t)new_count * sizeof(*new_labels));
        if (!new_labels)
            fatalerror("Out of memory creating direct LLVM labels");
        direct_ru.labels = new_labels;
        for (i = direct_ru.label_count; i < new_count; i++)
            direct_ru.labels[i] = NULL;
        direct_ru.label_count = new_count;
    }
    if (!direct_ru.labels[label])
        direct_ru.labels[label] = LLVMAppendBasicBlockInContext(
            llctx, direct_ru.fn, "label");
    return direct_ru.labels[label];
}

extern llvm_direct_block llvm_direct_new_block(void)
{
    if (direct_ru.state != DIRECT_BUILDING)
        return NULL;
    return LLVMAppendBasicBlockInContext(llctx, direct_ru.fn, "control");
}

extern llvm_direct_block llvm_direct_source_block(int label)
{
    if (direct_ru.state != DIRECT_BUILDING)
        return NULL;
    return direct_label_block(label);
}

extern void llvm_direct_bind_block(llvm_direct_block block)
{
    LLVMBasicBlockRef current;
    if (direct_ru.state != DIRECT_BUILDING || !block)
        return;
    current = LLVMGetInsertBlock(direct_ru.bld);
    if (current && !LLVMGetBasicBlockTerminator(current))
        LLVMBuildBr(direct_ru.bld, block);
    LLVMPositionBuilderAtEnd(direct_ru.bld, block);
    /* Upstream reaches this position by falling through (model open) or
       because its stream transfers here; a continuation only entered
       through folded-away branches stays unreachable. */
    if (!execution_never_reaches_here || direct_model_entered(block))
        direct_model_open();
}

extern void llvm_direct_jump_block(llvm_direct_block block)
{
    if (!direct_can_emit() || !block)
        return;
    LLVMBuildBr(direct_ru.bld, block);
    direct_model_branch_block(block);
    direct_model_close();
}

extern void llvm_direct_branch(llvm_direct_value condition,
    llvm_direct_block true_block, llvm_direct_block false_block)
{
    LLVMValueRef test;
    if (!direct_can_emit() || !condition || !true_block || !false_block)
        return;
    test = LLVMBuildICmp(direct_ru.bld, LLVMIntNE, condition,
        LLVMConstInt(i32t, 0, FALSE), "condition");
    LLVMBuildCondBr(direct_ru.bld, test, true_block, false_block);
    direct_model_branch_block(true_block);
    direct_model_branch_block(false_block);
}

/* As llvm_direct_branch, but for a condition leaf whose operand upstream
   may fold (upstream folds a plain constant: the branch side
   becomes an unconditional @jump when taken, nothing when not). The IR
   CondBr is identical either way; only the parser-state model follows
   upstream's fold. branch_on_true names the side upstream branches to;
   the other side is upstream's fallthrough. */
extern void llvm_direct_branch_leaf(const assembly_operand *leaf,
    llvm_direct_value condition, llvm_direct_block true_block,
    llvm_direct_block false_block, int branch_on_true, int negated)
{
    LLVMValueRef test;
    int truth;
    if (!direct_can_emit() || !condition || !true_block || !false_block)
        return;
    if (!leaf || leaf->marker != 0 || !is_constant_ot(leaf->type)) {
        llvm_direct_branch(condition, true_block, false_block);
        return;
    }
    test = LLVMBuildICmp(direct_ru.bld, LLVMIntNE, condition,
        LLVMConstInt(i32t, 0, FALSE), "condition");
    LLVMBuildCondBr(direct_ru.bld, test, true_block, false_block);
    /* Upstream's stream continues only into the decided side: as an
       emitted @jump when that is the branch target (unreachable after),
       or as plain fallthrough when it is not (nothing emitted). */
    truth = (leaf->value != 0) != (negated != 0);
    direct_model_branch_block(truth
        ? (LLVMBasicBlockRef)true_block
        : (LLVMBasicBlockRef)false_block);
    if ((branch_on_true != 0) == truth)
        direct_model_close();
}

extern llvm_direct_block llvm_direct_current_block(void)
{
    if (direct_ru.state != DIRECT_BUILDING)
        return NULL;
    return LLVMGetInsertBlock(direct_ru.bld);
}

extern llvm_direct_value llvm_direct_phi(llvm_direct_value first,
    llvm_direct_block first_block, llvm_direct_value second,
    llvm_direct_block second_block)
{
    LLVMValueRef phi, values[2];
    LLVMBasicBlockRef blocks[2];
    if (!direct_can_emit() || !first || !first_block || !second
        || !second_block)
        return NULL;
    phi = LLVMBuildPhi(direct_ru.bld, i32t, "condition.value");
    values[0] = first; values[1] = second;
    blocks[0] = first_block; blocks[1] = second_block;
    LLVMAddIncoming(phi, values, blocks, 2);
    return phi;
}

/* An empty phi in the current block, for loops whose back-edge value
   does not exist yet; incoming edges are appended with
   llvm_direct_phi_add.  A phi left with missing edges fails the
   direct-verify stage, so soft failures stay safe. */
extern llvm_direct_value llvm_direct_phi_empty(void)
{
    if (!direct_can_emit()) return NULL;
    return LLVMBuildPhi(direct_ru.bld, i32t, "loop.value");
}

extern void llvm_direct_phi_add(llvm_direct_value phi,
    llvm_direct_value value, llvm_direct_block block)
{
    LLVMValueRef v = value;
    LLVMBasicBlockRef b = block;
    if (direct_ru.state != DIRECT_BUILDING
        || !phi || !value || !block)
        return;
    LLVMAddIncoming(phi, &v, &b, 1);
}

extern llvm_direct_value llvm_direct_phi_list(llvm_direct_value *values,
    llvm_direct_block *blocks, int count)
{
    LLVMValueRef phi;
    int i;
    if (!direct_can_emit() || count < 1)
        return NULL;
    for (i = 0; i < count; i++)
        if (!values[i] || !blocks[i]) return NULL;
    phi = LLVMBuildPhi(direct_ru.bld, i32t, "condition.value");
    LLVMAddIncoming(phi, (LLVMValueRef *)values,
        (LLVMBasicBlockRef *)blocks, (unsigned)count);
    return phi;
}

extern void llvm_direct_jump(int label)
{
    LLVMBasicBlockRef target;
    if (!direct_can_emit()) return;
    if (!direct_symstack_spill()) return;
    target = direct_label_block(label);
    if (target) {
        LLVMBuildBr(direct_ru.bld, target);
        direct_model_branch_label(label);
        direct_model_close();
    }
}

extern void llvm_direct_bind_label(int label)
{
    LLVMBasicBlockRef current, target;
    asm_parser_bind_label(label);
    if (direct_ru.state != DIRECT_BUILDING)
        return;
    if (!direct_symstack_spill()) return;
    target = direct_label_block(label);
    if (!target) return;
    current = LLVMGetInsertBlock(direct_ru.bld);
    if (current && !LLVMGetBasicBlockTerminator(current))
        LLVMBuildBr(direct_ru.bld, target);
    LLVMPositionBuilderAtEnd(direct_ru.bld, target);
    /* A label inside a wholly unreachable statement that nothing has
       jumped to does not make its position reachable. */
    if (asm_parser_label_is_dead(label))
        asm_parser_drop_label(label);
    else
        direct_model_open();
}

/* Bind a label which nothing after this point can branch to, unless nothing
   before it did either. Returns whether the label is used. */
extern int llvm_direct_resolve_label(int label)
{
    LLVMBasicBlockRef target;
    LLVMBuilderRef builder;
    if (asm_parser_label_is_used(label)) {
        llvm_direct_bind_label(label);
        return TRUE;
    }
    asm_parser_drop_label(label);
    if (direct_ru.state != DIRECT_BUILDING)
        return FALSE;
    target = direct_label_block(label);
    if (!target || LLVMGetBasicBlockTerminator(target))
        return FALSE;
    builder = LLVMCreateBuilderInContext(llctx);
    LLVMPositionBuilderAtEnd(builder, target);
    LLVMBuildUnreachable(builder);
    LLVMDisposeBuilder(builder);
    return FALSE;
}

/* ------------------------------------------------------------------------- */
/*   Direct translation of parsed inline Glulx assembly                       */
/*                                                                           */
/*   Inline instructions arrive as assembly_instruction records and          */
/*   translate under the same rules as everything else:                      */
/*   native IR where semantics provably match, typed opaque i6.<opcode>      */
/*   calls otherwise, explicit control flow for branches and returns.        */
/*   Operands naming "sp" use a parse-time symbolic stack of SSA values;     */
/*   it must be empty wherever control flow diverges or joins, because a     */
/*   symbolic value has no runtime stack presence and upstream's real stack  */
/*   could otherwise carry a value along only one path.                      */
/* ------------------------------------------------------------------------- */

static LLVMValueRef direct_asm_operand(const assembly_operand *op)
{
    switch (op->type) {
    case CONSTANT_OT:
    case HALFCONSTANT_OT:
    case BYTECONSTANT_OT:
        return llvm_direct_constant(op->value, op->marker, op->symindex);
    case ZEROCONSTANT_OT:
        return LLVMConstInt(i32t, 0, FALSE);
    case LOCALVAR_OT:
        if (op->value == 0)
            return direct_sympop();
        if (op->value < 1 || op->value > direct_ru.local_count) {
            llvm_direct_reject("inline local out of range");
            return NULL;
        }
        return LLVMBuildLoad2(direct_ru.bld, i32t, direct_ru.locals[op->value],
            "asm");
    case GLOBALVAR_OT:
        return LLVMBuildLoad2(direct_ru.bld, i32t,
            direct_global_var(op->value - MAX_LOCAL_VARIABLES), "asm");
    case DEREFERENCE_OT:
        {   LLVMValueRef addr = llvm_direct_constant(op->value, op->marker,
                op->symindex);
            if (!addr) return NULL;
            return direct_helper_call(DK_DEREF, &addr, 1);
        }
    default:
        llvm_direct_reject("unsupported inline operand");
        return NULL;
    }
}

static void direct_asm_store(const assembly_operand *op, LLVMValueRef v)
{
    if (!v) return;
    switch (op->type) {
    case ZEROCONSTANT_OT:
        return;                       /* discard */
    case LOCALVAR_OT:
        if (op->value == 0) {
            direct_sympush(v);
            return;
        }
        if (op->value < 1 || op->value > direct_ru.local_count) {
            llvm_direct_reject("inline local out of range");
            return;
        }
        LLVMBuildStore(direct_ru.bld, v, direct_ru.locals[op->value]);
        return;
    case GLOBALVAR_OT:
        LLVMBuildStore(direct_ru.bld, v,
            direct_global_var(op->value - MAX_LOCAL_VARIABLES));
        return;
    case DEREFERENCE_OT:
        {   LLVMValueRef args[2];
            args[0] = llvm_direct_constant(op->value, op->marker,
                op->symindex);
            args[1] = v;
            if (!args[0]) return;
            (void)direct_helper_call(DK_DEREF_STORE, args, 2);
        }
        return;
    default:
        llvm_direct_reject("unsupported inline store operand");
        return;
    }
}

/* Opaque form: sources become arguments, a store operand receives the
   result.

   A two-store opcode (double arithmetic, @fmod...) is emitted with both
   stores redirected to sp: the instruction pushes its first store then its
   second, so popping yields them in reverse, and the popped values route to
   the written destinations. */
static void direct_asm_opaque(const assembly_instruction *ai, int flags)
{
    LLVMValueRef args[DIALECT_MAX_OPERANDS], result;
    int n_src = ai->operand_count - ((flags & OPFLAG_STORE) ? 1 : 0);
    int i;

    /* A noreturn opcode ends the block; pending symbolic pushes are on
       upstream's real stack by this point, so materialize them now. */
    if ((flags & OPFLAG_RETURNS) && !direct_symstack_spill()) {
        llvm_direct_reject("VM stack value carried across control flow");
        return;
    }
    if (flags & OPFLAG_STORE2) {
        LLVMValueRef first, second;
        n_src = ai->operand_count - 2;
        if (n_src > DIALECT_MAX_OPERANDS) {
            llvm_direct_reject("inline opcode with two stores");
            return;
        }
        for (i = 0; i < n_src; i++) {
            args[i] = direct_asm_operand(&ai->operand[i]);
            if (!args[i]) return;
        }
        if (!direct_opcode_call(ai->internal_number, FALSE, args, n_src))
            return;
        second = direct_helper_call(DK_STKPOP, NULL, 0);
        first = direct_helper_call(DK_STKPOP, NULL, 0);
        direct_asm_store(&ai->operand[n_src], first);
        direct_asm_store(&ai->operand[n_src + 1], second);
        return;
    }
    if (n_src > DIALECT_MAX_OPERANDS) {
        llvm_direct_reject("inline opcode with too many operands");
        return;
    }
    for (i = 0; i < n_src; i++) {
        args[i] = direct_asm_operand(&ai->operand[i]);
        if (!args[i]) return;
    }
    result = direct_opcode_call(ai->internal_number, FALSE, args, n_src);
    if (!result) return;
    if (flags & OPFLAG_STORE)
        direct_asm_store(&ai->operand[ai->operand_count - 1], result);
    if (flags & OPFLAG_RETURNS) {
        LLVMBuildUnreachable(direct_ru.bld);
        direct_model_close();
    }
}

static void direct_asm_binop(const assembly_instruction *ai, LLVMOpcode opc)
{
    LLVMValueRef a = direct_asm_operand(&ai->operand[0]);
    LLVMValueRef b = direct_asm_operand(&ai->operand[1]);
    if (!a || !b) return;
    direct_asm_store(&ai->operand[2], LLVMBuildBinOp(direct_ru.bld, opc, a, b,
        "asm"));
}

static void direct_asm_condbranch(const assembly_instruction *ai,
    LLVMIntPredicate pred, int with_zero)
{
    LLVMValueRef a, b, cond;
    LLVMBasicBlockRef then_bb, else_bb;
    int32 target = ai->operand[ai->operand_count - 1].value;

    a = direct_asm_operand(&ai->operand[0]);
    b = with_zero ? LLVMConstInt(i32t, 0, FALSE)
        : direct_asm_operand(&ai->operand[1]);
    if (!a || !b) return;
    if (!direct_symstack_spill()) return;
    then_bb = direct_label_block((int)target);
    if (!then_bb) return;
    cond = LLVMBuildICmp(direct_ru.bld, pred, a, b, "asm.cond");
    else_bb = LLVMAppendBasicBlockInContext(llctx, direct_ru.fn, "asm.next");
    LLVMBuildCondBr(direct_ru.bld, cond, then_bb, else_bb);
    LLVMPositionBuilderAtEnd(direct_ru.bld, else_bb);
    direct_model_branch_label((int)target);
}

/* A branch opcode with no native compare form (jfeq, jdlt, jisnan...):
   an opaque call takes the source operands and answers
   nonzero when the branch is taken; the lowerer re-materializes it as
   the original opcode branching into a 0/1 result, which the condbr
   here then tests. */
static void direct_asm_branch_opaque(const assembly_instruction *ai)
{
    LLVMValueRef args[DIALECT_MAX_OPERANDS], taken, cond;
    LLVMBasicBlockRef then_bb, else_bb;
    int n_src = ai->operand_count - 1;
    int32 target = ai->operand[n_src].value;
    int i;

    for (i = 0; i < n_src; i++) {
        args[i] = direct_asm_operand(&ai->operand[i]);
        if (!args[i]) return;
    }
    if (!direct_symstack_spill()) return;
    then_bb = direct_label_block((int)target);
    if (!then_bb) return;
    taken = direct_opcode_call(ai->internal_number, FALSE, args, n_src);
    if (!taken) return;
    cond = LLVMBuildICmp(direct_ru.bld, LLVMIntNE, taken,
        LLVMConstInt(i32t, 0, FALSE), "asm.cond");
    else_bb = LLVMAppendBasicBlockInContext(llctx, direct_ru.fn, "asm.next");
    LLVMBuildCondBr(direct_ru.bld, cond, then_bb, else_bb);
    LLVMPositionBuilderAtEnd(direct_ru.bld, else_bb);
    direct_model_branch_label((int)target);
}

/* Verbatim emission for instructions whose operands must keep their
   original addressing forms: custom @"..." opcodes (whose operand roles
   the compiler cannot know) and the sub-word copies (whose memory
   operands are accessed at narrow widths). The form of each non-branch
   operand is one of the roles in llvm_codegen.h -- 'v' a value argument,
   'g' a global passed as its pointer (the instruction touches the global's
   memory directly), 'p' an sp operand kept as a real stack access
   (escalating to real-stack mode), 'r' a declared store received as
   the call result. A branch-label final operand is handled by the
   taken-flag condbr scheme. */
static void direct_asm_verbatim(const assembly_instruction *ai)
{
    char forms[DIALECT_MAX_OPERANDS + 1];
    const char *why;
    dialect_op d;
    LLVMValueRef args[DIALECT_MAX_OPERANDS], result, cond;
    int flags = glulx_opcode_flags(ai->internal_number);
    int opct = glulx_opcode_operand_count(ai->internal_number);
    int is_branch = (flags & OPFLAG_BRANCH) != 0;
    int n_forms = ai->operand_count - (is_branch ? 1 : 0);
    int n_args = 0, store_local = FALSE, i;

    if (ai->operand_count != opct || n_forms < 0
        || n_forms > DIALECT_MAX_OPERANDS) {
        llvm_direct_reject("inline operand count mismatch");
        return;
    }
    if ((flags & OPFLAG_STORE2) || (is_branch && (flags & OPFLAG_STORE))) {
        llvm_direct_reject("unsupported verbatim opcode shape");
        return;
    }
    /* A verbatim instruction may branch by raw offsets computed against
       the emitted layout (that is what the custom jump forms are for),
       so no spill of ours may land between consecutive verbatim
       instructions: materialize pending pushes here, where upstream's
       own pushes sat. */
    if (!direct_symstack_spill()) {
        llvm_direct_reject("verbatim opcode across pending stack");
        return;
    }
    /* sp operands touch the real stack mid-instruction, which the
       symbolic model cannot carry. */
    for (i = 0; i < n_forms; i++)
        if (ai->operand[i].type == LOCALVAR_OT
            && ai->operand[i].value == 0) {
            if (!direct_stack_escalate()) {
                llvm_direct_reject("verbatim sp operand");
                return;
            }
            break;
        }
    for (i = 0; i < n_forms; i++) {
        const assembly_operand *op = &ai->operand[i];
        int is_store = (flags & OPFLAG_STORE) && i == n_forms - 1;
        if (op->type == LOCALVAR_OT && op->value == 0)
            forms[i] = 'p';
        else if (op->type == GLOBALVAR_OT) {
            forms[i] = 'g';
            args[n_args++] =
                direct_global_var(op->value - MAX_LOCAL_VARIABLES);
        }
        else if (is_store) {
            forms[i] = 'r';
            store_local = TRUE;
        }
        else {
            forms[i] = 'v';
            args[n_args] = direct_asm_operand(op);
            if (!args[n_args++]) return;
        }
    }
    forms[n_forms] = 0;
    why = llvm_dialect_verbatim(&d, ai->internal_number, glulx_opcode_code(-1),
        flags, forms);
    if (why) {
        llvm_direct_reject(why);
        return;
    }

    if (is_branch) {
        LLVMBasicBlockRef then_bb, else_bb;
        int32 target = ai->operand[n_forms].value;
        if (!direct_symstack_spill()) return;
        then_bb = direct_label_block((int)target);
        if (!then_bb) return;
        result = direct_dialect_call(&d, args, n_args);
        if (!result) return;
        cond = LLVMBuildICmp(direct_ru.bld, LLVMIntNE, result,
            LLVMConstInt(i32t, 0, FALSE), "asm.cond");
        else_bb = LLVMAppendBasicBlockInContext(llctx, direct_ru.fn,
            "asm.next");
        LLVMBuildCondBr(direct_ru.bld, cond, then_bb, else_bb);
        LLVMPositionBuilderAtEnd(direct_ru.bld, else_bb);
        direct_model_branch_label((int)target);
        return;
    }
    result = direct_dialect_call(&d, args, n_args);
    if (!result) return;
    if (store_local)
        direct_asm_store(&ai->operand[n_forms - 1], result);
    if (flags & OPFLAG_RETURNS) {
        LLVMBuildUnreachable(direct_ru.bld);
        direct_model_close();
    }
}

/* If the operand is an unmarked integer constant, put its value in *v. */
static int direct_asm_constant(const assembly_operand *op, int32 *v)
{
    if (op->marker) return FALSE;
    switch (op->type) {
    case ZEROCONSTANT_OT:
        *v = 0; return TRUE;
    case CONSTANT_OT:
    case HALFCONSTANT_OT:
    case BYTECONSTANT_OT:
        *v = op->value; return TRUE;
    }
    return FALSE;
}

extern void llvm_direct_glulx_assembly(const assembly_instruction *ai)
{
    int flags, opct;

    if (!direct_can_emit()) return;
    if (ai->internal_number == -1) {
        direct_asm_verbatim(ai);
        return;
    }
    flags = glulx_opcode_flags(ai->internal_number);
    opct = glulx_opcode_operand_count(ai->internal_number);
    if (ai->operand_count != opct) {
        llvm_direct_reject("inline operand count mismatch");
        return;
    }

    switch (ai->internal_number) {

    case nop_gc:
        return;

    case add_gc:    direct_asm_binop(ai, LLVMAdd); return;
    case sub_gc:    direct_asm_binop(ai, LLVMSub); return;
    case mul_gc:    direct_asm_binop(ai, LLVMMul); return;
    case bitand_gc: direct_asm_binop(ai, LLVMAnd); return;
    case bitor_gc:  direct_asm_binop(ai, LLVMOr);  return;
    case bitxor_gc: direct_asm_binop(ai, LLVMXor); return;

    /* Division: only visibly safe constant divisors are native (zero
       faults; INT_MIN / -1 overflows; both are LLVM UB). */
    case div_gc:
    case mod_gc:
        {   int32 dv;
            if (direct_asm_constant(&ai->operand[1], &dv)
                && dv != 0 && dv != -1)
                direct_asm_binop(ai, ai->internal_number == div_gc
                    ? LLVMSDiv : LLVMSRem);
            else
                direct_asm_opaque(ai, flags);
        }
        return;

    /* Shifts: Glulx defines counts >= 32; LLVM gives poison. Constant
       counts fold to their defined results, variables stay opaque. */
    case shiftl_gc:
    case sshiftr_gc:
    case ushiftr_gc:
        {   int32 cnt;
            if (!direct_asm_constant(&ai->operand[1], &cnt)) {
                direct_asm_opaque(ai, flags);
                return;
            }
            if ((uint32_t)cnt < 32) {
                direct_asm_binop(ai,
                    ai->internal_number == shiftl_gc ? LLVMShl
                    : ai->internal_number == sshiftr_gc ? LLVMAShr
                    : LLVMLShr);
                return;
            }
            {   LLVMValueRef a = direct_asm_operand(&ai->operand[0]);
                LLVMValueRef r;
                if (!a) return;
                if (ai->internal_number == sshiftr_gc)
                    r = LLVMBuildAShr(direct_ru.bld, a,
                        LLVMConstInt(i32t, 31, FALSE), "asm");
                else
                    r = LLVMConstInt(i32t, 0, FALSE);
                direct_asm_store(&ai->operand[2], r);
            }
        }
        return;

    case neg_gc:
        {   LLVMValueRef a = direct_asm_operand(&ai->operand[0]);
            if (!a) return;
            direct_asm_store(&ai->operand[1],
                LLVMBuildNeg(direct_ru.bld, a, "asm"));
        }
        return;
    case bitnot_gc:
        {   LLVMValueRef a = direct_asm_operand(&ai->operand[0]);
            if (!a) return;
            direct_asm_store(&ai->operand[1],
                LLVMBuildNot(direct_ru.bld, a, "asm"));
        }
        return;
    case copy_gc:
        {   LLVMValueRef a = direct_asm_operand(&ai->operand[0]);
            if (!a) return;
            direct_asm_store(&ai->operand[1], a);
        }
        return;
    case copys_gc:
    case copyb_gc:
        /* Sub-word copies access memory operands at narrow widths, so
           their operands must keep their original forms. */
        direct_asm_verbatim(ai);
        return;
    case sexs_gc:
    case sexb_gc:
        {   LLVMTypeRef small = (ai->internal_number == sexs_gc)
                ? LLVMInt16TypeInContext(llctx)
                : LLVMInt8TypeInContext(llctx);
            LLVMValueRef a = direct_asm_operand(&ai->operand[0]);
            if (!a) return;
            a = LLVMBuildTrunc(direct_ru.bld, a, small, "asm");
            a = LLVMBuildSExt(direct_ru.bld, a, i32t, "asm");
            direct_asm_store(&ai->operand[1], a);
        }
        return;

    case jump_gc:
        {   LLVMBasicBlockRef target;
            if (!direct_symstack_spill()) return;
            target = direct_label_block((int)ai->operand[0].value);
            if (!target) return;
            LLVMBuildBr(direct_ru.bld, target);
            direct_model_branch_label((int)ai->operand[0].value);
            direct_model_close();
        }
        return;
    case jz_gc:   direct_asm_condbranch(ai, LLVMIntEQ,  TRUE);  return;
    case jnz_gc:  direct_asm_condbranch(ai, LLVMIntNE,  TRUE);  return;
    case jeq_gc:  direct_asm_condbranch(ai, LLVMIntEQ,  FALSE); return;
    case jne_gc:  direct_asm_condbranch(ai, LLVMIntNE,  FALSE); return;
    case jlt_gc:  direct_asm_condbranch(ai, LLVMIntSLT, FALSE); return;
    case jle_gc:  direct_asm_condbranch(ai, LLVMIntSLE, FALSE); return;
    case jgt_gc:  direct_asm_condbranch(ai, LLVMIntSGT, FALSE); return;
    case jge_gc:  direct_asm_condbranch(ai, LLVMIntSGE, FALSE); return;
    case jltu_gc: direct_asm_condbranch(ai, LLVMIntULT, FALSE); return;
    case jleu_gc: direct_asm_condbranch(ai, LLVMIntULE, FALSE); return;
    case jgtu_gc: direct_asm_condbranch(ai, LLVMIntUGT, FALSE); return;
    case jgeu_gc: direct_asm_condbranch(ai, LLVMIntUGE, FALSE); return;

    case return_gc:
        {   LLVMValueRef a = direct_asm_operand(&ai->operand[0]);
            if (!a) return;
            /* Anything on the VM stack dies with the call frame. */
            direct_ru.symstack_depth = 0;
            direct_ru.spilled = 0;
            LLVMBuildRet(direct_ru.bld, a);
            direct_model_close();
        }
        return;

    case call_gc:
    case glk_gc:
    case tailcall_gc:
        {   /* (addr, count[, store]): count operands are popped from
               the stack at runtime; peel them off the symbolic stack
               and pass them explicitly. In real-stack mode the
               arguments already sit on the real stack (sp pushes were
               real), so any count -- constant or computed -- emits
               verbatim and the opcode consumes them at runtime. */
            LLVMValueRef *args, result;
            const assembly_operand *cntop = &ai->operand[1];
            int32 cnt;
            int i, bad = FALSE;
            if (direct_ru.stack_entry) {
                direct_asm_opaque(ai, flags);
                return;
            }
            if (!direct_asm_constant(cntop, &cnt)
                || cnt < 0 || cnt > direct_ru.symstack_depth) {
                /* A computed count, or one consuming values this routine
                   never pushed: run against the real stack. */
                if (!direct_stack_escalate()) {
                    llvm_direct_reject("untrackable computed call");
                    return;
                }
                direct_asm_opaque(ai, flags);
                return;
            }
            args = malloc((size_t)(2 + cnt) * sizeof(*args));
            if (!args)
                fatalerror("Out of memory building direct call arguments");
            /* Both sources decode before the arguments pop, so evaluate
               them first (the address itself may be an sp read), then
               peel the arguments in runtime pop order (the first
               argument was pushed last). */
            args[0] = direct_asm_operand(&ai->operand[0]);
            args[1] = direct_asm_operand(&ai->operand[1]);
            bad = !args[0] || !args[1];
            for (i = 0; i < cnt && !bad; i++) {
                args[2 + i] = direct_sympop();
                if (!args[2 + i]) bad = TRUE;
            }
            if (bad) {
                free(args);
                return;
            }
            result = direct_opcode_call(ai->internal_number, cnt != 0, args,
                2 + cnt);
            free(args);
            if (!result) return;
            if (flags & OPFLAG_STORE)
                direct_asm_store(&ai->operand[ai->operand_count - 1],
                    result);
            if (flags & OPFLAG_RETURNS) {
                LLVMBuildUnreachable(direct_ru.bld);
                direct_model_close();
            }
        }
        return;

    case stkcount_gc:
    case stkpeek_gc:
    case stkswap_gc:
    case stkroll_gc:
    case stkcopy_gc:
        /* Meaningful only against the real stack: spill and switch the
           routine to real-stack mode, where the current state is
           exactly upstream's, and emit verbatim. */
        if (!direct_stack_escalate()) {
            llvm_direct_reject("explicit stack-manipulation opcode");
            return;
        }
        direct_asm_opaque(ai, flags);
        return;

    case catch_gc:
        /* catch stores a token and branches; the throw path resumes at
           the fallthrough with the VM rewriting the token slot to the
           thrown value. Two paired opaque calls carry that shape: the
           lowerer emits one real catch instruction whose store operand
           is the token's slot (so a throw rewrites exactly the value
           the IR reads), and the flag answers 1 on the branch path
           and 0 on the throw-resume path. */
        {   LLVMValueRef tok, flag, cond;
            LLVMBasicBlockRef then_bb, else_bb;
            int32 target = ai->operand[1].value;
            if (!direct_symstack_spill()) return;
            then_bb = direct_label_block((int)target);
            if (!then_bb) return;
            direct_ru.has_catch = TRUE;
            tok = direct_helper_call(DK_CATCHTOK, NULL, 0);
            if (!tok) return;
            flag = direct_helper_call(DK_CATCHFLAG, &tok, 1);
            if (!flag) return;
            direct_asm_store(&ai->operand[0], tok);
            if (!direct_symstack_spill()) return;
            cond = LLVMBuildICmp(direct_ru.bld, LLVMIntNE, flag,
                LLVMConstInt(i32t, 0, FALSE), "asm.cond");
            else_bb = LLVMAppendBasicBlockInContext(llctx, direct_ru.fn,
                "asm.next");
            LLVMBuildCondBr(direct_ru.bld, cond, then_bb, else_bb);
            LLVMPositionBuilderAtEnd(direct_ru.bld, else_bb);
            direct_model_branch_label((int)target);
        }
        return;

    case throw_gc:
        /* Never returns here (control resumes at the matching catch);
           the opaque path's Rf handling ends the block. */
        direct_asm_opaque(ai, flags);
        return;

    default:
        if (flags & OPFLAG_BRANCH) {
            direct_asm_branch_opaque(ai);
            return;
        }
        direct_asm_opaque(ai, flags);
        return;
    }
}

/* Statement-level control flow (conditions, switch selectors) must not
   straddle pending symbolic stack values; see the empty-stack rule. */
extern void llvm_direct_note_control_flow(void)
{
    if (direct_ru.state != DIRECT_BUILDING)
        return;
    (void)direct_symstack_spill();
}

/* Inline assembly macros: @pull and @push move values between the
   symbolic stack and an operand; @dload/@dstore expand to word pairs. */
extern void llvm_direct_glulx_macro(const assembly_instruction *ai,
    int macro_code)
{
    if (!direct_can_emit()) return;
    switch (macro_code) {
    case pull_gm:
        {   LLVMValueRef v = direct_sympop();
            if (v) direct_asm_store(&ai->operand[0], v);
        }
        return;
    case push_gm:
        {   LLVMValueRef v = direct_asm_operand(&ai->operand[0]);
            if (v) direct_sympush(v);
        }
        return;
    case dload_gm:
    case dstore_gm:
        {   const assembly_operand *base = &ai->operand[0];
            LLVMValueRef args[3];
            int i, stack_base = base->type == LOCALVAR_OT && base->value == 0;
            int is_load = (macro_code == dload_gm);
            /* Expand in instruction order. The first word can overwrite
               the base or the second source. Only an sp base is popped
               once and shared by both instructions. */
            for (i = 0; i < 2; i++) {
                if (!i || !stack_base) {
                    args[0] = direct_asm_operand(base);
                    if (!args[0]) return;
                }
                args[1] = LLVMConstInt(i32t, is_load ? 1-i : i, FALSE);
                if (is_load)
                    direct_asm_store(&ai->operand[i+1],
                        direct_opcode_call(aload_gc, FALSE, args, 2));
                else {
                    args[2] = direct_asm_operand(&ai->operand[i+1]);
                    if (!args[2]) return;
                    (void)direct_opcode_call(astore_gc, FALSE, args, 3);
                }
            }
        }
        return;
    default:
        llvm_direct_reject("unsupported assembly macro");
        return;
    }
}

/* A raw code-byte array (@ -> ...): carried as an opaque full-barrier
   anchor the lowerer re-emits verbatim in place. The bytes can do
   anything -- address the stack, branch by fixed offsets over their
   neighbors -- so the routine escalates to real-stack mode first
   (pending symbolic values spill where upstream's pushes sat) and the
   unmarked declaration keeps every load, store and call on its own
   side of the blob. Frame-offset assumptions inside the bytes remain
   out of contract, as with catch tokens: lowering reassigns slots. */
extern void llvm_direct_code_bytes(int32 index)
{
    dialect_op d;
    if (!direct_can_emit()) return;
    if (!direct_stack_escalate()) {
        llvm_direct_reject("code bytes across pending stack");
        return;
    }
    llvm_dialect_helper(&d, DK_CODEBYTES, index);
    (void)direct_dialect_call(&d, NULL, 0);
}

/* Dump the routine's IR, if that is asked for. LLVM goes through the whole
   module each time, which takes long for a large program. The name is the function's own: routines are optimized in another order than
   they were parsed in, when none of them is the current one. */
static void dump_fn(LLVMValueRef fn, const char *phase)
{
    char *ir;
    size_t len;
    const char *name = LLVMGetValueName2(fn, &len);
    if (!llvm_dump_enabled())
        return;
    if (!dump_file)
        dump_file = fopen("inform6-llvm-dump.ll", "w");
    if (!dump_file)
        return;
    ir = LLVMPrintValueToString(fn);
    if (strncmp(name, "i6fn.", 5) == 0) name += 5;
    fprintf(dump_file, "; ===== %s (%s)\n%s\n", name, phase, ir);
    LLVMDisposeMessage(ir);
}

static int count_fn_instructions(LLVMValueRef fn)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    int count = 0;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in))
            count++;
    return count;
}

/* One record for each routine, in a fixed form which the tests read. */
static void report_backend(const char *backend, const char *stage,
    int insts_in, int insts_out)
{
    if (!llvm_diagnostics_enabled())
        return;
    printf("LLVM-BACKEND\tname=%s\tbackend=%s\tstage=%s"
           "\tinput=%d\temitted=%d\treason=-\n",
        llvm_current_routine_name(), backend, stage, insts_in, insts_out);
}

/* Report that the current routine cannot be compiled. There is no other
   Glulx code generator to hand it to, so this is a compile error. */
static void direct_failed(const char *stage, const char *detail)
{
    const char *p = detail ? detail : "unknown";
    no_routines_rejected++;
    if (llvm_diagnostics_enabled()) {
        printf("LLVM-BACKEND\tname=%s\tbackend=rejected\tstage=%s"
               "\tinput=-1\temitted=-1\treason=",
            llvm_current_routine_name(), stage);
        for (; *p; p++)
            putchar((*p == '\t' || *p == '\n' || *p == '\r') ? ' ' : *p);
        putchar('\n');
    }
    error_fmt("Routine \"%s\" cannot be compiled for Glulx (%s: %s)",
        llvm_current_routine_name(), stage, detail ? detail : "unknown");
    direct_dispose_ir();
    direct_ru.state = DIRECT_INACTIVE;
    direct_ru.reason = NULL;
}

#ifdef LOWERER_TEST
/* For tests/lowerer.py only, and not part of a normal build. The routines
   defined in the IR file which $LOWERER_TEST_IR names replace those of the same
   name in the program, and go to the lowerer as they are, but legalized first if
   the name starts with "Legalized", and checked like what the builder makes if
   it starts with "Built". Any global in the file whose name could be an Inform
   one means the program's variable of that name. */
static LLVMModuleRef test_module;

static LLVMValueRef test_routine(const char *routine_name)
{
    const char *path = getenv("LOWERER_TEST_IR");
    LLVMValueRef fn, var;
    if (!path) return NULL;
    if (!test_module) {
        LLVMMemoryBufferRef text;
        char *message = NULL;
        if (LLVMCreateMemoryBufferWithContentsOfFile(path, &text, &message)
            || LLVMParseIRInContext(llctx, text, &test_module, &message))
            fatalerror(message);
        for (var = LLVMGetFirstGlobal(test_module); var;
             var = LLVMGetNextGlobal(var)) {
            size_t len;
            char name[64];
            const char *as;
            int symbol;
            snprintf(name, sizeof(name), "%s", LLVMGetValueName2(var, &len));
            if (strchr(name, '.')) continue;
            symbol = get_symbol_index(name);
            if (symbol < 0 || symbols[symbol].type != GLOBAL_VARIABLE_T)
                fatalerror("Test IR uses an unknown global variable");
            /* Named as the same variable is in the module of the program. */
            as = LLVMGetValueName2(llvm_dialect_variable_for(llmod, DV_GLOBAL,
                (int)symbols[symbol].value - MAX_LOCAL_VARIABLES), &len);
            LLVMSetValueName2(var, as, len);
        }
    }
    fn = LLVMGetNamedFunction(test_module, routine_name);
    if (!fn || LLVMIsDeclaration(fn)) return NULL;
    printf("LOWERER-TEST %s\n", routine_name);
    return fn;
}
#endif

/* Run LLVM's function passes over a retained routine. A failure is noted, to be
   reported when the routine is lowered. */
static int optimize_routine(int handle)
{
    routine_unit *ru = &retained_units[handle];
    LLVMPassBuilderOptionsRef opts;
    LLVMErrorRef err;

    if (LLVMVerifyFunction(ru->fn, LLVMReturnStatusAction)) {
        ru->failed_stage = "direct-verify";
        ru->reason = "verification failed";
        return FALSE;
    }
    dump_fn(ru->fn, "direct-pre-opt");
    ru->insts_in = count_fn_instructions(ru->fn);
    opts = LLVMCreatePassBuilderOptions();
    err = LLVMRunPassesOnFunction(ru->fn, LLVM_PASS_PIPELINE, NULL, opts);
    LLVMDisposePassBuilderOptions(opts);
    if (err) {
        ru->failed_stage = "direct-optimize";
        ru->reason = "optimization pass failure";
        LLVMConsumeError(err);
        return FALSE;
    }
    return TRUE;
}

/* Find the first step from origin to all users along single-predecessor
   paths. This rules out joins and loop headers: a snapshot must never be
   executed more often than the original load. */
static LLVMBasicBlockRef snapshot_successor(LLVMValueRef load, unsigned limit)
{
    LLVMBasicBlockRef origin = LLVMGetInstructionParent(load), dest = NULL;
    LLVMUseRef u;
    for (u = LLVMGetFirstUse(load); u; u = LLVMGetNextUse(u)) {
        LLVMValueRef user = LLVMGetUser(u);
        LLVMBasicBlockRef bb = LLVMGetInstructionParent(user), child = NULL;
        if (LLVMIsAPHINode(user)) return NULL;
        while (bb != origin) {
            LLVMUseRef pred = LLVMGetFirstUse(LLVMBasicBlockAsValue(bb));
            if (!limit-- || !pred || LLVMGetNextUse(pred)
                || !LLVMIsABranchInst(LLVMGetUser(pred))) return NULL;
            child = bb;
            bb = LLVMGetInstructionParent(LLVMGetUser(pred));
        }
        if (!child || (dest && dest != child)) return NULL;
        dest = child;
    }
    return dest;
}

/* Delay saving a global until the branch which needs it. Stop before
   anything that might change the value, including calls. */
static void sink_snapshots(LLVMValueRef fn)
{
    LLVMBuilderRef b = LLVMCreateBuilderInContext(llctx);
    LLVMBasicBlockRef bb;
    unsigned limit = LLVMCountBasicBlocks(fn);
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        LLVMValueRef in, prev, term = LLVMGetBasicBlockTerminator(bb);
        if (!LLVMIsABranchInst(term) || !LLVMIsConditional(term)) continue;
        for (in = LLVMGetPreviousInstruction(term); in; in = prev) {
            LLVMBasicBlockRef dest;
            LLVMValueRef first;
            prev = LLVMGetPreviousInstruction(in);
            if (LLVMIsAStoreInst(in) || LLVMIsACallInst(in)) break;
            if (!LLVMIsALoadInst(in) || LLVMGetVolatile(in)
                || LLVMGetOrdering(in) != LLVMAtomicOrderingNotAtomic
                || llvm_dialect_variable(LLVMGetOperand(in, 0), NULL) != DV_GLOBAL)
                continue;
            dest = snapshot_successor(in, limit);
            if (!dest || dest == bb) continue;
            first = LLVMGetFirstInstruction(dest);
            while (LLVMIsAPHINode(first)) first = LLVMGetNextInstruction(first);
            LLVMInstructionRemoveFromParent(in);
            LLVMPositionBuilderBefore(b, first);
            LLVMInsertIntoBuilder(b, in);
        }
    }
    LLVMDisposeBuilder(b);
}

/* A common C0 entry sequence pops the count and some arguments, then
   subtracts the number of arguments taken. Put a sole arithmetic use
   immediately after its pop so the instruction itself can consume sp.
   Cross only other pops, keeping their order and the same stack depth. */
static void fold_pop_arithmetic(LLVMValueRef fn)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef pop, next, in, prev;
    LLVMBuilderRef b = NULL;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (pop = LLVMGetFirstInstruction(bb); pop; pop = next) {
            LLVMUseRef use;
            dialect_op d;
            next = LLVMGetNextInstruction(pop);
            if (!LLVMIsACallInst(pop) || llvm_dialect_describe(pop, &d) != DK_STKPOP)
                continue;
            use = LLVMGetFirstUse(pop);
            if (!use || LLVMGetNextUse(use)) continue;
            in = LLVMGetUser(use);
            if (in == next || LLVMGetInstructionParent(in) != bb) continue;
            switch (LLVMGetInstructionOpcode(in)) {
            case LLVMAdd: case LLVMSub: case LLVMMul:
            case LLVMAnd: case LLVMOr: case LLVMXor:
                break;
            default:
                continue;
            }
            if (!LLVMIsAConstantInt(LLVMGetOperand(in, 1))
                && !LLVMIsAConstantInt(LLVMGetOperand(in, 0)))
                continue;
            prev = LLVMGetPreviousInstruction(in);
            while (prev != pop && llvm_dialect_describe(prev, &d) == DK_STKPOP)
                prev = LLVMGetPreviousInstruction(prev);
            if (prev != pop) continue;
            if (!b) b = LLVMCreateBuilderInContext(llctx);
            LLVMInstructionRemoveFromParent(in);
            LLVMPositionBuilderBefore(b, next);
            LLVMInsertIntoBuilder(b, in);
        }
    if (b) LLVMDisposeBuilder(b);
}

/* For byte addressing the VM adds the two operands without scaling.
   Look for a private index addition which we can replace outright. */
static LLVMValueRef byte_index_sum(LLVMValueRef in)
{
    LLVMValueRef sum;
    dialect_op d;
    if (!LLVMIsACallInst(in) || llvm_dialect_check(in, &d)
        || d.kind != DK_OPCODE || (d.opnum != aloadb_gc && d.opnum != astoreb_gc))
        return NULL;
    sum = LLVMGetOperand(in, 1);
    if (!LLVMIsAInstruction(sum) || LLVMGetInstructionOpcode(sum) != LLVMAdd
        || LLVMGetInstructionParent(sum) != LLVMGetInstructionParent(in)
        || LLVMGetNextUse(LLVMGetFirstUse(sum))) return NULL;
    return sum;
}

/* base->(row+x), base->(row+y) can share base+row. Stay within one
   block so every new add replaces at least two, and keep all accesses
   in their original order, including stores which might alias a load. */
static void share_byte_addresses(LLVMValueRef fn)
{
    LLVMBuilderRef b = LLVMCreateBuilderInContext(llctx);
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        LLVMValueRef first = NULL, base = NULL, row = NULL, shared = NULL;
        for (in = LLVMGetFirstInstruction(bb); in; in = LLVMGetNextInstruction(in)) {
            LLVMValueRef sum = byte_index_sum(in);
            int i;
            if (!sum) continue;
            if (base != LLVMGetOperand(in, 0)) {
                base = LLVMGetOperand(in, 0);
                first = in;
                shared = NULL;
                continue;
            }
            if (!shared) {
                LLVMValueRef prev = LLVMGetOperand(first, 1);
                for (i = 0; i < 2; i++) {
                    row = LLVMGetOperand(prev, i);
                    if (LLVMGetOperand(sum, 0) != row && LLVMGetOperand(sum, 1) != row)
                        continue;
                    LLVMPositionBuilderBefore(b, first);
                    shared = LLVMBuildAdd(b, base, row, "byte.base");
                    LLVMSetOperand(first, 0, shared);
                    LLVMSetOperand(first, 1, LLVMGetOperand(prev, 1-i));
                    LLVMInstructionEraseFromParent(prev);
                    break;
                }
            }
            i = LLVMGetOperand(sum, 0) == row ? 0 : 1;
            if (!shared || LLVMGetOperand(sum, i) != row) {
                first = in;
                shared = NULL;
                continue;
            }
            LLVMSetOperand(in, 0, shared);
            LLVMSetOperand(in, 1, LLVMGetOperand(sum, 1-i));
            LLVMInstructionEraseFromParent(sum);
        }
    }
    LLVMDisposeBuilder(b);
}

/* Bring the optimized function into shapes the lowerer accepts. Returns NULL,
   or the stage which failed. */
static const char *legalize_routine(LLVMValueRef fn, const char **why)
{
    /* This goes first. The others may use a value more than once, or compute
       with a constant, which is not right for an undefined one. */
    *why = llvm_settle_undefined(fn);
    if (*why) return "direct-undefined";
    unmerge_pointer_selects(fn);
    expand_intrinsics(fn);
    split_pair_tests(fn);
    sink_comparisons(fn);
    sink_snapshots(fn);
    fold_pop_arithmetic(fn);
    share_byte_addresses(fn);
    if (!widen_narrow_integers(fn)) {
        *why = "unsupported integer width";
        return "direct-legalize";
    }
    if (LLVMVerifyFunction(fn, LLVMReturnStatusAction)) {
        *why = "post-optimization verification failed";
        return "direct-post-verify";
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/*   Target cost                                                             */
/*                                                                           */
/*   With diagnostics on, each routine is reported as it comes to be in the  */
/*   story file (stage=post), and as it would be if nothing had optimized it */
/*   (stage=pre). For the latter there is a copy of the program from before  */
/*   optimization, in which only the locals have been promoted, as the       */
/*   lowerer needs that. Both go through the same legalization, lowerer and  */
/*   encoder, for the same place in the story file.                          */
/*                                                                           */
/*   These are static counts. What they say about speed is only as good as   */
/*   a guess at how often each instruction runs.                             */
/* ------------------------------------------------------------------------- */

static llvm_target_cost expected_cost;
static int cost_is_expected;

/* Instructions and pieces of raw code which the lowerer made. */
static int count_events(const llvm_lowered_routine *product)
{
    int i, count = 0;
    for (i = 0; i < product->event_count; i++)
        if (product->events[i].kind != LLVM_LOWER_EVENT_LABEL) count++;
    return count;
}

static void report_cost(const char *stage, int ir, int legalized,
    const llvm_lowered_routine *product, const llvm_target_cost *cost)
{
    int i;
    printf("LLVM-COST\tname=%s\tstage=%s\tir=%d\tlegalized=%d\tevents=%d"
           "\topcodes=%d\theader=%d\tcode=%d\traw=%d\traw-regions=%d"
           "\tslots=%d\twide-locals=%d\tbranch-return=%d\tbranch-byte=%d"
           "\tbranch-short=%d\tbranch-long=%d\tjumps-deleted=%d\n",
        llvm_current_routine_name(), stage, ir, legalized,
        count_events(product), cost->opcodes, cost->header_bytes,
        cost->code_bytes, cost->raw_bytes, cost->raw_regions, cost->slots,
        cost->wide_locals, cost->branches_return, cost->branches_byte,
        cost->branches_short, cost->branches_long, cost->jumps_deleted);
    printf("LLVM-OPCODES\tname=%s\tstage=%s", llvm_current_routine_name(),
        stage);
    for (i = 0; i < glulx_opcode_count(); i++)
        if (cost->of_opcode[i])
            printf("\t%s=%d", glulx_opcode_name(i), cost->of_opcode[i]);
    if (cost->of_opcode[LLVM_COST_OPCODES])
        printf("\tcustom=%d", cost->of_opcode[LLVM_COST_OPCODES]);
    printf("\n");
}

/* Report on the current routine as it was before optimization. If that cannot be
   lowered there is nothing wrong with the program, only nothing to compare. */
static void report_baseline_cost(LLVMValueRef optimized)
{
    llvm_lowered_routine product;
    llvm_target_cost cost;
    LLVMPassBuilderOptionsRef opts;
    LLVMErrorRef err;
    LLVMValueRef fn;
    const char *why = NULL;
    size_t len;
    int ir;

    fn = LLVMGetNamedFunction(baseline_module,
        LLVMGetValueName2(optimized, &len));
    if (!fn) return;
    opts = LLVMCreatePassBuilderOptions();
    err = LLVMRunPassesOnFunction(fn, "mem2reg", NULL, opts);
    LLVMDisposePassBuilderOptions(opts);
    if (err) {
        LLVMConsumeError(err);
        why = "optimization pass failure";
    }
    ir = count_fn_instructions(fn);
    if (!why) (void)legalize_routine(fn, &why);
    if (!why) {
        dump_fn(fn, "direct-baseline");
        why = llvm_lower_routine(fn, &product);
    }
    if (!why) {
        if (llvm_measure_lowered_routine(&product, &cost))
            report_cost("pre", ir, count_fn_instructions(fn), &product, &cost);
        else
            why = "lowered routine is not valid";
        llvm_dispose_lowered(&product);
    }
    if (why)
        printf("LLVM-COST\tname=%s\tstage=pre\tfailed=%s\n",
            llvm_current_routine_name(), why);
}

/* Called by asm.c with what the routine just encoded really came to. */
extern void llvm_note_encoded_cost(const llvm_target_cost *cost)
{
    if (cost_is_expected
        && memcmp(cost, &expected_cost, sizeof(expected_cost)) != 0)
        compiler_error("Routine was encoded otherwise than it was measured");
    cost_is_expected = FALSE;
}

/* Fold comparisons of the inlined return phi, then let SimplifyCFG combine
   adjacent range checks with the same destination. Only try this more
   aggressive simplification on the candidate. A larger frame can be paid
   at every depth of recursion, so compare actual slot assignments. */
static int try_predicate(LLVMValueRef fn, llvm_lowered_routine *product, int *ir)
{
    const char *why;
    int count;
    llvm_lowered_routine candidate;
    LLVMPassBuilderOptionsRef opts = LLVMCreatePassBuilderOptions();
    LLVMErrorRef err = LLVMRunPassesOnFunction(fn,
        "instcombine<no-verify-fixpoint>," SIMPLIFYCFG ",jump-threading,"
        "simplifycfg,instcombine<no-verify-fixpoint>," SIMPLIFYCFG, NULL, opts);
    LLVMDisposePassBuilderOptions(opts);
    if (err) {
        LLVMConsumeError(err);
        return FALSE;
    }
    count = count_fn_instructions(fn);
    if (legalize_routine(fn, &why) || llvm_lower_routine(fn, &candidate))
        return FALSE;
    if (candidate.required_local_count > product->required_local_count) {
        llvm_dispose_lowered(&candidate);
        return FALSE;
    }
    llvm_dispose_lowered(product);
    *product = candidate;
    *ir = count;
    return TRUE;
}

/* Legalize the optimized function and lower it into the encoder. Returns FALSE
   on any failure, having reported the error. */
static int process_direct_routine(void)
{
    const char *stage = direct_ru.failed_stage, *why = direct_ru.reason;
    int insts_out = 0, ir = count_fn_instructions(direct_ru.fn);
    LLVMValueRef fn = direct_ru.fn, given = NULL;
    llvm_lowered_routine product;

#ifdef LOWERER_TEST
    given = test_routine(llvm_current_routine_name());
    if (given) {
        fn = given;
        if (LLVMVerifyFunction(fn, LLVMReturnStatusAction)) {
            stage = "direct-verify";
            why = "verification failed";
        }
        /* The name says what else is to be done with it. */
        else if (strncmp(llvm_current_routine_name(), "Built", 5) == 0) {
            why = llvm_check_built(fn);
            if (why) stage = "direct-built";
        }
        else if (strncmp(llvm_current_routine_name(), "Legalized", 9) == 0)
            stage = legalize_routine(fn, &why);
    }
#endif
    if (!given && direct_ru.original) {
        fn = direct_ru.original;
        ir = count_fn_instructions(fn);
    }
    if (!stage && !given)
        stage = legalize_routine(fn, &why);
    if (!stage) {
        why = llvm_lower_routine(fn, &product);
        if (why) dump_fn(fn, "direct-lower-failed");
        if (!why) {
            if (!given && direct_ru.original
                && try_predicate(direct_ru.fn, &product, &ir))
                fn = direct_ru.fn;
            dump_fn(fn, "direct-post-opt");
            insts_out = count_events(&product);
            if (llvm_diagnostics_enabled()) {
                if (baseline_module) report_baseline_cost(direct_ru.fn);
                cost_is_expected =
                    llvm_measure_lowered_routine(&product, &expected_cost);
                if (cost_is_expected)
                    report_cost("post", ir, count_fn_instructions(fn),
                        &product, &expected_cost);
            }
            if (!llvm_commit_lowered_routine(&product))
                why = "lowered routine commit failed";
            llvm_dispose_lowered(&product);
        }
        if (why) stage = "direct-lower";
    }
    if (stage) {
        direct_failed(stage, why);
        return FALSE;
    }
    report_backend("direct", "lower", direct_ru.insts_in, insts_out);
    no_routines_direct++;
    if (llvm_diagnostics_enabled())
        printf("LLVM: direct routine %s: %d instructions -> %d\n",
            llvm_current_routine_name(), direct_ru.insts_in, insts_out);
    direct_dispose_ir();
    direct_ru.state = DIRECT_INACTIVE;
    direct_ru.reason = NULL;
    return TRUE;
}

/* --- Deferred lowering ------------------------------------------------- */
/* A finished routine is not lowered at parse time. Its function stays in the
   shared module, tracked in a retained array keyed by handle, and the build
   state resets so the next routine builds cleanly. At the end of the pass
   asm.c first has all of them optimized, and then lowers each in turn. A
   routine without usable IR retains nothing (-1). */

extern int llvm_retain_direct_routine(void)
{
    if (direct_ru.state != DIRECT_READY) {
        /* Report a rejection now, while the source position is still at
           the routine. An INACTIVE routine was abandoned because of
           source errors, which have already been reported. */
        if (direct_ru.state == DIRECT_REJECTED)
            direct_failed("direct-build", direct_ru.reason);
        else if (direct_ru.state == DIRECT_BUILDING)
            direct_failed("direct-finish", "builder was not finalized");
        return -1;
    }
    if (retained_unit_count >= retained_unit_cap) {
        int nc = retained_unit_cap ? retained_unit_cap * 2 : 128;
        routine_unit *n = realloc(retained_units, (size_t)nc * sizeof *n);
        if (!n)
            fatalerror("Out of memory retaining direct routines");
        retained_units = n;
        retained_unit_cap = nc;
    }
    /* The per-build scratch (allocas/blocks) is dead once the function is
       finalized; only the function is needed to lower it later. */
    free(direct_ru.locals); direct_ru.locals = NULL; direct_ru.local_count = 0;
    free(direct_ru.labels); direct_ru.labels = NULL; direct_ru.label_count = 0;
    free(direct_ru.entered); direct_ru.entered = NULL;
    direct_ru.entered_count = direct_ru.entered_cap = 0;
    free(direct_ru.symstack); direct_ru.symstack = NULL;
    direct_ru.symstack_cap = 0;
    retained_units[retained_unit_count] = direct_ru;  /* move ownership */
    memset(&direct_ru, 0, sizeof direct_ru);
    direct_ru.state = DIRECT_INACTIVE;
    return retained_unit_count++;
}

/* Optimize every retained routine. symbol_map has the handle of the routine
   which each symbol names, or -1. */
extern void llvm_optimize_retained_routines(const int *symbol_map)
{
    llvm_routine *list = my_calloc(sizeof(llvm_routine),
        retained_unit_count + 1, "routines to optimize");
    int i;
    for (i = 0; i < retained_unit_count; i++) {
        /* Nothing reads a routine, to optimize it or another, before the IR
           is known to be what the dialect says, and defined. */
        const char *why = llvm_dialect_check_function(retained_units[i].fn);
        if (why)
            retained_units[i].failed_stage = "direct-dialect";
        else {
            why = llvm_check_built(retained_units[i].fn);
            if (why) retained_units[i].failed_stage = "direct-built";
        }
        if (why) {
            retained_units[i].reason = why;
            continue;
        }
        list[i].fn = retained_units[i].fn;
        list[i].stack_arguments = retained_units[i].stack_entry;
        list[i].keeps_locals = retained_units[i].has_catch;
    }
    if (retained_unit_count && llvm_diagnostics_enabled())
        baseline_module = LLVMCloneModule(llmod);
    if (retained_unit_count)
        before_predicates = llvm_optimize_calls(llmod, list, retained_unit_count, symbol_map,
            optimize_routine);
    for (i = 0; i < retained_unit_count; i++)
        retained_units[i].original = list[i].original;
    my_free(&list, "routines to optimize");
}

/* TRUE when the routine has been encoded; FALSE when there is no code for
   it, in which case an error has been reported. */
extern int llvm_lower_retained_routine(int handle)
{
    if (handle < 0 || handle >= retained_unit_count)
        return FALSE;
    /* Legalize and lower the retained function. Success or failure, that
       deletes it from the shared module, so clear the handle. */
    direct_ru = retained_units[handle];
    {   int ok = process_direct_routine();
        memset(&direct_ru, 0, sizeof direct_ru);
        direct_ru.state = DIRECT_INACTIVE;
        retained_units[handle].fn = NULL;
        return ok;
    }
}

extern void llvm_codegen_free(void)
{
    direct_dispose_ir();
    direct_ru.state = DIRECT_INACTIVE;
    free(retained_units);
    retained_units = NULL;
    retained_unit_count = retained_unit_cap = 0;
    llvm_dialect_free();
    free(unm_nodes); unm_nodes = NULL;
    free(unm_tags); unm_tags = NULL;
    free(unm_globals); unm_globals = NULL;
    free(wide_map); wide_map = NULL;
    wide_count = wide_cap = 0;
    unm_node_cap = unm_tag_cap = unm_global_cap = 0;
    unm_node_count = unm_global_count = 0;
    if (llvm_diagnostics_enabled()
        && (no_routines_direct || no_routines_rejected))
        printf("LLVM: backends direct=%d rejected=%d\n",
            no_routines_direct, no_routines_rejected);
    no_routines_direct = 0;
    no_routines_rejected = 0;
    if (dump_file) {
        fclose(dump_file);
        dump_file = NULL;
    }
    if (dibuilder) {
        LLVMDisposeDIBuilder(dibuilder);
        dibuilder = NULL;
        difile = difntype = NULL;
    }
#ifdef LOWERER_TEST
    if (test_module) LLVMDisposeModule(test_module);
    test_module = NULL;
#endif
    if (baseline_module) LLVMDisposeModule(baseline_module);
    if (before_predicates) LLVMDisposeModule(before_predicates);
    before_predicates = NULL;
    baseline_module = NULL;
    cost_is_expected = FALSE;
    if (llctx) {
        if (llmod) {
            LLVMDisposeModule(llmod);
            llmod = NULL;
        }
        LLVMContextDispose(llctx);
        llctx = NULL;
    }
}
