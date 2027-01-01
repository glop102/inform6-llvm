/* ------------------------------------------------------------------------- */
/*   "llvm_calls" : Optimization across calls between routines               */
/*                                                                           */
/*   Part of inform6-llvm. Not part of the upstream Inform 6 compiler.       */
/*                                                                           */
/*   While a routine is parsed, any call in it could go anywhere and do      */
/*   anything. Once all are parsed, most calls turn out to name a routine    */
/*   of the program. This module finds out which, and has the routines       */
/*   optimized in such an order that the called ones come first. Then:       */
/*                                                                           */
/*     - a call to a small routine is replaced by the routine itself;        */
/*     - any other call is marked with what the routine does to memory, so   */
/*       that LLVM and the lowerer need not expect the worst of it.          */
/*                                                                           */
/*   A call remains an opaque one of the dialect all the time. Only where    */
/*   the routine is to be put in does it become a real LLVM call, for a      */
/*   moment.                                                                 */
/* ------------------------------------------------------------------------- */

#include "header.h"
#include "llvm_codegen.h"

#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Error.h>
#include <llvm-c/Transforms/PassBuilder.h>

/* The largest routine to put in place of a call to it, as counted by
   routine_size(). Calling costs the call, the return, and the making of a stack
   frame, however small the routine; the larger it is, the less that matters and
   the more the copies add to the story file. At this size a copy takes about
   as much room as the call. */
#define INLINE_SIZE 4
/* A comparison can merge several exits of a small classifier. */
#define PREDICATE_SIZE 12

typedef struct routine_s {
    LLVMValueRef fn;            /* NULL if there is no usable IR             */
    int stack_arguments;
    int keeps_locals;
    int accelerated;            /* the interpreter may do it by itself       */
    int touches;                /* FX_ flags                                 */
    int can_inline;
    int predicate_only;
    int visited, low, on_stack; /* for order_routines()                      */
    int group;                  /* those which call each other in a circle   */
    int recursive;              /* whether it is in such a circle            */
    int level;                  /* above that of all routines it calls       */
} routine;

static routine *routines;
static int n_routines;
static const int *symbol_routines;

static LLVMModuleRef module;
static unsigned inline_kind;

/* ------------------------------------------------------------------------- */
/*   Which routine is called                                                 */
/* ------------------------------------------------------------------------- */

/* The routine whose address this is, or -1. */
static int routine_of_value(LLVMValueRef v)
{
    int32 marker, value, symbol;
    if (!llvm_dialect_symbol(v, &marker, &value, &symbol)) return -1;
    if (marker == VROUTINE_MV)
        symbol = veneer_routine_symbol((int)value);
    else if (marker == SYMBOL_MV)
        symbol = value;
    else if (marker != IROUTINE_MV)
        return -1;
    if (symbol < 0 || symbol >= no_symbols
        || symbols[symbol].type != ROUTINE_T
        || (symbols[symbol].flags & (UNKNOWN_SFLAG | CHANGE_SFLAG)))
        return -1;
    return symbol_routines[symbol];
}

/* The routine which an instruction calls, or -1. *first_arg is the operand its
   arguments start at, or -1 if they are on the VM stack already. */
static int called_routine(LLVMValueRef in, int *first_arg)
{
    dialect_op d;
    *first_arg = -1;
    if (llvm_dialect_describe(in, &d) != DK_OPCODE || !d.calls
        || LLVMGetNumArgOperands(in) < 1)
        return -1;
    if (d.stack != DS_COUNTED)
        *first_arg = 1;                 /* after the routine */
    else if (d.more_on_stack)
        *first_arg = d.n_args;          /* after the routine and the count */
    return routine_of_value(LLVMGetOperand(in, 0));
}

/* Does a tail call: returns from the routine it is in. */
static int is_tail_call(LLVMValueRef in)
{
    dialect_op d;
    return llvm_dialect_describe(in, &d) == DK_OPCODE && d.opnum == tailcall_gc;
}

/* ------------------------------------------------------------------------- */
/*   The order to go in                                                      */
/* ------------------------------------------------------------------------- */

/* Find the groups of routines which call each other in a circle, and the level
   of each: 0 if it calls none, otherwise above all those it calls. This is
   Tarjan's algorithm, with a stack of its own since calls can go deep. */

typedef struct visit_s { int routine; LLVMBasicBlockRef bb; LLVMValueRef in; }
    visit;

static int *open_stack, n_open, n_visited, n_groups;

static void next_instruction(visit *v)
{
    if (v->in) v->in = LLVMGetNextInstruction(v->in);
    while (!v->in && v->bb) {
        v->bb = LLVMGetNextBasicBlock(v->bb);
        if (v->bb) v->in = LLVMGetFirstInstruction(v->bb);
    }
}

static void start_visit(visit *v, int r)
{
    routines[r].visited = routines[r].low = ++n_visited;
    routines[r].on_stack = TRUE;
    open_stack[n_open++] = r;
    v->routine = r;
    v->bb = LLVMGetFirstBasicBlock(routines[r].fn);
    v->in = LLVMGetFirstInstruction(v->bb);
    if (!v->in) next_instruction(v);
}

static void order_routines(void)
{
    visit *visits = my_calloc(sizeof(visit), n_routines + 1, "call visits");
    int start, i, depth, first_arg;

    open_stack = my_calloc(sizeof(int), n_routines + 1, "open routines");
    n_open = n_visited = n_groups = 0;
    for (start = 0; start < n_routines; start++) {
        if (!routines[start].fn || routines[start].visited) continue;
        depth = 0;
        start_visit(&visits[depth++], start);
        while (depth > 0) {
            visit *v = &visits[depth - 1];
            routine *r = &routines[v->routine];
            if (v->in) {
                int c = called_routine(v->in, &first_arg);
                next_instruction(v);
                if (c < 0 || !routines[c].fn) continue;
                if (!routines[c].visited)
                    start_visit(&visits[depth++], c);
                else if (routines[c].on_stack) {
                    if (c == v->routine) r->recursive = TRUE;
                    if (routines[c].visited < r->low)
                        r->low = routines[c].visited;
                }
                else if (routines[c].level >= r->level)
                    r->level = routines[c].level + 1;
                continue;
            }
            if (r->low == r->visited) {
                /* The group is complete: all since r on the stack. */
                int level = 0, others = open_stack[n_open - 1] != v->routine;
                for (i = n_open - 1; ; i--) {
                    routine *m = &routines[open_stack[i]];
                    if (m->level > level) level = m->level;
                    if (m == r) break;
                }
                while (n_open > i) {
                    routine *m = &routines[open_stack[--n_open]];
                    m->on_stack = FALSE;
                    m->level = level;
                    m->group = n_groups;
                    if (others) m->recursive = TRUE;
                }
                n_groups++;
            }
            depth--;
            if (depth > 0) {
                routine *caller = &routines[visits[depth - 1].routine];
                if (r->on_stack) {
                    if (r->low < caller->low) caller->low = r->low;
                    if (r->level > caller->level) caller->level = r->level;
                }
                else if (r->level >= caller->level)
                    caller->level = r->level + 1;
            }
        }
    }
    my_free(&open_stack, "open routines");
    my_free(&visits, "call visits");
}

/* ------------------------------------------------------------------------- */
/*   What a routine does                                                     */
/* ------------------------------------------------------------------------- */

/* A routine's own locals and VM stack are nobody else's business. But @throw
   counts as touching everything, like any opcode which is not known to be
   harmless: it needs all to be up to date where it goes. */
static int touches_of_instruction(LLVMValueRef in, int group)
{
    LLVMValueRef ptr = NULL;
    dialect_op d;
    int c, first_arg, touch = 0;

    if (LLVMIsALoadInst(in)) {
        ptr = LLVMGetOperand(in, 0);
        touch = FX_READ;
    }
    else if (LLVMIsAStoreInst(in)) {
        ptr = LLVMGetOperand(in, 1);
        touch = FX_WRITE;
    }
    if (ptr)
        return llvm_dialect_variable(ptr, NULL) == DV_LOCAL ? 0 : touch;
    if (!LLVMIsACallInst(in)) return 0;
    if (llvm_dialect_describe(in, &d) != DK_NONE && d.own_frame)
        return 0;
    c = called_routine(in, &first_arg);
    if (c >= 0 && routines[c].fn)
        return routines[c].group == group ? 0 : routines[c].touches;
    return llvm_call_effects(in);
}

/* About how many Glulx instructions the routine has, not counting returns. */
static int routine_size(LLVMValueRef fn)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    int size = 0;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in))
            switch (LLVMGetInstructionOpcode(in)) {
            case LLVMRet: case LLVMUnreachable: case LLVMPHI:
            case LLVMLoad: case LLVMZExt: case LLVMTrunc:
                break;
            case LLVMICmp:
                /* Costs nothing more than the branch which tests it. */
                {   LLVMUseRef use = LLVMGetFirstUse(in);
                    if (use && !LLVMGetNextUse(use)
                        && LLVMIsABranchInst(LLVMGetUser(use)))
                        break;
                }
                size += 2;
                break;
            case LLVMSelect:
                size += 2;
                break;
            case LLVMBr:
                if (LLVMIsConditional(in)) size++;
                break;
            case LLVMSwitch:
                size += (int)LLVMGetNumSuccessors(in);
                break;
            case LLVMCall:
                if (!llvm_dialect_symbol(in, NULL, NULL, NULL)) size++;
                break;
            default:
                size++;
            }
    return size;
}

/* Can the routine be put in place of a call? Not if it does something which
   concerns its own stack frame, or if it calls itself. */
static int is_inlinable(int r)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    int first_arg, c;
    LLVMValueRef fn = routines[r].fn;

    if (routines[r].stack_arguments || routines[r].keeps_locals)
        return FALSE;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in)) {
            int32 marker;
            /* Not every system constant exists. That is an error at each place
               which uses it, so there must not be more of them. */
            if (llvm_dialect_symbol(in, &marker, NULL, NULL)
                && marker == INCON_MV)
                return FALSE;
            if (is_tail_call(in)) return FALSE;
            if (LLVMIsACallInst(in) && llvm_call_uses_stack(in)) return FALSE;
            c = called_routine(in, &first_arg);
            if (c >= 0 && routines[c].group == routines[r].group)
                return FALSE;
        }
    {   int size = routine_size(fn);
        routines[r].predicate_only = size > INLINE_SIZE;
        return size <= PREDICATE_SIZE;
    }
}

/* Put a classifier next to its sole equality test. InstCombine can then
   apply the comparison to the incoming constants of the return phi, leaving
   SimplifyCFG to merge paths with the same answer. Keep the original body
   for callers that need the classification itself. */
static int predicate_call(LLVMValueRef call, LLVMValueRef fn)
{
    LLVMUseRef use = LLVMGetFirstUse(call);
    LLVMValueRef cmp, key, ret, phi, other;
    LLVMBasicBlockRef bb;
    unsigned i;
    if (!use || LLVMGetNextUse(use)) return FALSE;
    cmp = LLVMGetUser(use);
    if (!LLVMIsAICmpInst(cmp) || (LLVMGetICmpPredicate(cmp) != LLVMIntEQ
            && LLVMGetICmpPredicate(cmp) != LLVMIntNE))
        return FALSE;
    key = LLVMGetOperand(cmp, LLVMGetOperand(cmp, 0) == call ? 1 : 0);
    if (!LLVMIsAConstantInt(key)) return FALSE;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        int merged = FALSE;
        ret = LLVMGetBasicBlockTerminator(bb);
        if (!LLVMIsAReturnInst(ret)) continue;
        phi = LLVMGetOperand(ret, 0);
        if (!LLVMIsAPHINode(phi)) continue;
        other = NULL;
        for (i = 0; i < LLVMCountIncoming(phi); i++) {
            LLVMValueRef v = LLVMGetIncomingValue(phi, i);
            if (!LLVMIsAConstantInt(v)) return FALSE;
            if (v == key) continue;
            if (other && v != other) merged = TRUE;
            other = v;
        }
        if (merged) return TRUE;
    }
    return FALSE;
}

/* ------------------------------------------------------------------------- */
/*   Changing the calls                                                      */
/* ------------------------------------------------------------------------- */

/* Turn a call into a real one. As in Glulx, arguments not given are 0, and any
   too many are ignored. */
static void make_real_call(LLVMValueRef call, LLVMValueRef fn, int first_arg)
{
    int i, n = (int)LLVMCountParams(fn);
    int given = (int)LLVMGetNumArgOperands(call) - first_arg;
    LLVMValueRef *args = my_calloc(sizeof(LLVMValueRef), n + 1, "arguments");
    LLVMBuilderRef builder =
        LLVMCreateBuilderInContext(LLVMGetModuleContext(module));
    LLVMValueRef result;

    for (i = 0; i < n; i++)
        args[i] = i < given ? LLVMGetOperand(call, (unsigned)(first_arg + i))
            : LLVMConstInt(LLVMTypeOf(call), 0, FALSE);
    LLVMPositionBuilderBefore(builder, call);       /* and its debug location */
    result = LLVMBuildCall2(builder, LLVMGlobalGetValueType(fn), fn, args,
        (unsigned)n, "");
    /* LLVM demands a location if the routine put in has them. */
    if (!LLVMInstructionGetDebugLoc(result)) {
        LLVMMetadataRef scope = LLVMGetSubprogram(
            LLVMGetBasicBlockParent(LLVMGetInstructionParent(call)));
        if (scope)
            LLVMInstructionSetDebugLoc(result, LLVMDIBuilderCreateDebugLocation(
                LLVMGetModuleContext(module), 0, 0, scope, NULL));
    }
    LLVMReplaceAllUsesWith(call, result);
    LLVMInstructionEraseFromParent(call);
    LLVMDisposeBuilder(builder);
    my_free(&args, "arguments");
}

/* Ordinary inlining skips recursive callers. Try predicates separately once
   the callers have been optimized, retaining the original for a frame check. */
static int change_calls(int r, LLVMModuleRef *original)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in, next;
    int first_arg, inlines = FALSE;
    LLVMValueRef fn = routines[r].fn;

    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in; in = next) {
            int c = called_routine(in, &first_arg);
            next = LLVMGetNextInstruction(in);
            if (c < 0 || !routines[c].fn
                || routines[c].group == routines[r].group)
                continue;
            /* An indirect call may have become direct during optimization.
               Only introduce real calls down the original call graph levels,
               so the second round cannot create an inlining cycle. */
            if (routines[c].can_inline && first_arg >= 0 && !is_tail_call(in)
                && (original ? routines[c].level < routines[r].level
                                  && predicate_call(in, routines[c].fn)
                    : !routines[c].predicate_only && !routines[r].recursive)) {
                if (original && !*original) *original = LLVMCloneModule(module);
                make_real_call(in, routines[c].fn, first_arg);
                inlines = TRUE;
            }
            /* Arguments on the VM stack must not be there too early or late. */
            else if (!original && first_arg >= 0 && routines[c].touches != FX_ALL)
                llvm_set_call_effects(in, routines[c].touches);
        }
    return inlines;
}

static void inline_calls(void)
{
    LLVMPassBuilderOptionsRef opts = LLVMCreatePassBuilderOptions();
    LLVMErrorRef err = LLVMRunPasses(module, "always-inline", NULL, opts);
    LLVMDisposePassBuilderOptions(opts);
    if (err) {
        LLVMConsumeError(err);
        fatalerror("LLVM cannot inline calls");
    }
}

/* ------------------------------------------------------------------------- */

/* @accelfunc can replace a routine at runtime. Neither its body nor its
   memory effects describe that replacement. A computed address can name
   any routine, even one reached by a direct call elsewhere in the story. */
static void find_accelerated(void)
{
    dialect_op d;
    LLVMValueRef fn;
    LLVMUseRef use;
    int r;
    if (llvm_dialect_opcode(&d, accelfunc_gc, FALSE)) return;
    fn = llvm_dialect_function(module, &d);
    for (use = LLVMGetFirstUse(fn); use; use = LLVMGetNextUse(use)) {
        LLVMValueRef call = LLVMGetUser(use);
        if (!LLVMIsACallInst(call) || LLVMGetNumArgOperands(call) < 2)
            continue;
        r = routine_of_value(LLVMGetOperand(call, 1));
        if (r < 0) {
            for (r = 0; r < n_routines; r++) routines[r].accelerated = TRUE;
            return;
        }
        routines[r].accelerated = TRUE;
    }
}

/* Optimize all routines, using what is known of those they call. */
extern LLVMModuleRef llvm_optimize_calls(LLVMModuleRef mod, llvm_routine *list,
    int count, const int *symbol_map, int (*optimize)(int))
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    int r, m, level, max_level = 0, inlines;
    int *touches;
    LLVMModuleRef original = NULL;

    module = mod;
    symbol_routines = symbol_map;
    n_routines = count;
    inline_kind = LLVMGetEnumAttributeKindForName("alwaysinline", 12);
    routines = my_calloc(sizeof(routine), count + 1, "routines to optimize");
    for (r = 0; r < count; r++) {
        routines[r].fn = list[r].fn;
        routines[r].stack_arguments = list[r].stack_arguments;
        routines[r].keeps_locals = list[r].keeps_locals;
        routines[r].touches = FX_ALL;       /* until it is known */
    }
    order_routines();
    find_accelerated();
    touches = my_calloc(sizeof(int), n_groups + 1, "effects of routines");
    for (r = 0; r < count; r++)
        if (routines[r].level > max_level) max_level = routines[r].level;

    for (level = 0; level <= max_level; level++) {
        inlines = FALSE;
        for (r = 0; r < count; r++)
            if (routines[r].fn && routines[r].level == level)
                inlines |= change_calls(r, NULL);
        if (inlines) inline_calls();
        for (r = 0; r < count; r++) {
            if (!routines[r].fn || routines[r].level != level) continue;
            m = routines[r].group;
            if (!optimize(r) || routines[r].accelerated) {
                touches[m] = FX_ALL;
                continue;
            }
            for (bb = LLVMGetFirstBasicBlock(routines[r].fn); bb;
                 bb = LLVMGetNextBasicBlock(bb))
                for (in = LLVMGetFirstInstruction(bb); in;
                     in = LLVMGetNextInstruction(in))
                    touches[m] |= touches_of_instruction(in, m);
            routines[r].can_inline = is_inlinable(r);
            if (routines[r].can_inline)
                LLVMAddAttributeAtIndex(routines[r].fn,
                    LLVMAttributeFunctionIndex, LLVMCreateEnumAttribute(
                        LLVMGetModuleContext(module), inline_kind, 0));
        }
        for (r = 0; r < count; r++)
            if (routines[r].fn && routines[r].level == level)
                routines[r].touches = touches[routines[r].group];
    }
    for (r = 0; r < count; r++)
        if (routines[r].fn && change_calls(r, &original)) {
            size_t len;
            list[r].original = LLVMGetNamedFunction(original,
                LLVMGetValueName2(routines[r].fn, &len));
        }
    if (original) inline_calls();
    my_free(&touches, "effects of routines");
    my_free(&routines, "routines to optimize");
    return original;
}
