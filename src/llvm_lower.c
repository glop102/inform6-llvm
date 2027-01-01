/* ------------------------------------------------------------------------- */
/*   "llvm_lower" : Lowering optimized LLVM IR back to Glulx instructions    */
/*                                                                           */
/*   Part of inform6-llvm. Not part of the upstream Inform 6 compiler.       */
/*                                                                           */
/*   Direct code generation (llvm_codegen.c) builds each routine as IR;      */
/*   after LLVM's passes and legalization, this module translates the IR     */
/*   back into Glulx instructions, which the encoder in asm.c turns into     */
/*   code (so branch shortening and backpatch markers are handled by         */
/*   existing machinery).                                                    */
/*                                                                           */
/*   Optimization of the program happens in LLVM. What remains here is what   */
/*   depends on the target: which value lives where, how a condition is      */
/*   branched on, and how to spell operations Glulx has no opcode for.       */
/*                                                                           */
/*   Every SSA value lives in a Glulx local slot, or in an Inform global     */
/*   which holds the same value anyway, or on the VM stack from where it is   */
/*   computed to its only use. Values which are never needed at the          */
/*   same time can share a slot. A phi and the values flowing into it share  */
/*   one whenever they can, because then there is nothing to copy.           */
/*                                                                           */
/*   Lowering runs in two phases:                                            */
/*     A. classify + validate + assign a place to each value;                */
/*     B. emit into a self-contained product with local labels.              */
/*   Neither phase changes assembler state. The caller gets the completely   */
/*   built product, to measure it, commit it to asm.c, or throw it away.     */
/* ------------------------------------------------------------------------- */

#include "header.h"
#include "llvm_codegen.h"

#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>

/* The most local slots a lowered routine may use: the format ceiling,
   not an implementation choice. A Glulx local-variable operand addresses
   the frame by byte offset in at most two bytes, so slot numbers must
   keep (slot-1)*4 within 0xFFFF; the locals-format list (repeated 4/255
   pairs) and the header patcher already handle any count up to that. */
#define MAX_LOWER_SLOTS 16384

/* ------------------------------------------------------------------------- */
/*   Lowering state                                                          */
/* ------------------------------------------------------------------------- */

typedef enum valkind_e {
    VK_SLOT,        /* value lives in a Glulx local slot                    */
    VK_GLOBAL,      /* value is read from an i6 variable at each use        */
    VK_STACK,       /* value is pushed when computed, popped by its user    */
    VK_FUSED,       /* part of the condition its only user tests            */
    VK_ALIAS,       /* same runtime representation as another value         */
    VK_SKIP         /* no runtime representation (symbolic constants, void  */
                    /*   calls, stores, narrow truncs, terminators...)      */
} valkind;

typedef struct valinfo_s {
    LLVMValueRef v;
    valkind kind;
    int slot;               /* VK_SLOT */
    int scratch;            /* udiv/urem and funnel shifts: a temporary     */
    int needs_scratch;
    int early;              /* writes its result before it has read all its */
                            /*   operands, so cannot share a slot with them */
    LLVMValueRef alias_to;  /* VK_ALIAS */
    LLVMValueRef var;       /* load, store: the i6 variable. Otherwise the  */
                            /*   one the result is put in (VK_GLOBAL)       */
    dialect_op op;          /* what a call is: DK_NONE if not of the dialect */
    int effects;            /* FX_READ and FX_WRITE, for calls              */
    int omit;               /* already handled elsewhere                    */
    int uses_stack;         /* the VM stack is not the same after it        */
    int lowest;             /* the first value on the stack which this      */
                            /*   pops, as an index into vals[]              */
    int swap;               /* take the two operands in the other order     */
    int pos;                /* where it is defined (see "Liveness")         */
    int blk;                /* index of containing block                    */
    int first_read;         /* index into reads[], or -1                    */
} valinfo;

typedef struct blockinfo_s {
    LLVMBasicBlockRef bb;
    int label;              /* -1 for the entry block                       */
    int ret_only;           /* just returns: done by its predecessors       */
    valinfo *edge_load;     /* replaces the sole phi's address copies       */
    int first, last;        /* the instructions, as indexes into vals[]     */
    int start_pos, end_pos;
    int first_pred;         /* index into preds[], or -1                    */
} blockinfo;

/* One place where a value is read. */
typedef struct readinfo_s {
    int node;               /* the value: see "Liveness"                    */
    int at;                 /* the instruction: an index into vals[]        */
    int on_edge;            /* read by a phi, on leaving at's block         */
    int next;               /* next read of the same value, or -1           */
    int next_here;          /* next read by the same instruction, or -1     */
} readinfo;

typedef struct predinfo_s {
    int blk;
    int next;               /* index into preds[], or -1                    */
} predinfo;

static readinfo *reads;
static int       n_reads, reads_cap;
static int      *reads_at;  /* for each of vals[], its reads: next_here     */
static int      *param_reads;
static predinfo *preds;
static int       n_preds, preds_cap;

static void *grow_list(void *list, int *cap, int need, size_t size)
{
    if (need > *cap) {
        *cap = *cap ? *cap * 2 : 64;
        if (*cap < need) *cap = need;
        list = realloc(list, (size_t)*cap * size);
        if (!list)
            fatalerror("Out of memory lowering routine");
    }
    return list;
}

static valinfo   *vals;
static int        n_vals;
static blockinfo *blkinfo;
static int        n_blocks;

static LLVMValueRef cur_fn;
static int   n_params;
static int   has_homes;      /* has locals kept in memory (DV_LOCAL)       */
static int   has_raw_code;   /* contains code bytes, which may name slots  */
static int   has_catch;      /* contains a @catch                           */
static int   next_slot;      /* next free local slot                        */
static int   n_slots;        /* how many the frame needs: the interpreter   */
                             /*   drops arguments which do not fit          */
static int   lower_failed;
static const char *lower_fail_reason;
static int   last_emit_noreturn;  /* last emitted opcode had the Rf flag    */

static int cur_source_point; /* source position of the IR being emitted     */
static int source_point_of(LLVMValueRef in);
static llvm_lowered_routine lowered;

static void lfail(const char *why)
{   if (!lower_failed) {
        lower_failed = TRUE;
        lower_fail_reason = why;
    }
}

static void lowered_reset(int required_local_count)
{
    lowered.event_count = 0;
    lowered.label_count = 0;
    lowered.required_local_count = required_local_count;
}

static llvm_lowered_event *lowered_append(int kind)
{
    llvm_lowered_event *event;
    if (lowered.event_count >= lowered.event_capacity) {
        int capacity = lowered.event_capacity ? lowered.event_capacity * 2 : 64;
        llvm_lowered_event *events = realloc(lowered.events,
            (size_t)capacity * sizeof(*events));
        if (!events)
            fatalerror("Out of memory growing lowered routine product");
        lowered.events = events;
        lowered.event_capacity = capacity;
    }
    event = &lowered.events[lowered.event_count++];
    memset(event, 0, sizeof(*event));
    event->kind = kind;
    event->label = -1;
    event->bytes_index = -1;
    return event;
}

static int lower_alloc_label(void)
{
    return lowered.label_count++;
}

extern void llvm_dispose_lowered(llvm_lowered_routine *product)
{
    free(product->events);
    memset(product, 0, sizeof(*product));
}

/* ------------------------------------------------------------------------- */
/*   IR inspection helpers                                                   */
/* ------------------------------------------------------------------------- */

static int int_width(LLVMValueRef v)
{
    LLVMTypeRef t = LLVMTypeOf(v);
    if (LLVMGetTypeKind(t) != LLVMIntegerTypeKind) return 0;
    return (int)LLVMGetIntTypeWidth(t);
}

/* Name of the directly-called function, or NULL for indirect calls. */
static const char *called_fn_name(LLVMValueRef call)
{
    LLVMValueRef callee = LLVMGetCalledValue(call);
    size_t len;
    if (!LLVMIsAFunction(callee)) return NULL;
    return LLVMGetValueName2(callee, &len);
}

static int is_sym_call(LLVMValueRef v)
{   return llvm_dialect_symbol(v, NULL, NULL, NULL);
}

static int name_has_prefix(const char *name, const char *prefix)
{   return strncmp(name, prefix, strlen(prefix)) == 0;
}

/* In a routine with a @catch, each source local is a variable in memory. It
   lives in the frame slot which the interpreter puts the argument in. This is
   that slot, or 0 if ptr is not such a local. */
static int home_index(LLVMValueRef ptr)
{
    int index;
    return llvm_dialect_variable(ptr, &index) == DV_LOCAL ? index : 0;
}

/* Map from instructions to indexes in vals[], and from basic blocks to indexes
   in blkinfo[]. */
static struct { const void *key; int index; } *index_table;
static unsigned index_mask;

static unsigned index_find(const void *key)
{
    unsigned h = (unsigned)(((uintptr_t)key >> 4) * 2654435761u);
    h ^= h >> 15;
    while (index_table[h & index_mask].key
        && index_table[h & index_mask].key != key)
        h++;
    return h & index_mask;
}

static void index_init(int count)
{
    unsigned size = 16;
    while (size < (unsigned)count * 2) size *= 2;
    index_table = calloc(size, sizeof(*index_table));
    if (!index_table)
        fatalerror("Out of memory lowering routine");
    index_mask = size - 1;
}

static void index_add(const void *key, int index)
{
    unsigned h = index_find(key);
    index_table[h].key = key;
    index_table[h].index = index;
}

static valinfo *lookup(LLVMValueRef v)
{
    unsigned h = index_find(v);
    return index_table[h].key ? &vals[index_table[h].index] : NULL;
}

/* Chase VK_ALIAS chains down to the underlying representation. */
static valinfo *underlying(LLVMValueRef v)
{
    valinfo *vi = lookup(v);
    while (vi && vi->kind == VK_ALIAS)
        vi = lookup(vi->alias_to);
    return vi;
}

/* Does the value have a place of its own at runtime? */
static int has_place(const valinfo *vi)
{   return vi->kind == VK_SLOT || vi->kind == VK_GLOBAL
        || vi->kind == VK_STACK;
}

/* Is v part of the condition its user tests, instead of a value? */
static int is_fused(LLVMValueRef v)
{   return LLVMIsAInstruction(v) && lookup(v)->kind == VK_FUSED;
}

static int param_index(LLVMValueRef v)
{
    int i;
    for (i = 0; i < n_params; i++)
        if (LLVMGetParam(cur_fn, i) == v) return i;
    return -1;
}

static blockinfo *block_info(LLVMBasicBlockRef bb)
{   return &blkinfo[index_table[index_find(bb)].index];
}

/* The value flowing into a phi along the edge from pred. */
static LLVMValueRef incoming_for(LLVMValueRef phi, LLVMBasicBlockRef pred)
{
    unsigned i, n = LLVMCountIncoming(phi);
    for (i = 0; i < n; i++)
        if (LLVMGetIncomingBlock(phi, i) == pred)
            return LLVMGetIncomingValue(phi, i);
    return NULL;
}

static int32 const_int_value(LLVMValueRef v)
{   return (int32)(uint32_t)LLVMConstIntGetZExtValue(v);
}

/* ---- conditions --------------------------------------------------------- */

/* Glulx has no instruction which compares two values and gives a 0 or 1, only
   branches. So a comparison is best done by whatever tests it. The same goes
   for any tree of "and", "or", "not" and "select" over comparisons, however
   large: it becomes a series of branches, which stops as soon as the answer
   is known. An instruction in such a tree is VK_FUSED if it has only that one
   use, in the same block. The root is a conditional branch, a select, or an
   i1 instruction whose value is needed as a 0 or 1. */

typedef enum condop_e { COND_LEAF, COND_NOT, COND_AND, COND_OR, COND_SELECT }
    condop;

static int is_bool_const(LLVMValueRef v, int value)
{   return LLVMIsAConstantInt(v) && (const_int_value(v) & 1) == value;
}

/* Take apart an i1 instruction: x is its first operand, or the opposite of
   that if not_x is set, and y (and z) the others. */
static condop condition_parts(LLVMValueRef v, LLVMValueRef *x, int *not_x,
    LLVMValueRef *y, LLVMValueRef *z)
{
    *not_x = FALSE;
    if (!LLVMIsAInstruction(v) || int_width(v) != 1) return COND_LEAF;
    switch (LLVMGetInstructionOpcode(v)) {
    case LLVMAnd:
    case LLVMOr:
        *x = LLVMGetOperand(v, 0);
        *y = LLVMGetOperand(v, 1);
        return LLVMGetInstructionOpcode(v) == LLVMAnd ? COND_AND : COND_OR;
    case LLVMXor:
        *x = LLVMGetOperand(v, 0);
        return is_bool_const(LLVMGetOperand(v, 1), 1) ? COND_NOT : COND_LEAF;
    case LLVMSelect:
        *x = LLVMGetOperand(v, 0);
        *y = LLVMGetOperand(v, 1);
        *z = LLVMGetOperand(v, 2);
        if (is_bool_const(*z, 0)) return COND_AND;
        if (is_bool_const(*y, 1)) { *y = *z; return COND_OR; }
        *not_x = TRUE;
        if (is_bool_const(*z, 1)) return COND_OR;
        if (is_bool_const(*y, 0)) { *y = *z; return COND_AND; }
        *not_x = FALSE;
        return COND_SELECT;
    default:
        return COND_LEAF;
    }
}

/* The only user of an instruction, if in the same block, or NULL. */
static LLVMValueRef only_user(LLVMValueRef v)
{
    LLVMUseRef use = LLVMGetFirstUse(v);
    LLVMValueRef user;
    if (!use || LLVMGetNextUse(use)) return NULL;
    user = LLVMGetUser(use);
    return LLVMIsAInstruction(user)
        && LLVMGetInstructionParent(user) == LLVMGetInstructionParent(v)
        ? user : NULL;
}

static int has_comparison(LLVMValueRef v);

/* If the value of an i1 instruction is needed, is it best found by testing it
   as a condition? With no comparisons in it, the logical instructions are. */
static int value_by_testing(LLVMValueRef v)
{
    LLVMValueRef x, y, z;
    int not_x;
    if (LLVMIsAICmpInst(v)) return TRUE;
    if (condition_parts(v, &x, &not_x, &y, &z) == COND_LEAF) return FALSE;
    if (LLVMIsASelectInst(v))   /* which always tests its own condition */
        return has_comparison(LLVMGetOperand(v, 1))
            || has_comparison(LLVMGetOperand(v, 2));
    return has_comparison(LLVMGetOperand(v, 0))
        || has_comparison(LLVMGetOperand(v, 1));
}

/* Is there a comparison in v which would fuse if v does? */
static int has_comparison(LLVMValueRef v)
{
    return LLVMIsAInstruction(v) && only_user(v)
        && (value_by_testing(v)
            || (LLVMIsASelectInst(v) && has_comparison(LLVMGetOperand(v, 0))));
}

/* Does an i1 instruction fuse into its user? */
static int fuses(LLVMValueRef v)
{
    LLVMValueRef x, y, z, user = only_user(v);
    int not_x;
    if (!user) return FALSE;
    if (!LLVMIsAICmpInst(v)
        && condition_parts(v, &x, &not_x, &y, &z) == COND_LEAF)
        return FALSE;
    if (LLVMIsABranchInst(user)) return TRUE;
    if (LLVMIsASelectInst(user) && LLVMGetOperand(user, 0) == v) return TRUE;
    return condition_parts(user, &x, &not_x, &y, &z) != COND_LEAF
        && (value_by_testing(user) || fuses(user));
}

/* ------------------------------------------------------------------------- */
/*   Phase A, pass 1: classify every instruction                             */
/* ------------------------------------------------------------------------- */

static void classify(LLVMValueRef in, valinfo *vi)
{
    LLVMOpcode opc = LLVMGetInstructionOpcode(in);
    int w = int_width(in);
    const char *why;

    vi->v = in;
    vi->kind = VK_SKIP;
    vi->slot = 0;
    vi->scratch = 0;
    vi->needs_scratch = FALSE;
    vi->early = FALSE;
    vi->alias_to = NULL;
    vi->var = NULL;
    vi->effects = 0;
    vi->omit = FALSE;
    vi->uses_stack = FALSE;
    vi->lowest = n_vals;
    vi->swap = FALSE;
    vi->first_read = -1;

    /* The names in the instruction mean what llvm_dialect.c says, or it is
       refused here: nothing below reads a name for itself. */
    why = llvm_dialect_check(in, &vi->op);
    if (why) { lfail(why); return; }

    switch (opc) {
    case LLVMRet:
    case LLVMBr:
    case LLVMSwitch:
    case LLVMUnreachable:
        return;

    case LLVMAdd: case LLVMSub: case LLVMMul:
    case LLVMSDiv: case LLVMSRem:
    case LLVMShl: case LLVMLShr: case LLVMAShr:
        if (w != 32) { lfail("narrow arithmetic"); return; }
        if (opc == LLVMSDiv || opc == LLVMSRem) {
            LLVMValueRef d = LLVMGetOperand(in, 1);
            if (LLVMIsAConstantInt(d) && const_int_value(d) == 0) {
                lfail("signed division by zero");
                return;
            }
        }
        vi->kind = VK_SLOT;
        return;

    case LLVMAnd: case LLVMOr: case LLVMXor:
        /* i1 logic works on the 0/1 slot representation; i1 *arithmetic*
           (add = xor etc.) must be legalized first. */
        if (w != 32 && w != 1) { lfail("narrow logic op"); return; }
        vi->kind = w == 1 && fuses(in) ? VK_FUSED : VK_SLOT;
        return;

    case LLVMUDiv: case LLVMURem:
        /* Glulx has no unsigned division opcode; a constant divisor can
           be lowered with the halving trick (see emit_udiv_urem). */
        {   LLVMValueRef d = LLVMGetOperand(in, 1);
            uint32_t c;
            if (w != 32) { lfail("narrow unsigned division"); return; }
            if (!LLVMIsAConstantInt(d)) {
                lfail("unsigned division by non-constant");
                return;
            }
            c = (uint32_t)LLVMConstIntGetZExtValue(d);
            if (c == 0) { lfail("unsigned division by zero"); return; }
            vi->kind = VK_SLOT;
            vi->early = TRUE;
            if (c >= 2 && c < 0x80000000u) vi->needs_scratch = TRUE;
        }
        return;

    case LLVMICmp:
        {   int ow = int_width(LLVMGetOperand(in, 0));
            LLVMIntPredicate p = LLVMGetICmpPredicate(in);
            if (ow != 32) {
                /* i1 compares: the 0/1 representation matches unsigned
                   semantics but not signed (where true = -1). */
                if (ow != 1) { lfail("narrow compare"); return; }
                if (p == LLVMIntSLT || p == LLVMIntSLE
                    || p == LLVMIntSGT || p == LLVMIntSGE) {
                    lfail("signed compare of i1");
                    return;
                }
            }
            vi->kind = fuses(in) ? VK_FUSED : VK_SLOT;
        }
        return;

    case LLVMSelect:
        if (w != 32 && w != 1) { lfail("narrow select"); return; }
        vi->kind = w == 1 && fuses(in) ? VK_FUSED : VK_SLOT;
        return;

    case LLVMPHI:
        if (w != 32 && w != 1) { lfail("narrow phi"); return; }
        vi->kind = VK_SLOT;
        return;

    case LLVMZExt:
        {   int sw = int_width(LLVMGetOperand(in, 0));
            if (w != 32) { lfail("zext to narrow type"); return; }
            if (sw == 1) {
                /* The 0/1 slot already is the zext. */
                vi->kind = VK_ALIAS;
                vi->alias_to = LLVMGetOperand(in, 0);
            }
            else if (sw == 8 || sw == 16) {
                /* zext(trunc x) == x & mask */
                vi->kind = VK_SLOT;
            }
            else lfail("zext from unhandled width");
        }
        return;

    case LLVMSExt:
        {   int sw = int_width(LLVMGetOperand(in, 0));
            if (w != 32) { lfail("sext to narrow type"); return; }
            if (sw == 1 || sw == 8 || sw == 16) {
                vi->kind = VK_SLOT;
            }
            else lfail("sext from unhandled width");
        }
        return;

    case LLVMTrunc:
        if (int_width(LLVMGetOperand(in, 0)) != 32) {
            lfail("trunc from unhandled width");
            return;
        }
        if (w == 1) {
            /* Representable: x & 1 gives the 0/1 slot form. */
            vi->kind = VK_SLOT;
            return;
        }
        if (w == 8 || w == 16) {
            /* Only allowed as the inner half of sext/zext(trunc x)
               patterns; the extending user reads x directly. */
            LLVMUseRef use;
            for (use = LLVMGetFirstUse(in); use; use = LLVMGetNextUse(use)) {
                LLVMValueRef user = LLVMGetUser(use);
                LLVMOpcode uo;
                if (!LLVMIsAInstruction(user)) { lfail("trunc escapes"); return; }
                uo = LLVMGetInstructionOpcode(user);
                if ((uo != LLVMZExt && uo != LLVMSExt)
                    || int_width(user) != 32) {
                    lfail("narrow trunc with non-extend user");
                    return;
                }
            }
            return;  /* VK_SKIP */
        }
        lfail("trunc to unhandled width");
        return;

    case LLVMLoad:
    case LLVMStore:
        {   LLVMValueRef ptr = LLVMGetOperand(in, opc == LLVMLoad ? 0 : 1);
            if (!LLVMIsAGlobalVariable(ptr)) {
                lfail("memory access not to an i6 global");
                return;
            }
            if (home_index(ptr))
                has_homes = TRUE;
            vi->var = ptr;
            if (opc == LLVMLoad)
                vi->kind = VK_SLOT;
        }
        return;

    case LLVMCall:
        {   const char *name = called_fn_name(in);
            vi->effects = llvm_call_effects(in) & (FX_READ | FX_WRITE);

            if (vi->op.kind != DK_NONE) {
                vi->uses_stack = llvm_dialect_uses_stack(in, &vi->op);
                if (vi->op.kind == DK_CATCHFLAG) has_catch = TRUE;
                if (vi->op.kind == DK_CODEBYTES) has_raw_code = TRUE;
                /* A symbolic constant becomes a marked operand at each use.
                   The token of a @catch is put in its slot by the flag. */
                if (vi->op.kind != DK_SYM && vi->op.has_result
                    && (LLVMGetFirstUse(in) || vi->op.kind == DK_DEREF))
                    vi->kind = VK_SLOT;
                return;  /* VK_SKIP if result unused or void */
            }

            if (name_has_prefix(name, "llvm.")) {
                if (name_has_prefix(name, "llvm.assume")
                    || name_has_prefix(name, "llvm.lifetime")
                    || name_has_prefix(name, "llvm.dbg")
                    || name_has_prefix(name, "llvm.donothing"))
                    return;
                if (name_has_prefix(name, "llvm.smax.i32")
                    || name_has_prefix(name, "llvm.smin.i32")
                    || name_has_prefix(name, "llvm.umax.i32")
                    || name_has_prefix(name, "llvm.umin.i32")
                    || name_has_prefix(name, "llvm.abs.i32")) {
                    vi->kind = VK_SLOT;
                    return;
                }
                if (name_has_prefix(name, "llvm.fshl.i32")
                    || name_has_prefix(name, "llvm.fshr.i32")) {
                    /* Funnel shift (rotate, when both inputs coincide):
                       constant counts lower as shift/shift/or. */
                    LLVMValueRef c = LLVMGetOperand(in, 2);
                    if (!LLVMIsAConstantInt(c)) {
                        lfail("funnel shift by non-constant");
                        return;
                    }
                    vi->kind = VK_SLOT;
                    vi->early = TRUE;
                    if (((uint32_t)LLVMConstIntGetZExtValue(c) & 31) != 0)
                        vi->needs_scratch = TRUE;
                    return;
                }
                lfail("unhandled intrinsic");
                return;
            }

            lfail("call to unknown function");
        }
        return;

    case LLVMAlloca:
        lfail("alloca survived optimization");
        return;

    default:
        lfail("unhandled IR instruction");
        return;
    }
}

/* ------------------------------------------------------------------------- */
/*   Phase A, pass 2: validate operands                                      */
/* ------------------------------------------------------------------------- */

/* Can this value be turned into an assembly_operand at a use site? */
static int operand_ok(LLVMValueRef v)
{
    valinfo *vi;
    if (LLVMIsAConstantInt(v)) return int_width(v) <= 32;
    if (is_sym_call(v)) return TRUE;
    if (LLVMIsAGlobalVariable(v))
        /* A verbatim-form call passing an Inform global by reference. */
        return llvm_dialect_variable(v, NULL) == DV_GLOBAL;
    if (LLVMIsAArgument(v)) return param_index(v) >= 0;
    if (!LLVMIsAInstruction(v)) return FALSE;
    vi = lookup(v);
    /* After unrolling, a zext may alias a constant with no valinfo. */
    if (vi && vi->kind == VK_ALIAS) return operand_ok(vi->alias_to);
    return vi && (vi->kind == VK_SLOT || vi->kind == VK_FUSED);
}

static void check_operand(LLVMValueRef v, const char *what)
{
    if (!operand_ok(v)) lfail(what);
}

static void validate(LLVMValueRef in)
{
    LLVMOpcode opc = LLVMGetInstructionOpcode(in);
    unsigned i, n = (unsigned)LLVMGetNumOperands(in);

    /* What to do about these is decided before (llvm_defined.c). */
    for (i = 0; i < n; i++)
        if (llvm_is_undefined(LLVMGetOperand(in, i))) {
            lfail("undefined operand");
            return;
        }

    switch (opc) {
    case LLVMAdd: case LLVMSub: case LLVMMul:
    case LLVMSDiv: case LLVMSRem:
    case LLVMUDiv: case LLVMURem:
    case LLVMAnd: case LLVMOr: case LLVMXor:
    case LLVMShl: case LLVMLShr: case LLVMAShr:
    case LLVMICmp:
        check_operand(LLVMGetOperand(in, 0), "unlowerable operand");
        check_operand(LLVMGetOperand(in, 1), "unlowerable operand");
        return;

    case LLVMSelect:
        {   LLVMValueRef cond = LLVMGetOperand(in, 0);
            if (!LLVMIsAConstantInt(cond))
                check_operand(cond, "unlowerable select condition");
            check_operand(LLVMGetOperand(in, 1), "unlowerable operand");
            check_operand(LLVMGetOperand(in, 2), "unlowerable operand");
        }
        return;

    case LLVMPHI:
        n = LLVMCountIncoming(in);
        for (i = 0; i < n; i++)
            check_operand(LLVMGetIncomingValue(in, i),
                "unlowerable phi input");
        return;

    case LLVMZExt:
    case LLVMSExt:
        {   LLVMValueRef src = LLVMGetOperand(in, 0);
            int sw = int_width(src);
            if (sw == 1)
                check_operand(src, "unlowerable extend source");
            else {
                /* 8/16-bit: source must be trunc-from-i32 whose input we
                   can read directly. */
                if (!LLVMIsAInstruction(src)
                    || LLVMGetInstructionOpcode(src) != LLVMTrunc) {
                    lfail("narrow extend not fed by trunc");
                    return;
                }
                check_operand(LLVMGetOperand(src, 0),
                    "unlowerable extend source");
            }
        }
        return;

    case LLVMTrunc:
        if (int_width(in) == 1)
            check_operand(LLVMGetOperand(in, 0), "unlowerable trunc source");
        return;

    case LLVMLoad:
        return;
    case LLVMStore:
        check_operand(LLVMGetOperand(in, 0), "unlowerable stored value");
        return;

    case LLVMCall:
        {   const char *name = called_fn_name(in);
            int nargs = (int)LLVMGetNumArgOperands(in);
            int j;
            if (!name || is_sym_call(in))
                return;
            if (name_has_prefix(name, "llvm.assume")
                || name_has_prefix(name, "llvm.lifetime")
                || name_has_prefix(name, "llvm.dbg")
                || name_has_prefix(name, "llvm.donothing"))
                return;
            if (name_has_prefix(name, "llvm.abs.")) {
                check_operand(LLVMGetOperand(in, 0), "unlowerable operand");
                return;
            }
            /* min/max intrinsics and calls of the dialect: every argument */
            for (j = 0; j < nargs; j++)
                check_operand(LLVMGetOperand(in, j), "unlowerable call arg");
        }
        return;

    case LLVMBr:
        if (LLVMIsConditional(in)) {
            LLVMValueRef cond = LLVMGetCondition(in);
            if (!LLVMIsAConstantInt(cond))
                check_operand(cond, "unlowerable branch condition");
        }
        return;

    case LLVMSwitch:
        check_operand(LLVMGetOperand(in, 0), "unlowerable switch value");
        return;

    case LLVMRet:
        if (LLVMGetNumOperands(in) != 1) { lfail("void return"); return; }
        check_operand(LLVMGetOperand(in, 0), "unlowerable return value");
        return;

    default:
        return;
    }
}

static LLVMValueRef edge_return_value(LLVMBasicBlockRef pred,
    LLVMBasicBlockRef succ);

/* ------------------------------------------------------------------------- */
/*   Phase A, pass 3: who reads what                                         */
/*                                                                           */
/*   A "node" is a value which needs a place: first the parameters, by       */
/*   number, then the instructions, by index into vals[].                    */
/*                                                                           */
/*   A fused comparison's operands are read by the instruction that emits    */
/*   the compare-branch; reads through aliases and narrow truncs land on the */
/*   underlying value; a phi's incoming values are read on the edges.        */
/* ------------------------------------------------------------------------- */

static void note_read(LLVMValueRef v, int at, int on_edge)
{
    valinfo *vi = NULL;
    int node, *first;

    while (LLVMIsAInstruction(v)) {
        vi = lookup(v);
        if (vi->kind != VK_ALIAS) break;
        v = vi->alias_to;
    }
    if (LLVMIsAArgument(v)) {
        node = param_index(v);
        first = &param_reads[node];
    }
    else if (LLVMIsAInstruction(v)) {
        if (vi->kind == VK_FUSED) {
            int i, n = LLVMGetNumOperands(v);
            for (i = 0; i < n; i++)
                note_read(LLVMGetOperand(v, (unsigned)i), at, on_edge);
            return;
        }
        if (vi->kind == VK_SKIP) {
            /* Narrow trunc: its extending users read the trunc's input. */
            if (LLVMGetInstructionOpcode(v) == LLVMTrunc)
                note_read(LLVMGetOperand(v, 0), at, on_edge);
            return;
        }
        node = n_params + (int)(vi - vals);
        first = &vi->first_read;
    }
    else return;

    reads = grow_list(reads, &reads_cap, n_reads + 1, sizeof(*reads));
    reads[n_reads].node = node;
    reads[n_reads].at = at;
    reads[n_reads].on_edge = on_edge;
    reads[n_reads].next = *first;
    reads[n_reads].next_here = reads_at[at];
    *first = reads_at[at] = n_reads++;
}

static void add_pred(int pred, LLVMBasicBlockRef succ)
{
    blockinfo *b = block_info(succ);
    int k;
    for (k = b->first_pred; k >= 0; k = preds[k].next)
        if (preds[k].blk == pred) return;
    preds = grow_list(preds, &preds_cap, n_preds + 1, sizeof(*preds));
    preds[n_preds].blk = pred;
    preds[n_preds].next = b->first_pred;
    b->first_pred = n_preds++;
}

static void flow_pass(void)
{
    int b, p, i, k, n;

    n_reads = n_preds = 0;
    for (b = 0; b < n_blocks; b++) {
        LLVMValueRef term = LLVMGetBasicBlockTerminator(blkinfo[b].bb);
        n = (int)LLVMGetNumSuccessors(term);
        for (i = 0; i < n; i++)
            add_pred(b, LLVMGetSuccessor(term, (unsigned)i));

        /* Is there anything here but a return? */
        blkinfo[b].ret_only = b > 0
            && LLVMGetInstructionOpcode(term) == LLVMRet;
        for (p = blkinfo[b].first; p < blkinfo[b].last; p++)
            if (!LLVMIsAPHINode(vals[p].v) && vals[p].kind != VK_ALIAS)
                blkinfo[b].ret_only = FALSE;
    }
    for (b = 0; b < n_blocks; b++) {
        if (blkinfo[b].ret_only) {
            for (k = blkinfo[b].first_pred; k >= 0; k = preds[k].next)
                note_read(edge_return_value(blkinfo[preds[k].blk].bb,
                    blkinfo[b].bb), blkinfo[preds[k].blk].last, TRUE);
            continue;
        }
        for (p = blkinfo[b].first; p <= blkinfo[b].last; p++) {
            LLVMValueRef in = vals[p].v;
            if (LLVMIsAPHINode(in)) {
                for (k = blkinfo[b].first_pred; k >= 0; k = preds[k].next)
                    note_read(incoming_for(in, blkinfo[preds[k].blk].bb),
                        blkinfo[preds[k].blk].last, TRUE);
                continue;
            }
            if (vals[p].kind == VK_ALIAS || vals[p].kind == VK_FUSED
                || (LLVMIsATruncInst(in) && vals[p].kind == VK_SKIP))
                continue;
            n = LLVMGetNumOperands(in);
            for (i = 0; i < n; i++)
                note_read(LLVMGetOperand(in, (unsigned)i), p, FALSE);
        }
    }
}

/* ------------------------------------------------------------------------- */
/*   Phase A, pass 4: values which can live in an Inform global              */
/*                                                                           */
/*   A Glulx instruction can read its operands from memory and put its       */
/*   result there. So a load is not needed if the global still has the same  */
/*   value wherever the loaded one is read, and a store is not needed if the */
/*   instruction computing the value can put it there itself.                */
/* ------------------------------------------------------------------------- */

static int *visited;        /* for each block: the last visit there         */
static int visit;
static int *worklist;       /* of blocks                                    */

/* Might instruction p change the variable? */
static int changes_var(int p, LLVMValueRef var)
{
    return (vals[p].effects & FX_WRITE)
        || (vals[p].var == var
            && (LLVMIsAStoreInst(vals[p].v) || vals[p].kind == VK_GLOBAL)
            && !LLVMIsALoadInst(vals[p].v));
}

/* An instruction which takes its operands in some special way. */
static int is_verbatim(LLVMValueRef in)
{
    dialect_kind kind = lookup(in)->op.kind;
    return kind == DK_VERBATIM || kind == DK_CATCHTOK || kind == DK_CATCHFLAG;
}

/* Does the variable have the value of instruction def wherever that is read?
   It does right after def, or after the store if there is one. Search
   backwards along every path from each read. */
static int var_keeps_value(int def, int store, LLVMValueRef var)
{
    int r, p, b, k, n;

    visit++;
    for (r = vals[def].first_read; r >= 0; r = reads[r].next) {
        if (!reads[r].on_edge && is_verbatim(vals[reads[r].at].v))
            return FALSE;
        n = 0;
        p = reads[r].at - 1;
        b = vals[reads[r].at].blk;
        for (;;) {
            while (p >= blkinfo[b].first && p != def) {
                if (p != store && changes_var(p, var)) return FALSE;
                p--;
            }
            if (p != def || b != vals[def].blk)
                for (k = blkinfo[b].first_pred; k >= 0; k = preds[k].next)
                    if (visited[preds[k].blk] != visit) {
                        visited[preds[k].blk] = visit;
                        worklist[n++] = preds[k].blk;
                    }
            if (n == 0) break;
            b = worklist[--n];
            p = blkinfo[b].last;
        }
    }
    return TRUE;
}

/* Can instruction def put its result in the variable, where the store puts it
   later? Only if nothing in between can tell the difference. */
static int can_store_directly(int def, int store, LLVMValueRef var)
{
    int p, r;
    valinfo *vi = &vals[def];

    if (vi->kind != VK_SLOT || vi->early || vi->blk != vals[store].blk
        || def >= store || LLVMIsAPHINode(vi->v) || LLVMIsALoadInst(vi->v)
        || is_verbatim(vi->v))
        return FALSE;
    for (p = def + 1; p <= store; p++) {
        if (p < store && (vals[p].effects || vals[p].var == var))
            return FALSE;
        for (r = reads_at[p]; r >= 0; r = reads[r].next_here) {
            int q = reads[r].node - n_params;
            if (!reads[r].on_edge && q >= 0 && vals[q].kind == VK_GLOBAL
                && vals[q].var == var)
                return FALSE;
        }
    }
    return var_keeps_value(def, store, var);
}

static void global_pass(void)
{
    int p;
    for (p = 0; p < n_vals; p++)
        if (LLVMIsALoadInst(vals[p].v) && var_keeps_value(p, -1, vals[p].var)) {
            vals[p].kind = VK_GLOBAL;
            vals[p].omit = TRUE;
        }
    for (p = 0; p < n_vals; p++) {
        valinfo *vi;
        if (!LLVMIsAStoreInst(vals[p].v)) continue;
        vi = underlying(LLVMGetOperand(vals[p].v, 0));
        if (vi && can_store_directly((int)(vi - vals), p, vals[p].var)) {
            vi->kind = VK_GLOBAL;
            vi->var = vals[p].var;
            vals[p].omit = TRUE;
        }
    }
}

/* ------------------------------------------------------------------------- */
/*   Phase A, pass 5: values which can be passed on the VM stack             */
/*                                                                           */
/*   A value which is read once, later in the same block, can be pushed by   */
/*   the instruction computing it and popped by the one reading it. Then it  */
/*   needs no room in the frame, and none at all once it is used. It takes   */
/*   as many instructions as a slot does, or fewer if the value is wanted on */
/*   the stack anyway.                                                       */
/*                                                                           */
/*   Whatever is pushed later has to be popped earlier, and nothing else may */
/*   use the stack in between. Calls are no problem: they take away just the */
/*   arguments pushed for them, and leave alone what is below.               */
/* ------------------------------------------------------------------------- */

/* Does the instruction write its result exactly once, whatever happens? */
static int writes_once(const valinfo *vi)
{
    if (vi->early) return FALSE;
    if (int_width(vi->v) == 1 && value_by_testing(vi->v)) return FALSE;
    if (LLVMIsACallInst(vi->v))
        return vi->op.kind != DK_NONE && vi->op.kind != DK_VERBATIM
            && vi->op.kind != DK_CATCHTOK;
    return !LLVMIsAPHINode(vi->v) && !LLVMIsASelectInst(vi->v);
}

/* The operands an instruction reads exactly once whatever happens, in order.
   Those from first_arg on are not read, but have to be on the stack. */
typedef struct popinfo_s {
    LLVMValueRef v[2], call;    /* the operands, unless it is a call        */
    int count, first_arg;
    valinfo *swappable;         /* can set swap here for the other order    */
} popinfo;

static void pops_one(popinfo *pi, LLVMValueRef v)
{
    pi->v[0] = v;
    pi->count = pi->first_arg = 1;
}

static void pops_two(popinfo *pi, LLVMValueRef in, int swappable)
{
    pi->v[0] = LLVMGetOperand(in, 0);
    pi->v[1] = LLVMGetOperand(in, 1);
    pi->count = pi->first_arg = 2;
    if (swappable) pi->swappable = lookup(in);
}

/* The part of a condition which is tested first is the only one certain to be
   tested. root is set if v is not fused, but is being tested regardless. */
static void pops_condition(popinfo *pi, LLVMValueRef v, int root)
{
    LLVMValueRef x, y, z;
    int not_x;
    while (LLVMIsAInstruction(v) && (root || is_fused(v))) {
        if (LLVMIsAICmpInst(v)) {
            pops_two(pi, v, TRUE);
            return;
        }
        if (condition_parts(v, &x, &not_x, &y, &z) == COND_LEAF) return;
        v = x;
        root = FALSE;
    }
    pops_one(pi, v);
}

static popinfo find_pops(LLVMValueRef in)
{
    popinfo pi;
    valinfo *vi = lookup(in);
    LLVMOpcode opc = LLVMGetInstructionOpcode(in);

    memset(&pi, 0, sizeof(pi));
    if (vi->kind == VK_FUSED || vi->kind == VK_ALIAS || vi->omit) return pi;
    if (has_place(vi) && int_width(in) == 1 && value_by_testing(in)) {
        pops_condition(&pi, in, TRUE);
        return pi;
    }
    switch (opc) {
    case LLVMAdd: case LLVMMul: case LLVMAnd: case LLVMOr: case LLVMXor:
        pops_two(&pi, in, TRUE);
        break;
    case LLVMSub: case LLVMSDiv: case LLVMSRem:
    case LLVMShl: case LLVMLShr: case LLVMAShr:
        pops_two(&pi, in, FALSE);
        break;
    case LLVMZExt: case LLVMSExt:
        {   LLVMValueRef src = LLVMGetOperand(in, 0);
            pops_one(&pi, int_width(src) == 1 ? src : LLVMGetOperand(src, 0));
        }
        break;
    case LLVMTrunc:
        if (int_width(in) == 1) pops_one(&pi, LLVMGetOperand(in, 0));
        break;
    case LLVMStore:
    case LLVMRet:
        pops_one(&pi, LLVMGetOperand(in, 0));
        break;
    case LLVMSelect:
        pops_condition(&pi, LLVMGetOperand(in, 0), FALSE);
        break;
    case LLVMBr:
        if (!LLVMIsConditional(in)) {
            LLVMBasicBlockRef succ = LLVMGetSuccessor(in, 0);
            if (block_info(succ)->ret_only)
                pops_one(&pi, edge_return_value(blkinfo[vi->blk].bb, succ));
        }
        else if (LLVMGetSuccessor(in, 0) != LLVMGetSuccessor(in, 1))
            pops_condition(&pi, LLVMGetCondition(in), FALSE);
        break;
    case LLVMSwitch:
        if (LLVMGetNumSuccessors(in) == 2)
            pops_one(&pi, LLVMGetOperand(in, 0));
        break;
    case LLVMCall:
        if (vi->op.kind == DK_DEREF_STORE)
            pops_one(&pi, LLVMGetOperand(in, 1));
        else if (vi->op.kind == DK_STKPUSH) {
            pops_one(&pi, LLVMGetOperand(in, 0));
            pi.first_arg = 0;
        }
        else if (vi->op.kind == DK_OPCODE) {
            pi.call = in;
            pi.count = (int)LLVMGetNumArgOperands(in);
            pi.first_arg = vi->op.n_args;
        }
        break;
    default:
        break;
    }
    return pi;
}

/* Can the value of def be on the stack until instruction user? Users are gone
   through in order, so any value already there is popped by then. */
static int stack_is_free(int def, int user)
{
    int p;
    for (p = def + 1; p < user; p++)
        if (vals[p].uses_stack || vals[p].lowest < def) return FALSE;
    return TRUE;
}

/* The instruction computing an operand of user, if it could push it. */
static int pushable(LLVMValueRef v, int user)
{
    valinfo *vi = LLVMIsAInstruction(v) ? underlying(v) : NULL;
    if (!vi || vi->kind != VK_SLOT || vi->blk != vals[user].blk
        || vi - vals >= user || vi->first_read < 0
        || reads[vi->first_read].next >= 0 || !writes_once(vi))
        return -1;
    return (int)(vi - vals);
}

static void pass_on_stack(int def, int user)
{
    vals[def].kind = VK_STACK;
    if (def < vals[user].lowest) vals[user].lowest = def;
}

static void stack_pass(void)
{
    int p, k, def, above;
    for (p = 0; p < n_vals; p++) {
        popinfo pi = find_pops(vals[p].v);
        if (pi.swappable) {
            /* Whichever is computed last is the first operand. */
            int x = pushable(pi.v[0], p), y = pushable(pi.v[1], p);
            int last = x > y ? x : y, first = x > y ? y : x;
            if (last >= 0 && stack_is_free(last, p)) pass_on_stack(last, p);
            if (first >= 0 && stack_is_free(first, p)) pass_on_stack(first, p);
            pi.swappable->swap = x >= 0 && y > x && vals[x].kind == VK_STACK
                && vals[y].kind == VK_STACK;
            continue;
        }
        /* The last operand is lowest on the stack. The arguments which a call
           wants there have to be complete up to the last one pushed early,
           because the others are only pushed by the call itself. */
        above = -1;
        for (k = pi.count - 1; k >= 0; k--) {
            def = pushable(pi.call ? LLVMGetOperand(pi.call, (unsigned)k)
                : pi.v[k], p);
            if (def > above && stack_is_free(def, p)) {
                pass_on_stack(def, p);
                above = def;
            }
            else if (k >= pi.first_arg) break;
        }
    }
}

/* ------------------------------------------------------------------------- */
/*   Phase A, pass 6: liveness and slot assignment                           */
/*                                                                           */
/*   Positions count up through the routine in layout order. An instruction  */
/*   reads its operands at an even position, vals[].pos, and writes its      */
/*   result at the odd one after it. So the result can go where an operand   */
/*   was, if that was the last time it was read. Phis are written at the     */
/*   start of their block, which has a position of its own.                  */
/*                                                                           */
/*   A node is live over a set of ranges. Nodes sharing a slot form a class, */
/*   whose ranges are kept together, sorted.                                 */
/* ------------------------------------------------------------------------- */

typedef struct liverange_s { int from, to; } liverange;     /* inclusive */

typedef struct nodeinfo_s {
    liverange *ranges;
    int n_ranges, ranges_cap;
    int parent;             /* another node of the class, or itself         */
    int slot;               /* if already decided, or otherwise 0           */
} nodeinfo;

static nodeinfo *nodes;     /* parameters, vals[], then scratch slots       */
static int n_nodes, n_positions;

static void add_range(int node, int from, int to)
{
    nodeinfo *n = &nodes[node];
    n->ranges = grow_list(n->ranges, &n->ranges_cap, n->n_ranges + 1,
        sizeof(liverange));
    n->ranges[n->n_ranges].from = from;
    n->ranges[n->n_ranges++].to = to;
}

static int compare_ranges(const void *a, const void *b)
{   return ((const liverange *)a)->from - ((const liverange *)b)->from;
}

/* Sort the ranges, and join those which touch. */
static void tidy_ranges(nodeinfo *n)
{
    int i, count = 0;
    if (n->n_ranges < 2) return;
    qsort(n->ranges, (size_t)n->n_ranges, sizeof(liverange), compare_ranges);
    for (i = 1; i < n->n_ranges; i++) {
        if (n->ranges[i].from <= n->ranges[count].to + 1) {
            if (n->ranges[i].to > n->ranges[count].to)
                n->ranges[count].to = n->ranges[i].to;
        }
        else n->ranges[++count] = n->ranges[i];
    }
    n->n_ranges = count + 1;
}

/* Find where a node is live, given where it is defined and its reads. */
static void find_live(int node, int def_blk, int def_pos, int first_read)
{
    int r, b, k, n = 0;

    visit++;
    add_range(node, def_pos, def_pos);
    for (r = first_read; r >= 0; r = reads[r].next) {
        int pos = vals[reads[r].at].pos;
        b = vals[reads[r].at].blk;
        if (b == def_blk) {
            add_range(node, def_pos, pos);
            continue;
        }
        add_range(node, blkinfo[b].start_pos, pos);
        for (;;) {
            /* Live at the start of b, so at the end of each predecessor. */
            for (k = blkinfo[b].first_pred; k >= 0; k = preds[k].next) {
                int from = preds[k].blk;
                if (visited[from] == visit) continue;
                visited[from] = visit;
                if (from == def_blk)
                    add_range(node, def_pos, blkinfo[from].end_pos);
                else {
                    add_range(node, blkinfo[from].start_pos,
                        blkinfo[from].end_pos);
                    worklist[n++] = from;
                }
            }
            if (n == 0) break;
            b = worklist[--n];
        }
    }
    tidy_ranges(&nodes[node]);
}

static int find_class(int node)
{
    while (nodes[node].parent != node) {
        nodes[node].parent = nodes[nodes[node].parent].parent;
        node = nodes[node].parent;
    }
    return node;
}

/* A throw goes back to just after the @catch, from anywhere: control can leave
   any call that way, and need not come back. So whatever is live at a @catch
   is needed for as long as the routine runs. So is the slot which the token is
   put in, because that is where the throw puts its value. */
static void extend_over_throws(void)
{
    int p, i, k;
    for (p = 0; p < n_vals; p++) {
        if (vals[p].op.kind != DK_CATCHFLAG) continue;
        for (i = 0; i < n_nodes; i++)
            for (k = 0; k < nodes[i].n_ranges; k++)
                if (nodes[i].ranges[k].from <= vals[p].pos
                    && nodes[i].ranges[k].to >= vals[p].pos) {
                    nodes[i].ranges[0].from = 0;
                    nodes[i].ranges[0].to = n_positions - 1;
                    nodes[i].n_ranges = 1;
                }
    }
}

/* Put two nodes in one class, unless they are ever live together. */
static void try_share(int a, int b)
{
    nodeinfo *na, *nb;
    int i, j;
    a = find_class(a); b = find_class(b);
    if (a == b) return;
    na = &nodes[a]; nb = &nodes[b];
    if (na->slot && nb->slot) return;
    for (i = j = 0; i < na->n_ranges && j < nb->n_ranges; ) {
        if (na->ranges[i].to < nb->ranges[j].from) i++;
        else if (nb->ranges[j].to < na->ranges[i].from) j++;
        else return;
    }
    for (j = 0; j < nb->n_ranges; j++)
        add_range(a, nb->ranges[j].from, nb->ranges[j].to);
    tidy_ranges(na);
    if (nb->slot) na->slot = nb->slot;
    nb->parent = a;
}

/* The node behind a value, or -1 if it does not need a slot. */
static int node_of(LLVMValueRef v)
{
    valinfo *vi = NULL;
    while (LLVMIsAInstruction(v)) {
        vi = lookup(v);
        if (vi->kind != VK_ALIAS) break;
        v = vi->alias_to;
    }
    if (LLVMIsAArgument(v)) return param_index(v);
    return LLVMIsAInstruction(v) && vi->kind == VK_SLOT
        ? n_params + (int)(vi - vals) : -1;
}

/* Which slots are taken when, as a set of positions for each slot. */
static uint64_t **taken;
static int taken_cap;

static int slot_is_free(int slot, const nodeinfo *n)
{
    int i, w;
    for (i = 0; i < n->n_ranges; i++) {
        int from = n->ranges[i].from, to = n->ranges[i].to;
        for (w = from / 64; w <= to / 64; w++) {
            uint64_t mask = ~(uint64_t)0;
            if (w == from / 64) mask &= ~(uint64_t)0 << (from % 64);
            if (w == to / 64) mask &= ~(uint64_t)0 >> (63 - to % 64);
            if (taken[slot][w] & mask) return FALSE;
        }
    }
    return TRUE;
}

static void take_slot(int slot, const nodeinfo *n)
{
    int i, p;
    for (i = 0; i < n->n_ranges; i++)
        for (p = n->ranges[i].from; p <= n->ranges[i].to; p++)
            taken[slot][p / 64] |= (uint64_t)1 << (p % 64);
}

static void new_slot(void)
{
    taken = grow_list(taken, &taken_cap, next_slot + 1, sizeof(*taken));
    taken[next_slot] = calloc((size_t)n_positions / 64 + 1, sizeof(uint64_t));
    if (!taken[next_slot])
        fatalerror("Out of memory assigning local slots");
    next_slot++;
}

static int compare_nodes(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    int d = nodes[x].ranges[0].from - nodes[y].ranges[0].from;
    return d ? d : x - y;
}

static void assign_slots(void)
{
    int b, p, i, k, pass, n_order = 0, n_scratch = 0;
    int *order;

    n_positions = 0;
    for (b = 0; b < n_blocks; b++) {
        blkinfo[b].start_pos = n_positions;
        n_positions += 2;
        for (p = blkinfo[b].first; p <= blkinfo[b].last; p++) {
            vals[p].pos = LLVMIsAPHINode(vals[p].v)
                ? blkinfo[b].start_pos : n_positions;
            n_positions += 2;
            if (vals[p].needs_scratch) n_scratch++;
        }
        blkinfo[b].end_pos = n_positions - 1;
    }

    n_nodes = n_params + n_vals + n_scratch;
    nodes = my_calloc(sizeof(nodeinfo), n_nodes + 1, "llvm lower nodes");
    order = my_calloc(sizeof(int), n_nodes + 1, "llvm lower node order");
    for (i = 0; i < n_nodes; i++) nodes[i].parent = i;

    for (i = 0; i < n_params; i++) {
        nodes[i].slot = i + 1;
        if (param_reads[i] >= 0) find_live(i, 0, 0, param_reads[i]);
    }
    k = n_params + n_vals;
    for (p = 0; p < n_vals; p++) {
        valinfo *vi = &vals[p];
        if (vi->needs_scratch)
            add_range(k++, vi->pos, vi->pos + 1);
        if (vi->kind != VK_SLOT || blkinfo[vi->blk].ret_only) continue;
        find_live(n_params + p, vi->blk,
            LLVMIsAPHINode(vi->v) || vi->early ? vi->pos : vi->pos + 1,
            vi->first_read);
    }

    if (has_catch) extend_over_throws();

    /* Save copies by sharing slots. When there is a choice, the edge back to
       the start of a loop matters most. */
    for (pass = 0; pass < 2; pass++)
        for (p = 0; p < n_vals; p++) {
            LLVMValueRef in = vals[p].v;
            if (vals[p].kind != VK_SLOT || blkinfo[vals[p].blk].ret_only)
                continue;
            if (LLVMIsAPHINode(in)) {
                int n = (int)LLVMCountIncoming(in);
                for (i = 0; i < n; i++) {
                    int from = (int)(block_info(LLVMGetIncomingBlock(in,
                        (unsigned)i)) - blkinfo);
                    int src = node_of(LLVMGetIncomingValue(in, (unsigned)i));
                    if (src >= 0 && (from >= vals[p].blk) == (pass == 0))
                        try_share(n_params + p, src);
                }
            }
            else if (LLVMIsASelectInst(in) && pass == 1) {
                for (i = 1; i <= 2; i++) {
                    int src = node_of(LLVMGetOperand(in, (unsigned)i));
                    if (src >= 0) try_share(n_params + p, src);
                }
            }
        }

    /* Parameters keep their slots. The rest get the first which is free. */
    next_slot = 0;
    for (i = 0; i <= n_params; i++) new_slot();
    n_slots = has_homes || has_raw_code ? n_params : 0;
    for (i = 0; i < n_nodes; i++) {
        if (nodes[i].parent != i || nodes[i].n_ranges == 0) continue;
        if (nodes[i].slot) {
            take_slot(nodes[i].slot, &nodes[i]);
            if (nodes[i].slot > n_slots) n_slots = nodes[i].slot;
        }
        else order[n_order++] = i;
    }
    qsort(order, (size_t)n_order, sizeof(int), compare_nodes);
    for (i = 0; i < n_order; i++) {
        nodeinfo *n = &nodes[order[i]];
        int slot = has_homes ? n_params + 1 : 1;
        while (slot < next_slot && !slot_is_free(slot, n)) slot++;
        if (slot == next_slot) new_slot();
        take_slot(slot, n);
        n->slot = slot;
        if (slot > n_slots) n_slots = slot;
    }

    k = n_params + n_vals;
    for (p = 0; p < n_vals; p++) {
        if (vals[p].kind == VK_SLOT)
            vals[p].slot = nodes[find_class(n_params + p)].slot;
        if (vals[p].needs_scratch)
            vals[p].scratch = nodes[find_class(k++)].slot;
    }
    if (n_slots > MAX_LOWER_SLOTS)
        lfail("too many local slots");

    for (i = 0; i < next_slot; i++) free(taken[i]);
    for (i = 0; i < n_nodes; i++) free(nodes[i].ranges);
    my_free(&nodes, "llvm lower nodes");
    my_free(&order, "llvm lower node order");
}

/* ------------------------------------------------------------------------- */
/*   Phase B: emission                                                       */
/* ------------------------------------------------------------------------- */

static assembly_operand mkop(int type, int32 value)
{
    assembly_operand o;
    o.type = type;
    o.value = value;
    o.marker = 0;
    o.symindex = -1;
    return o;
}

static assembly_operand slot_op(int slot)
{   return mkop(LOCALVAR_OT, slot);
}

static assembly_operand stack_op(void)
{   return mkop(LOCALVAR_OT, 0);
}

static assembly_operand const_op(int32 v)
{
    assembly_operand o = mkop(CONSTANT_OT, 0);
    set_constant_otv(&o, v);
    return o;
}

/* An Inform variable, as an operand. */
static assembly_operand global_op(LLVMValueRef ptr)
{
    int index = 0;
    if (llvm_dialect_variable(ptr, &index) == DV_LOCAL)
        return mkop(LOCALVAR_OT, index);
    return mkop(GLOBALVAR_OT, MAX_LOCAL_VARIABLES + index);
}

/* Where a value lives. */
static assembly_operand place_op(const valinfo *vi)
{   return vi->kind == VK_GLOBAL ? global_op(vi->var)
        : vi->kind == VK_STACK ? stack_op() : slot_op(vi->slot);
}

static int same_place(assembly_operand a, assembly_operand b)
{
    return a.type == b.type && a.value == b.value
        && (a.type == LOCALVAR_OT || a.type == GLOBALVAR_OT);
}

/* Turn an SSA value into an assembly_operand at a use site. */
static assembly_operand resolve(LLVMValueRef v)
{
    valinfo *vi;
    int32 marker, value, symindex;
    int pi;

    if (LLVMIsAConstantInt(v)) {
        int w = int_width(v);
        int32 val = const_int_value(v);
        if (w == 1) val &= 1;
        return const_op(val);
    }
    if (LLVMIsAGlobalVariable(v))
        return global_op(v);
    if (llvm_dialect_symbol(v, &marker, &value, &symindex)) {
        assembly_operand o;
        /* An internal-routine address (IROUTINE_MV) is deferred through the
           routine symbol's own value rather than baked here, so end-of-pass
           address assignment can set it after this operand is emitted:
           emit SYMBOL_MV carrying the symbol index, exactly as the front
           end does for replaced routines. Final backpatch reads
           symbols[symindex].value and applies its IROUTINE_MV marker.
           Veneer refs (VROUTINE_MV) resolve from veneer_routine_address[]
           at end of pass, and anything without a symbol stays as-is. */
        if (marker == IROUTINE_MV && symindex >= 0) {
            o = mkop(CONSTANT_OT, symindex);
            o.marker = SYMBOL_MV;
        } else {
            o = mkop(CONSTANT_OT, value);
            o.marker = marker;
        }
        o.symindex = symindex;
        return o;
    }
    pi = LLVMIsAArgument(v) ? param_index(v) : -1;
    if (pi >= 0)
        return slot_op(pi + 1);

    vi = underlying(v);
    if (!vi) {
        /* An alias of a constant. */
        vi = lookup(v);
        while (vi && vi->kind == VK_ALIAS) {
            v = vi->alias_to;
            vi = lookup(v);
        }
        if (!LLVMIsAInstruction(v)) return resolve(v);
    }
    if (!vi || !has_place(vi)) {
        lfail("operand with no representation");
        return const_op(0);
    }
    return place_op(vi);
}

static void genop_full(int internal_number, int count,
    const assembly_operand *ops, int custom_valid, int32 custom_code,
    int custom_flags)
{
    llvm_lowered_event *event;
    if (count < 0 || count > 8) {
        lfail("emitted operand count exceeds encoder limit");
        return;
    }
    event = lowered_append(LLVM_LOWER_EVENT_INSTRUCTION);
    assembly_instruction *ai = &event->ai;
    int i;
    ai->internal_number = internal_number;
    ai->operand_count = count;
    ai->text = NULL;
    for (i = 0; i < count; i++)
        ai->operand[i] = ops[i];
    event->custom_valid = custom_valid;
    event->custom_code = custom_code;
    event->custom_flags = custom_flags;
    event->custom_no = count;
    event->source_point = cur_source_point;
    last_emit_noreturn =
        ((custom_valid ? custom_flags : glulx_opcode_flags(internal_number))
            & OPFLAG_RETURNS) != 0;
}

static void genop(int internal_number, int count,
    const assembly_operand *ops)
{
    genop_full(internal_number, count, ops, FALSE, 0, 0);
}

static void genop_custom(int count, const assembly_operand *ops,
    int32 code, int flags)
{
    genop_full(-1, count, ops, TRUE, code, flags);
}

static void gen1(int op, assembly_operand a)
{   genop(op, 1, &a);
}
static void gen2(int op, assembly_operand a, assembly_operand b)
{   assembly_operand ops[2];
    ops[0] = a; ops[1] = b;
    genop(op, 2, ops);
}
static void gen3(int op, assembly_operand a, assembly_operand b,
    assembly_operand c)
{   assembly_operand ops[3];
    ops[0] = a; ops[1] = b; ops[2] = c;
    genop(op, 3, ops);
}

static assembly_operand branch_op(int label)
{
    assembly_operand o = mkop(CONSTANT_OT, label);
    o.marker = BRANCH_MV;
    return o;
}

static void gen_jump(int label)
{   gen1(jump_gc, branch_op(label));
}
static void gen_branch1(int op, assembly_operand a, int label)
{   gen2(op, a, branch_op(label));
}
static void gen_branch2(int op, assembly_operand a, assembly_operand b,
    int label)
{   gen3(op, a, b, branch_op(label));
}

static void gen_label(int n)
{
    llvm_lowered_event *event = lowered_append(LLVM_LOWER_EVENT_LABEL);
    event->label = n;
    last_emit_noreturn = FALSE;
}

static void gen_copy(assembly_operand src, assembly_operand dst)
{
    if (same_place(src, dst)) return;
    gen2(copy_gc, src, dst);
}

/* Map an icmp predicate to the Glulx conditional branch taken when the
   predicate holds. */
static int pred_branch_opcode(LLVMIntPredicate p)
{
    switch (p) {
    case LLVMIntEQ:  return jeq_gc;
    case LLVMIntNE:  return jne_gc;
    case LLVMIntSLT: return jlt_gc;
    case LLVMIntSLE: return jle_gc;
    case LLVMIntSGT: return jgt_gc;
    case LLVMIntSGE: return jge_gc;
    case LLVMIntULT: return jltu_gc;
    case LLVMIntULE: return jleu_gc;
    case LLVMIntUGT: return jgtu_gc;
    case LLVMIntUGE: return jgeu_gc;
    default:
        lfail("unknown icmp predicate");
        return jeq_gc;
    }
}

static LLVMIntPredicate inverse_predicate(LLVMIntPredicate p)
{
    switch (p) {
    case LLVMIntEQ:  return LLVMIntNE;
    case LLVMIntNE:  return LLVMIntEQ;
    case LLVMIntSLT: return LLVMIntSGE;
    case LLVMIntSGE: return LLVMIntSLT;
    case LLVMIntSGT: return LLVMIntSLE;
    case LLVMIntSLE: return LLVMIntSGT;
    case LLVMIntULT: return LLVMIntUGE;
    case LLVMIntUGE: return LLVMIntULT;
    case LLVMIntUGT: return LLVMIntULE;
    case LLVMIntULE: return LLVMIntUGT;
    default:         return p;
    }
}

/* The predicate with the same answer when the operands change places. */
static LLVMIntPredicate swapped_predicate(LLVMIntPredicate p)
{
    switch (p) {
    case LLVMIntSLT: return LLVMIntSGT;
    case LLVMIntSGT: return LLVMIntSLT;
    case LLVMIntSLE: return LLVMIntSGE;
    case LLVMIntSGE: return LLVMIntSLE;
    case LLVMIntULT: return LLVMIntUGT;
    case LLVMIntUGT: return LLVMIntULT;
    case LLVMIntULE: return LLVMIntUGE;
    case LLVMIntUGE: return LLVMIntULE;
    default:         return p;
    }
}

/* Emit "branch to <label> if <cond> is true", or false if inverted. Otherwise
   control goes on after it, or to <other> if that is not 0: the caller is
   about to emit a jump there, which can be skipped if the answer is known
   early. cond is an i1 value. */
static void gen_cond_branch(LLVMValueRef cond, int label, int invert,
    int other)
{
    LLVMValueRef x, y, z;
    int not_x, skip, end;
    unsigned i;
    condop op;

    if (LLVMIsAConstantInt(cond)) {
        if (is_bool_const(cond, invert ? 0 : 1)) gen_jump(label);
        return;
    }
    if (!is_fused(cond)) {
        gen_branch1(invert ? jz_gc : jnz_gc, resolve(cond), label);
        return;
    }
    if (LLVMIsAICmpInst(cond)) {
        LLVMIntPredicate p = LLVMGetICmpPredicate(cond);
        if (invert) p = inverse_predicate(p);
        i = lookup(cond)->swap ? 1 : 0;
        if (i) p = swapped_predicate(p);
        gen_branch2(pred_branch_opcode(p),
            resolve(LLVMGetOperand(cond, i)),
            resolve(LLVMGetOperand(cond, 1 - i)),
            label);
        return;
    }
    op = condition_parts(cond, &x, &not_x, &y, &z);
    if (op == COND_NOT) {
        gen_cond_branch(x, label, !invert, other);
        return;
    }
    skip = other ? other : lower_alloc_label();
    if (op == COND_SELECT) {
        end = lower_alloc_label();
        gen_cond_branch(x, end, TRUE, 0);
        gen_cond_branch(y, label, invert, skip);
        gen_jump(skip);
        gen_label(end);
        gen_cond_branch(z, label, invert, other);
    }
    else {
        /* Either part can settle it: if x does, y need not be tested. */
        int to_label = (op == COND_OR) ? !invert : invert;
        int if_false = (op == COND_AND);
        if (not_x) if_false = !if_false;
        gen_cond_branch(x, to_label ? label : skip, if_false, 0);
        gen_cond_branch(y, label, invert, other);
    }
    if (!other) gen_label(skip);
}

/* What a block which only returns does so with, coming from pred. */
static LLVMValueRef edge_return_value(LLVMBasicBlockRef pred,
    LLVMBasicBlockRef succ)
{
    LLVMValueRef v = LLVMGetOperand(LLVMGetBasicBlockTerminator(succ), 0);
    valinfo *vi = lookup(v);
    while (vi && vi->kind == VK_ALIAS) {
        v = vi->alias_to;
        vi = lookup(v);
    }
    if (LLVMIsAPHINode(v) && LLVMGetInstructionParent(v) == succ)
        return incoming_for(v, pred);
    return v;
}

/* A checked address often arrives at a join as a phi, immediately used
   by one array load. Replace each incoming copy with that load. Require
   a copy on every edge so this never introduces a branch stub. The load
   stays after the branch, and no other phi needs a parallel assignment. */
static void fold_address_copies(void)
{
    int b, k;
    for (b = 1; b < n_blocks; b++) {
        blockinfo *bb = &blkinfo[b];
        valinfo *phi = &vals[bb->first], *load = phi + 1;
        if (!LLVMIsAPHINode(phi->v) || only_user(phi->v) != load->v
            || load->op.kind != DK_OPCODE || !has_place(load))
            continue;
        switch (load->op.opnum) {
        case aload_gc: case aloads_gc: case aloadb_gc: case aloadbit_gc:
            break;
        default:
            continue;
        }
        if (LLVMGetOperand(load->v, 0) != phi->v
            || !LLVMIsAConstantInt(LLVMGetOperand(load->v, 1)))
            continue;
        for (k = bb->first_pred; k >= 0; k = preds[k].next) {
            LLVMValueRef src = incoming_for(phi->v, blkinfo[preds[k].blk].bb);
            if (same_place(resolve(src), place_op(phi))) break;
        }
        if (k >= 0) continue;
        if (load->kind == VK_STACK) {
            /* Never carry a stack value over an edge. If only the terminator
               remains, the address slot is free through its final read. */
            int p = bb->first + 2;
            while (p < bb->last && vals[p].kind == VK_FUSED) p++;
            if (p != bb->last) continue;
            load->kind = VK_SLOT;
            load->slot = phi->slot;
        }
        bb->edge_load = load;
        load->omit = TRUE;
    }
}

/* The copies that give the phis of succ their values, on the edge from pred. */
typedef struct edge_copy_s { assembly_operand src, dst; } edge_copy;
static edge_copy *edge_copies;
static int edge_copies_cap;

static int collect_edge_copies(LLVMBasicBlockRef pred, LLVMBasicBlockRef succ)
{
    LLVMValueRef phi;
    int n = 0;
    for (phi = LLVMGetFirstInstruction(succ); phi && LLVMIsAPHINode(phi);
         phi = LLVMGetNextInstruction(phi)) {
        valinfo *vi = lookup(phi);
        assembly_operand src;
        if (vi->first_read < 0) continue;
        src = resolve(incoming_for(phi, pred));
        if (same_place(src, place_op(vi))) continue;
        edge_copies = grow_list(edge_copies, &edge_copies_cap, n + 1,
            sizeof(*edge_copies));
        edge_copies[n].src = src;
        edge_copies[n++].dst = place_op(vi);
    }
    return n;
}

/* The copies happen all at once, so each has to wait until no other needs the
   old value of its destination. If they all wait, they go round in a circle:
   put one of the old values on the stack to break it. */
static void emit_edge_copies(LLVMBasicBlockRef pred, LLVMBasicBlockRef succ)
{
    int n = collect_edge_copies(pred, succ);
    int i, j;
    valinfo *load = block_info(succ)->edge_load;
    if (load) {
        int saved = cur_source_point;
        if (n != 1) {
            lfail("expected one address copy for edge load");
            return;
        }
        if (debugfile_switch) cur_source_point = source_point_of(load->v);
        gen3(load->op.opnum, edge_copies[0].src,
            resolve(LLVMGetOperand(load->v, 1)), place_op(load));
        cur_source_point = saved;
        return;
    }

    while (n > 0) {
        for (i = 0; i < n; i++) {
            for (j = 0; j < n; j++)
                if (j != i && same_place(edge_copies[j].src,
                        edge_copies[i].dst))
                    break;
            if (j == n) break;
        }
        if (i < n) {
            gen_copy(edge_copies[i].src, edge_copies[i].dst);
            n--;
            memmove(&edge_copies[i], &edge_copies[i + 1],
                (size_t)(n - i) * sizeof(*edge_copies));
            continue;
        }
        gen_copy(edge_copies[0].dst, stack_op());
        for (j = 1; j < n; j++)
            if (same_place(edge_copies[j].src, edge_copies[0].dst))
                edge_copies[j].src = stack_op();
    }
}

/* ---- individual instruction emission ------------------------------------ */

/* Does testing this i1 value read the given place? */
static int condition_reads(LLVMValueRef cond, assembly_operand place)
{
    int i, n;
    if (!is_fused(cond))
        return !LLVMIsConstant(cond) && same_place(resolve(cond), place);
    n = LLVMGetNumOperands(cond);
    for (i = 0; i < n; i++)
        if (condition_reads(LLVMGetOperand(cond, (unsigned)i), place))
            return TRUE;
    return FALSE;
}

/* Turn a condition into a 0 or 1. The instruction is not fused itself, but its
   operands may be. */
static void emit_condition_value(LLVMValueRef in, valinfo *vi)
{
    assembly_operand dst = place_op(vi);
    int done = lower_alloc_label();
    valkind kind = vi->kind;

    vi->kind = VK_FUSED;
    if (condition_reads(in, dst)) {
        int holds = lower_alloc_label();
        gen_cond_branch(in, holds, FALSE, 0);
        gen_copy(const_op(0), dst);
        gen_jump(done);
        gen_label(holds);
        gen_copy(const_op(1), dst);
    }
    else {
        gen_copy(const_op(1), dst);
        gen_cond_branch(in, done, FALSE, 0);
        gen_copy(const_op(0), dst);
    }
    gen_label(done);
    vi->kind = kind;
}

static void emit_select(LLVMValueRef in, valinfo *vi)
{
    LLVMValueRef cond = LLVMGetOperand(in, 0);
    assembly_operand x = resolve(LLVMGetOperand(in, 1));
    assembly_operand y = resolve(LLVMGetOperand(in, 2));
    assembly_operand dst = place_op(vi);
    int done;

    if (LLVMIsAConstantInt(cond)) {
        gen_copy((const_int_value(cond) & 1) ? x : y, dst);
        return;
    }
    done = lower_alloc_label();
    if (same_place(y, dst)) {
        gen_cond_branch(cond, done, TRUE, 0);
        gen_copy(x, dst);
    }
    else if (same_place(x, dst) || !condition_reads(cond, dst)) {
        gen_copy(x, dst);
        gen_cond_branch(cond, done, FALSE, 0);
        gen_copy(y, dst);
    }
    else {
        int holds = lower_alloc_label();
        gen_cond_branch(cond, holds, FALSE, 0);
        gen_copy(y, dst);
        gen_jump(done);
        gen_label(holds);
        gen_copy(x, dst);
    }
    gen_label(done);
}

/* Unsigned division/remainder by a constant. Glulx only has signed
   division, but for 0 <= a,b < 2^31 it agrees with unsigned, so halve
   first: q0 = ((x >>u 1) / c) << 1 is the true quotient or one less,
   and one unsigned compare of r0 = x - q0*c against c corrects it. */
static void emit_udiv_urem(LLVMValueRef in, valinfo *vi)
{
    int is_div = (LLVMGetInstructionOpcode(in) == LLVMUDiv);
    assembly_operand x = resolve(LLVMGetOperand(in, 0));
    uint32_t c = (uint32_t)LLVMConstIntGetZExtValue(LLVMGetOperand(in, 1));
    assembly_operand cop = const_op((int32)c);
    assembly_operand D = place_op(vi);
    int done;

    if (c == 1) {
        gen_copy(is_div ? x : const_op(0), D);
        return;
    }
    if (c >= 0x80000000u) {
        /* The quotient is 0 or 1; one unsigned compare decides. */
        done = lower_alloc_label();
        if (is_div) {
            gen_copy(const_op(1), D);
            gen_branch2(jgeu_gc, x, cop, done);
            gen_copy(const_op(0), D);
        }
        else {
            gen_copy(x, D);
            gen_branch2(jltu_gc, x, cop, done);
            gen3(sub_gc, x, cop, D);
        }
        gen_label(done);
        return;
    }
    {   assembly_operand T = slot_op(vi->scratch);
        done = lower_alloc_label();
        if (is_div) {
            gen3(ushiftr_gc, x, const_op(1), D);
            gen3(div_gc, D, cop, D);
            gen3(shiftl_gc, D, const_op(1), D);
            gen3(mul_gc, D, cop, T);
            gen3(sub_gc, x, T, T);
            gen_branch2(jltu_gc, T, cop, done);
            gen3(add_gc, D, const_op(1), D);
        }
        else {
            gen3(ushiftr_gc, x, const_op(1), T);
            gen3(div_gc, T, cop, T);
            gen3(shiftl_gc, T, const_op(1), T);
            gen3(mul_gc, T, cop, T);
            gen3(sub_gc, x, T, D);
            gen_branch2(jltu_gc, D, cop, done);
            gen3(sub_gc, D, cop, D);
        }
        gen_label(done);
    }
}

/* DEREFERENCE_OT operand from the address argument of a DK_DEREF. */
static assembly_operand deref_op(LLVMValueRef addr)
{
    assembly_operand o;
    int32 marker, value, symindex;
    if (llvm_dialect_symbol(addr, &marker, &value, &symindex)) {
        o = mkop(DEREFERENCE_OT, value);
        o.marker = marker;
        o.symindex = symindex;
        return o;
    }
    return mkop(DEREFERENCE_OT, const_int_value(addr));
}

static void emit_minmax(LLVMValueRef in, valinfo *vi, const char *name)
{
    assembly_operand a = resolve(LLVMGetOperand(in, 0));
    assembly_operand b = resolve(LLVMGetOperand(in, 1));
    assembly_operand dst = place_op(vi);
    int done = lower_alloc_label();
    int keep_op;

    if (same_place(b, dst)) {
        assembly_operand t = a;
        a = b; b = t;
    }
    if (name_has_prefix(name, "llvm.smax.")) keep_op = jge_gc;
    else if (name_has_prefix(name, "llvm.smin.")) keep_op = jle_gc;
    else if (name_has_prefix(name, "llvm.umax.")) keep_op = jgeu_gc;
    else keep_op = jleu_gc;

    gen_copy(a, dst);
    gen_branch2(keep_op, a, b, done);
    gen_copy(b, dst);
    gen_label(done);
}

/* Funnel shift with a constant count: fshl(a,b,c) is the top word of
   a:b shifted left by c, fshr the bottom word shifted right. */
static void emit_fsh(LLVMValueRef in, valinfo *vi, int left)
{
    assembly_operand a = resolve(LLVMGetOperand(in, 0));
    assembly_operand b = resolve(LLVMGetOperand(in, 1));
    int32 c = (int32)((uint32_t)LLVMConstIntGetZExtValue(
        LLVMGetOperand(in, 2)) & 31);
    assembly_operand D = place_op(vi);

    if (c == 0) {
        gen_copy(left ? a : b, D);
        return;
    }
    {   assembly_operand T = slot_op(vi->scratch);
        if (left) {
            gen3(shiftl_gc, a, const_op(c), D);
            gen3(ushiftr_gc, b, const_op(32 - c), T);
        }
        else {
            gen3(ushiftr_gc, b, const_op(c), D);
            gen3(shiftl_gc, a, const_op(32 - c), T);
        }
        gen3(bitor_gc, D, T, D);
    }
}

static void emit_abs(LLVMValueRef in, valinfo *vi)
{
    assembly_operand x = resolve(LLVMGetOperand(in, 0));
    int done = lower_alloc_label();
    gen_copy(x, place_op(vi));
    gen_branch2(jge_gc, x, const_op(0), done);
    gen2(neg_gc, x, place_op(vi));
    gen_label(done);
}

/* After an instruction which branches to taken: make the value of the call,
   which is whether it did. */
static void emit_taken_flag(valinfo *vi, int taken)
{
    if (has_place(vi)) {
        int done = lower_alloc_label();
        gen_copy(const_op(0), place_op(vi));
        gen_jump(done);
        gen_label(taken);
        gen_copy(const_op(1), place_op(vi));
        gen_label(done);
    }
    else
        gen_label(taken);   /* both outcomes converge at once */
}

/* Make the Glulx instruction which a DK_OPCODE or DK_VERBATIM call stands
   for: each operand as its role says. */
static void emit_opcode_call(LLVMValueRef in, valinfo *vi)
{
    const dialect_op *d = &vi->op;
    int nargs = (int)LLVMGetNumArgOperands(in);
    int count = (int)strlen(d->roles), arg = 0, taken = -1, i;
    assembly_operand ops[DIALECT_MAX_OPERANDS];

    /* Stack args: listed in runtime pop order (the first of them is the top
       of the stack), so push them in reverse to rebuild it, except those
       which are there already. */
    for (i = nargs - 1; i >= d->n_args; i--)
        gen_copy(resolve(LLVMGetOperand(in, (unsigned)i)), stack_op());

    for (i = 0; i < count; i++)
        switch (d->roles[i]) {
        case 'v':
            ops[i] = resolve(LLVMGetOperand(in, (unsigned)arg++));
            break;
        case 'g':
            ops[i] = global_op(LLVMGetOperand(in, (unsigned)arg++));
            break;
        case 'p':
            ops[i] = stack_op();
            break;
        case 'r':
            ops[i] = has_place(vi) ? place_op(vi)
                : mkop(ZEROCONSTANT_OT, 0);     /* discard */
            break;
        case 'b':
            taken = lower_alloc_label();
            ops[i] = branch_op(taken);
            break;
        default:
            lfail("operand role unknown to the lowerer");
            return;
        }
    if (d->opnum < 0)
        genop_custom(count, ops, d->code, d->flags);
    else
        genop(d->opnum, count, ops);
    if (taken >= 0)
        emit_taken_flag(vi, taken);
}

static void emit_instruction(LLVMValueRef in)
{
    valinfo *vi = lookup(in);
    LLVMOpcode opc = LLVMGetInstructionOpcode(in);
    int op;

    if (vi->kind == VK_FUSED || vi->omit) return;
    if (has_place(vi) && int_width(in) == 1 && value_by_testing(in)) {
        emit_condition_value(in, vi);
        return;
    }

    switch (opc) {
    case LLVMAdd:  op = add_gc;     break;
    case LLVMSub:  op = sub_gc;     break;
    case LLVMMul:  op = mul_gc;     break;
    case LLVMSDiv: op = div_gc;     break;
    case LLVMSRem: op = mod_gc;     break;
    case LLVMAnd:  op = bitand_gc;  break;
    case LLVMOr:   op = bitor_gc;   break;
    case LLVMXor:  op = bitxor_gc;  break;
    case LLVMShl:  op = shiftl_gc;  break;
    case LLVMLShr: op = ushiftr_gc; break;
    case LLVMAShr: op = sshiftr_gc; break;

    case LLVMUDiv: case LLVMURem:
        emit_udiv_urem(in, vi);
        return;

    case LLVMSelect:
        emit_select(in, vi);
        return;

    case LLVMPHI:
        return;  /* filled by edge copies */

    case LLVMZExt:
        if (has_place(vi)) {
            /* zext(trunc x): mask x down. */
            LLVMValueRef trunc = LLVMGetOperand(in, 0);
            int sw = int_width(trunc);
            gen3(bitand_gc, resolve(LLVMGetOperand(trunc, 0)),
                const_op(sw == 8 ? 0xff : 0xffff), place_op(vi));
        }
        return;  /* i1: alias */

    case LLVMSExt:
        {   LLVMValueRef src = LLVMGetOperand(in, 0);
            int sw = int_width(src);
            if (sw == 1)
                /* 0/1 -> 0/-1 */
                gen2(neg_gc, resolve(src), place_op(vi));
            else
                /* sext(trunc x): native sign-extend of x's low bits. */
                gen2(sw == 8 ? sexb_gc : sexs_gc,
                    resolve(LLVMGetOperand(src, 0)), place_op(vi));
        }
        return;

    case LLVMTrunc:
        if (int_width(in) == 1)
            gen3(bitand_gc, resolve(LLVMGetOperand(in, 0)), const_op(1),
                place_op(vi));
        return;  /* i8/i16: handled by extending users */

    case LLVMLoad:
        gen_copy(global_op(LLVMGetOperand(in, 0)), place_op(vi));
        return;
    case LLVMStore:
        gen_copy(resolve(LLVMGetOperand(in, 0)),
            global_op(LLVMGetOperand(in, 1)));
        return;

    case LLVMCall:
        {   const char *name = called_fn_name(in);
            switch (vi->op.kind) {
            case DK_NONE:
                break;                  /* an intrinsic: see below */
            case DK_SYM:
                return;
            case DK_DEREF:
                gen_copy(deref_op(LLVMGetOperand(in, 0)),
                    place_op(vi));
                return;
            case DK_DEREF_STORE:
                gen_copy(resolve(LLVMGetOperand(in, 1)),
                    deref_op(LLVMGetOperand(in, 0)));
                return;
            case DK_STKPUSH:
                gen_copy(resolve(LLVMGetOperand(in, 0)), stack_op());
                return;
            case DK_STKPOP:
                gen_copy(stack_op(), (has_place(vi))
                    ? place_op(vi) : zero_operand);
                return;
            case DK_CODEBYTES:
                {   llvm_lowered_event *event =
                        lowered_append(LLVM_LOWER_EVENT_BYTES);
                    event->bytes_index = vi->op.index;
                    last_emit_noreturn = FALSE;
                }
                return;
            case DK_CATCHTOK:
                return;  /* the paired flag emits the catch */
            case DK_CATCHFLAG:
                /* catch <token slot> ?taken, then build the 0/1 taken
                   flag; the throw-resume path falls through the catch
                   with the token slot rewritten to the thrown value. */
                {   assembly_operand ops[2];
                    valinfo *tok = underlying(LLVMGetOperand(in, 0));
                    int taken = lower_alloc_label();
                    if (!tok || tok->kind != VK_SLOT) {
                        lfail("unvalidated catch token");
                        return;
                    }
                    ops[0] = slot_op(tok->slot);
                    ops[1] = branch_op(taken);
                    genop(catch_gc, 2, ops);
                    emit_taken_flag(vi, taken);
                }
                return;
            case DK_OPCODE:
            case DK_VERBATIM:
                emit_opcode_call(in, vi);
                return;
            }
            if (name_has_prefix(name, "llvm.assume")
                || name_has_prefix(name, "llvm.lifetime")
                || name_has_prefix(name, "llvm.dbg")
                || name_has_prefix(name, "llvm.donothing"))
                return;
            if (name_has_prefix(name, "llvm.abs.")) {
                emit_abs(in, vi);
                return;
            }
            if (name_has_prefix(name, "llvm.fshl.")
                || name_has_prefix(name, "llvm.fshr.")) {
                emit_fsh(in, vi, name_has_prefix(name, "llvm.fshl."));
                return;
            }
            emit_minmax(in, vi, name);
        }
        return;

    default:
        lfail("emit of unhandled instruction");
        return;
    }
    gen3(op, resolve(LLVMGetOperand(in, vi->swap ? 1 : 0)),
        resolve(LLVMGetOperand(in, vi->swap ? 0 : 1)), place_op(vi));
}

/* ---- terminator emission ------------------------------------------------ */

/* Code for an edge which could not be put in line, to follow the routine. */
typedef struct stub_s {
    int label;
    LLVMBasicBlockRef pred, succ;
    int source_point;
} stub;
static stub *stubs;
static int n_stubs, stubs_cap;

static int stub_label(LLVMBasicBlockRef pred, LLVMBasicBlockRef succ)
{
    int i;
    for (i = n_stubs - 1; i >= 0 && stubs[i].pred == pred; i--)
        if (stubs[i].succ == succ) return stubs[i].label;
    stubs = grow_list(stubs, &stubs_cap, n_stubs + 1, sizeof(*stubs));
    stubs[n_stubs].label = lower_alloc_label();
    stubs[n_stubs].pred = pred;
    stubs[n_stubs].succ = succ;
    stubs[n_stubs].source_point = cur_source_point;
    return stubs[n_stubs++].label;
}

/* Take an edge: make the copies for the phis and go to succ, falling through
   if it comes next. If all that succ does is return, do that instead. */
static void emit_goto_edge(LLVMBasicBlockRef pred, LLVMBasicBlockRef succ,
    LLVMBasicBlockRef next_bb)
{
    if (block_info(succ)->ret_only) {
        gen1(return_gc, resolve(edge_return_value(pred, succ)));
        return;
    }
    emit_edge_copies(pred, succ);
    if (succ != next_bb)
        gen_jump(block_info(succ)->label);
}

/* If a branch instruction can take this edge by itself, find its target: the
   block, or one of the special targets which return 0 or 1. */
static int edge_branch_target(LLVMBasicBlockRef pred, LLVMBasicBlockRef succ,
    int *target)
{
    if (block_info(succ)->ret_only) {
        assembly_operand v = resolve(edge_return_value(pred, succ));
        if (v.marker || (v.type != ZEROCONSTANT_OT
                && v.type != BYTECONSTANT_OT) || (v.value != 0 && v.value != 1))
            return FALSE;
        *target = v.value ? -4 : -3;
        return TRUE;
    }
    *target = block_info(succ)->label;
    return collect_edge_copies(pred, succ) == 0;
}

/* A two-way branch. One edge has to be taken by the branch instruction, going
   through a stub if it has work to do. The other follows in line. */
typedef struct twoway_s {
    int take_then;                  /* the branch takes the "then" edge     */
    int then_ok, else_ok;           /* a branch can take it by itself       */
    int then_target, else_target;
} twoway;

static twoway plan_two_way(LLVMBasicBlockRef bb, LLVMBasicBlockRef then_bb,
    LLVMBasicBlockRef else_bb, LLVMBasicBlockRef next_bb)
{
    twoway t;
    t.then_ok = edge_branch_target(bb, then_bb, &t.then_target);
    t.else_ok = edge_branch_target(bb, else_bb, &t.else_target);

    if (t.then_ok != t.else_ok)
        t.take_then = t.then_ok;
    else if (then_bb == next_bb || else_bb == next_bb)
        t.take_then = else_bb == next_bb;
    else
        /* Neither falls through, so whichever follows in line needs a jump,
           unless it returns. */
        t.take_then = !block_info(then_bb)->ret_only;
    return t;
}

static void emit_two_way(LLVMValueRef cond, LLVMBasicBlockRef bb,
    LLVMBasicBlockRef then_bb, LLVMBasicBlockRef else_bb,
    LLVMBasicBlockRef next_bb)
{
    twoway t = plan_two_way(bb, then_bb, else_bb, next_bb);
    int then_other = t.then_ok && then_bb != next_bb ? t.then_target : 0;
    int else_other = t.else_ok && else_bb != next_bb ? t.else_target : 0;

    if (t.take_then)
        gen_cond_branch(cond, t.then_ok ? t.then_target
            : stub_label(bb, then_bb), FALSE, else_other);
    else
        gen_cond_branch(cond, t.else_ok ? t.else_target
            : stub_label(bb, else_bb), TRUE, then_other);
    emit_goto_edge(bb, t.take_then ? else_bb : then_bb, next_bb);
}

/* The successors of a conditional branch which is not already decided. */
static int is_two_way(LLVMValueRef term, LLVMBasicBlockRef *then_bb,
    LLVMBasicBlockRef *else_bb)
{
    LLVMValueRef cond;
    if (!LLVMIsABranchInst(term) || !LLVMIsConditional(term)) return FALSE;
    cond = LLVMGetCondition(term);
    *then_bb = LLVMGetSuccessor(term, 0);
    *else_bb = LLVMGetSuccessor(term, 1);
    return *then_bb != *else_bb && !LLVMIsAConstantInt(cond);
}

/* Where any other terminator goes in the end: the default, for a switch.
   NULL if it leaves the routine. */
static LLVMBasicBlockRef last_successor(LLVMValueRef term)
{
    if (LLVMGetNumSuccessors(term) == 0) return NULL;
    if (LLVMIsABranchInst(term) && LLVMIsConditional(term)
        && !is_bool_const(LLVMGetCondition(term), 1))
        return LLVMGetSuccessor(term, 1);
    return LLVMGetSuccessor(term, 0);
}

static void emit_terminator(LLVMValueRef term, LLVMBasicBlockRef bb,
    LLVMBasicBlockRef next_bb)
{
    switch (LLVMGetInstructionOpcode(term)) {

    case LLVMRet:
        gen1(return_gc, resolve(LLVMGetOperand(term, 0)));
        return;

    case LLVMUnreachable:
        /* Normally preceded by a noreturn opcode (quit, restart, a tail
           call...); if not, make the impossible path fail loudly instead
           of running off the routine's end. */
        if (!last_emit_noreturn)
            genop(quit_gc, 0, NULL);
        return;

    case LLVMBr:
        {   LLVMBasicBlockRef then_bb, else_bb;
            if (is_two_way(term, &then_bb, &else_bb))
                emit_two_way(LLVMGetCondition(term), bb, then_bb, else_bb,
                    next_bb);
            else
                emit_goto_edge(bb, last_successor(term), next_bb);
        }
        return;

    case LLVMSwitch:
        {   assembly_operand cond = resolve(LLVMGetOperand(term, 0));
            int nops = LLVMGetNumOperands(term);
            int n_cases = (nops - 2) / 2;
            int c, target;

            for (c = 0; c < n_cases; c++) {
                LLVMBasicBlockRef dest = LLVMGetSuccessor(term, c + 1);
                if (!edge_branch_target(bb, dest, &target))
                    target = stub_label(bb, dest);
                gen_branch2(jeq_gc, cond,
                    resolve(LLVMGetOperand(term, 2 + 2 * c)), target);
            }
            emit_goto_edge(bb, last_successor(term), next_bb);
        }
        return;

    default:
        lfail("unhandled terminator");
        return;
    }
}

/* ------------------------------------------------------------------------- */
/*   Block layout                                                            */
/*                                                                           */
/*   A block costs a jump if control has to go on to one which does not      */
/*   follow it. LLVM's order means nothing, so choose one with few jumps:    */
/*   start with each block on its own, and join the end of one row of blocks */
/*   to the start of another, taking the most valuable joins first.          */
/*                                                                           */
/*   What a join is worth depends on how often control passes there. That is */
/*   not known, so go by the shape of the routine only: both ways of a       */
/*   branch are equally likely, and loops go round a few times.              */
/* ------------------------------------------------------------------------- */

#define LOOP_WEIGHT 8

typedef struct join_s { int from, to; double saves; } join;

static int block_index(LLVMBasicBlockRef bb)
{   return (int)(block_info(bb) - blkinfo);
}

/* Find how often each block runs, for each time the routine does. */
static void estimate_frequency(double *freq)
{
    int *rpo = my_calloc(sizeof(int), n_blocks, "llvm lower block order");
    int *rank = my_calloc(sizeof(int), n_blocks, "llvm lower block rank");
    int *at = my_calloc(sizeof(int), n_blocks, "llvm lower block successor");
    int b, k, i, n, count = n_blocks, depth = 0;

    /* Depth-first search, listing the blocks in reverse postorder. */
    for (b = 0; b < n_blocks; b++) { rank[b] = -1; freq[b] = 0; }
    worklist[depth++] = 0;
    rank[0] = 0;
    while (depth > 0) {
        LLVMValueRef term;
        b = worklist[depth - 1];
        term = vals[blkinfo[b].last].v;
        if (at[b] < (int)LLVMGetNumSuccessors(term)) {
            int succ = block_index(LLVMGetSuccessor(term, (unsigned)at[b]++));
            if (rank[succ] < 0) {
                rank[succ] = 0;
                worklist[depth++] = succ;
            }
        }
        else {
            rpo[--count] = b;
            depth--;
        }
    }
    for (i = count; i < n_blocks; i++) rank[rpo[i]] = i;

    freq[0] = 1;
    for (i = count; i < n_blocks; i++) {
        LLVMValueRef term;
        b = rpo[i];
        term = vals[blkinfo[b].last].v;
        n = (int)LLVMGetNumSuccessors(term);
        for (k = 0; k < n; k++) {
            int succ = block_index(LLVMGetSuccessor(term, (unsigned)k));
            if (rank[succ] > i) freq[succ] += freq[b] / n;
        }
    }

    /* An edge going back makes a loop of all which can reach it without
       passing the block it goes to. */
    for (i = count; i < n_blocks; i++) {
        int head = rpo[i];
        n = 0;
        visit++;
        visited[head] = visit;
        for (k = blkinfo[head].first_pred; k >= 0; k = preds[k].next)
            if (rank[preds[k].blk] >= i && visited[preds[k].blk] != visit) {
                visited[preds[k].blk] = visit;
                worklist[n++] = preds[k].blk;
            }
            else if (preds[k].blk == head) freq[head] *= LOOP_WEIGHT;
        if (n == 0) continue;
        freq[head] *= LOOP_WEIGHT;
        while (n > 0) {
            b = worklist[--n];
            freq[b] *= LOOP_WEIGHT;
            for (k = blkinfo[b].first_pred; k >= 0; k = preds[k].next)
                if (visited[preds[k].blk] != visit
                    && rank[preds[k].blk] > i) {
                    visited[preds[k].blk] = visit;
                    worklist[n++] = preds[k].blk;
                }
        }
    }
    my_free(&rpo, "llvm lower block order");
    my_free(&rank, "llvm lower block rank");
    my_free(&at, "llvm lower block successor");
}

/* How many jumps a block costs each time it runs, if next_bb follows it. */
static double jump_cost(int b, LLVMBasicBlockRef next_bb)
{
    LLVMBasicBlockRef bb = blkinfo[b].bb, then_bb, else_bb, last;
    LLVMValueRef term = vals[blkinfo[b].last].v;
    double cost = 0;

    if (is_two_way(term, &then_bb, &else_bb)) {
        twoway t = plan_two_way(bb, then_bb, else_bb, next_bb);
        LLVMBasicBlockRef taken = t.take_then ? then_bb : else_bb;
        last = t.take_then ? else_bb : then_bb;
        if (!(t.take_then ? t.then_ok : t.else_ok)
            && !block_info(taken)->ret_only)
            cost = 0.5;                                 /* from the stub */
        if (last != next_bb && !block_info(last)->ret_only)
            cost += 0.5;
        return cost;
    }
    last = last_successor(term);
    if (last && last != next_bb && !block_info(last)->ret_only)
        cost = LLVMIsASwitchInst(term) ? 1.0 / LLVMGetNumSuccessors(term) : 1;
    return cost;
}

static int compare_joins(const void *a, const void *b)
{
    const join *x = a, *y = b;
    if (x->saves != y->saves) return x->saves < y->saves ? 1 : -1;
    /* Keep what was in order already. */
    if ((x->to == x->from + 1) != (y->to == y->from + 1))
        return x->to == x->from + 1 ? -1 : 1;
    if (x->from != y->from) return x->from - y->from;
    return x->to - y->to;
}

/* Put the blocks to be emitted in order[], and return how many there are. */
static int layout_blocks(int *order)
{
    double *freq = my_calloc(sizeof(double), n_blocks, "llvm lower frequency");
    int *follower = my_calloc(sizeof(int), n_blocks, "llvm lower followers");
    int *head = my_calloc(sizeof(int), n_blocks, "llvm lower row heads");
    join *joins = my_calloc(sizeof(join), n_preds + 1, "llvm lower joins");
    int b, k, n = 0, n_joins = 0;

    estimate_frequency(freq);
    for (b = 0; b < n_blocks; b++) {
        follower[b] = -1;
        head[b] = b;
        if (b == 0 || blkinfo[b].ret_only) continue;
        for (k = blkinfo[b].first_pred; k >= 0; k = preds[k].next) {
            int from = preds[k].blk;
            double saves = (jump_cost(from, NULL)
                - jump_cost(from, blkinfo[b].bb)) * freq[from];
            if (from == b || saves <= 0) continue;
            joins[n_joins].from = from;
            joins[n_joins].to = b;
            joins[n_joins++].saves = saves;
        }
    }
    qsort(joins, (size_t)n_joins, sizeof(join), compare_joins);
    for (k = 0; k < n_joins; k++) {
        int from = joins[k].from, to = joins[k].to;
        if (follower[from] >= 0 || head[to] != to || head[from] == to)
            continue;
        follower[from] = to;
        for (b = to; b >= 0; b = follower[b]) head[b] = head[from];
    }
    for (b = 0; b < n_blocks; b++)
        if (head[b] == b && !blkinfo[b].ret_only)
            for (k = b; k >= 0; k = follower[k]) order[n++] = k;

    my_free(&freq, "llvm lower frequency");
    my_free(&follower, "llvm lower followers");
    my_free(&head, "llvm lower row heads");
    my_free(&joins, "llvm lower joins");
    return n;
}

/* ------------------------------------------------------------------------- */
/*   Driver                                                                  */
/* ------------------------------------------------------------------------- */

static void lower_free(void)
{
    free(index_table); index_table = NULL;
    free(reads); reads = NULL; reads_cap = 0;
    free(preds); preds = NULL; preds_cap = 0;
    free(taken); taken = NULL; taken_cap = 0;
    free(edge_copies); edge_copies = NULL; edge_copies_cap = 0;
    free(stubs); stubs = NULL; stubs_cap = 0;
    my_free(&reads_at, "llvm lower reads");
    my_free(&param_reads, "llvm lower parameter reads");
    my_free(&visited, "llvm lower visited blocks");
    my_free(&worklist, "llvm lower block worklist");
    my_free(&vals, "llvm lower values");
    my_free(&blkinfo, "llvm lower blocks");
    llvm_dispose_lowered(&lowered);
}

/* Phase A. */
static void plan_routine(void)
{
    LLVMValueRef in;
    int b, p;

    for (p = 0; p < n_vals && !lower_failed; p++)
        classify(vals[p].v, &vals[p]);
    for (p = 0; p < n_vals && !lower_failed; p++)
        validate(vals[p].v);
    if (lower_failed) return;
    for (b = 0; b < n_blocks; b++) {
        in = LLVMGetBasicBlockTerminator(blkinfo[b].bb);
        if (!in || in != vals[blkinfo[b].last].v) {
            lfail("block without a terminator");
            return;
        }
    }
    flow_pass();
    global_pass();
    stack_pass();
    assign_slots();
    if (!lower_failed) fold_address_copies();
}

/* The sequence point an instruction belongs to. What came from another routine
   belongs to that of the call to it. */
static int source_point_of(LLVMValueRef in)
{
    LLVMMetadataRef outer, at = LLVMInstructionGetDebugLoc(in);
    if (!at) return 0;
    while ((outer = LLVMDILocationGetInlinedAt(at)) != NULL)
        at = outer;
    return (int)LLVMDILocationGetLine(at);
}

/* Phase B: build a self-contained product, changing no assembler state. */
static void emit_routine(void)
{
    int b, p, i, n;
    int *order = my_calloc(sizeof(int), n_blocks, "llvm lower layout");

    lowered_reset(n_slots);
    for (b = 1; b < n_blocks; b++)
        blkinfo[b].label = lower_alloc_label();

    n = layout_blocks(order);
    for (i = 0; i < n; i++) {
        b = order[i];
        if (b > 0)
            gen_label(blkinfo[b].label);
        for (p = blkinfo[b].first; p <= blkinfo[b].last && !lower_failed; p++) {
            cur_source_point = debugfile_switch
                ? source_point_of(vals[p].v) : 0;
            if (p == blkinfo[b].last)
                emit_terminator(vals[p].v, blkinfo[b].bb,
                    i + 1 < n ? blkinfo[order[i + 1]].bb : NULL);
            else
                emit_instruction(vals[p].v);
        }
    }
    for (i = 0; i < n_stubs; i++) {
        gen_label(stubs[i].label);
        cur_source_point = stubs[i].source_point;
        emit_goto_edge(stubs[i].pred, stubs[i].succ, NULL);
    }
    my_free(&order, "llvm lower layout");
}

extern const char *llvm_lower_routine(LLVMValueRef fn,
    llvm_lowered_routine *product)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    int i;

    memset(product, 0, sizeof(*product));
    cur_fn = fn;
    lower_failed = FALSE;
    lower_fail_reason = NULL;
    n_stubs = 0;
    last_emit_noreturn = FALSE;
    n_params = (int)LLVMCountParams(fn);
    has_homes = has_raw_code = FALSE;
    has_catch = FALSE;

    if (n_params != no_locals) {
        /* Direct codegen defines params = locals; disagreement means a bug. */
        compiler_error("llvm_lower: param count mismatch");
        return "param count mismatch";
    }

    /* Count and table up blocks and instructions. */
    n_blocks = 0;
    n_vals = 0;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        n_blocks++;
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in))
            n_vals++;
    }
    if (n_blocks == 0) return "empty function";

    vals = my_calloc(sizeof(valinfo), n_vals + 1, "llvm lower values");
    blkinfo = my_calloc(sizeof(blockinfo), n_blocks, "llvm lower blocks");
    reads_at = my_calloc(sizeof(int), n_vals + 1, "llvm lower reads");
    param_reads = my_calloc(sizeof(int), n_params + 1,
        "llvm lower parameter reads");
    visited = my_calloc(sizeof(int), n_blocks, "llvm lower visited blocks");
    worklist = my_calloc(sizeof(int), n_blocks, "llvm lower block worklist");
    visit = 0;
    index_init(n_vals + n_blocks);
    for (i = 0; i < n_params; i++) param_reads[i] = -1;

    n_blocks = 0;
    n_vals = 0;
    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        blkinfo[n_blocks].bb = bb;
        blkinfo[n_blocks].label = -1;
        blkinfo[n_blocks].first = n_vals;
        blkinfo[n_blocks].first_pred = -1;
        index_add(bb, n_blocks);
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in)) {
            vals[n_vals].v = in;
            vals[n_vals].blk = n_blocks;
            reads_at[n_vals] = -1;
            index_add(in, n_vals++);
        }
        blkinfo[n_blocks++].last = n_vals - 1;
    }

    plan_routine();
    if (!lower_failed) emit_routine();
    if (!lower_failed) {
        *product = lowered;
        memset(&lowered, 0, sizeof(lowered));
    }
    lower_free();
    if (!lower_failed) return NULL;
    return lower_fail_reason ? lower_fail_reason : "lowering failed";
}
