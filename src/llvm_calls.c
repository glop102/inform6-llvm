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
/*   A call remains an opaque "i6.callf..." all the time. Only where the     */
/*   routine is to be put in does it become a real LLVM call, for a moment.  */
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

typedef struct routine_s {
    LLVMValueRef fn;            /* NULL if there is no usable IR             */
    int stack_arguments;
    int keeps_locals;
    int accelerated;            /* the interpreter may do it by itself       */
    int touches;                /* FX_ flags                                 */
    int can_inline;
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

static const char *opaque_name(LLVMValueRef in)
{
    LLVMValueRef callee;
    size_t len;
    if (!LLVMIsACallInst(in)) return "";
    callee = LLVMGetCalledValue(in);
    return LLVMIsAFunction(callee) ? LLVMGetValueName2(callee, &len) : "";
}

/* The routine whose address this is, or -1. */
static int routine_of_value(LLVMValueRef v)
{
    int marker, symbol;
    if (strcmp(opaque_name(v), "i6.sym") != 0) return -1;
    marker = (int)LLVMConstIntGetSExtValue(LLVMGetOperand(v, 0));
    symbol = (int)LLVMConstIntGetSExtValue(LLVMGetOperand(v, 2));
    if (marker == VROUTINE_MV)
        symbol = veneer_routine_symbol(
            (int)LLVMConstIntGetSExtValue(LLVMGetOperand(v, 1)));
    else if (marker == SYMBOL_MV)
        symbol = (int)LLVMConstIntGetSExtValue(LLVMGetOperand(v, 1));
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
    const char *name = opaque_name(in);
    *first_arg = -1;
    if (strncmp(name, "i6.callf", 8) == 0)
        *first_arg = 1;
    else if (strcmp(name, "i6.call.s") == 0
        || strcmp(name, "i6.tailcall.s") == 0)
        *first_arg = 2;
    else if (strcmp(name, "i6.call") != 0 && strcmp(name, "i6.tailcall") != 0)
        return -1;
    return routine_of_value(LLVMGetOperand(in, 0));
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
    const char *name;
    size_t len;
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
        return LLVMIsAGlobalVariable(ptr)
            && strncmp(LLVMGetValueName2(ptr, &len), "i6.l", 4) == 0
            ? 0 : touch;
    if (!LLVMIsACallInst(in)) return 0;
    name = opaque_name(in);
    if (strncmp(name, "llvm.", 5) == 0 || strncmp(name, "i6.stk", 6) == 0)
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
                if (strcmp(opaque_name(in), "i6.sym") != 0) size++;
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

    if (routines[r].stack_arguments || routines[r].keeps_locals
        || routines[r].accelerated)
        return FALSE;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in)) {
            const char *name = opaque_name(in);
            /* Not every system constant exists. That is an error at each place
               which uses it, so there must not be more of them. */
            if (strcmp(name, "i6.sym") == 0
                && LLVMConstIntGetSExtValue(LLVMGetOperand(in, 0)) == INCON_MV)
                return FALSE;
            /* A tail call returns from the routine it is in. */
            if (strncmp(name, "i6.tailcall", 11) == 0) return FALSE;
            if (LLVMIsACallInst(in) && llvm_call_uses_stack(in)) return FALSE;
            c = called_routine(in, &first_arg);
            if (c >= 0 && routines[c].group == routines[r].group)
                return FALSE;
        }
    return routine_size(fn) <= INLINE_SIZE;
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

/* Returns whether there is anything to inline. Nothing is put into a routine
   which calls itself, directly or by way of others: that can take more room in
   its stack frame, which would be multiplied by the depth of the recursion. */
static int change_calls(int r)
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
            if (routines[c].can_inline && !routines[r].recursive
                && first_arg >= 0
                && strcmp(opaque_name(in), "i6.tailcall.s") != 0) {
                make_real_call(in, routines[c].fn, first_arg);
                inlines = TRUE;
            }
            /* Arguments on the VM stack must not be there too early or late. */
            else if (first_arg >= 0 && routines[c].touches != FX_ALL)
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

/* An interpreter can be told to do a routine by itself (@accelfunc). A call to
   it is then better than the routine. */
static void find_accelerated(void)
{
    LLVMValueRef fn = LLVMGetNamedFunction(module, "i6.accelfunc");
    LLVMUseRef use;
    int r;
    if (!fn) return;
    for (use = LLVMGetFirstUse(fn); use; use = LLVMGetNextUse(use)) {
        r = routine_of_value(LLVMGetOperand(LLVMGetUser(use), 1));
        if (r >= 0) routines[r].accelerated = TRUE;
    }
}

/* Optimize all routines, using what is known of those they call. */
extern void llvm_optimize_calls(LLVMModuleRef mod, const llvm_routine *list,
    int count, const int *symbol_map, int (*optimize)(int))
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    int r, m, level, max_level = 0, inlines;
    int *touches;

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
                inlines |= change_calls(r);
        if (inlines) inline_calls();
        for (r = 0; r < count; r++) {
            if (!routines[r].fn || routines[r].level != level) continue;
            m = routines[r].group;
            if (!optimize(r)) {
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
    my_free(&touches, "effects of routines");
    my_free(&routines, "routines to optimize");
}
