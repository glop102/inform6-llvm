/* ------------------------------------------------------------------------- */
/*   "llvm_dialect" : What the names in the IR mean                          */
/*                                                                           */
/*   Part of inform6-llvm. Not part of the upstream Inform 6 compiler.       */
/*                                                                           */
/*   LLVM has no word for most of what Glulx does. Such an operation is      */
/*   written as a call to a function which is only declared, and whose name  */
/*   says what it is: see dialect_kind in llvm_codegen.h. An Inform variable */
/*   is a global named for its number.                                       */
/*                                                                           */
/*   This module is the one place which knows the names. From an opcode or   */
/*   a name it makes a description (dialect_op): which operands the          */
/*   instruction has and where each comes from, whether the call has a       */
/*   value, what it does to the VM stack and to memory. Code generation      */
/*   builds calls from descriptions, and the lowerer builds instructions     */
/*   from them, so that the two cannot disagree.                             */
/*                                                                           */
/*   LLVM checks that a call has the type of its function. It cannot check   */
/*   that the type is the one the name stands for, or that an operand which  */
/*   has to be a constant is one. llvm_dialect_check() does. It is run on    */
/*   every routine before it is optimized, and on each instruction as the    */
/*   lowerer comes to it.                                                    */
/* ------------------------------------------------------------------------- */

#include "header.h"
#include "llvm_codegen.h"

#include <llvm-c/Core.h>

#define PREFIX          "i6."
#define PREFIX_LEN      3
#define GLOBAL_PREFIX   "i6.g"
#define LOCAL_PREFIX    "i6.l"
#define VARIABLE_PREFIX_LEN 4

/* ------------------------------------------------------------------------- */
/*   What each operation does                                                */
/*                                                                           */
/*   An opcode without a rule here may do anything to memory, and takes      */
/*   nothing from the VM stack but arguments listed for it. That is right    */
/*   for a new opcode until somebody proves better: by invariant 6 of        */
/*   PLAN.md, a freer rule needs a test which fails if it is too free.       */
/*                                                                           */
/*   Stream opcodes have no rule on purpose: under @setiosys 1 each of them  */
/*   calls a routine of the program for every character.                     */
/* ------------------------------------------------------------------------- */

typedef struct opcode_rule_s {
    const char *name;
    int effects, total, stack, own_frame, calls;
} opcode_rule;

/* A function of its operands only. Glulx float math cannot fault. */
#define PURE(name)      { name, 0, TRUE, DS_NONE, FALSE, FALSE }
/* Reads RAM, or asks the VM something which does not change. May fault, and a
   search over malformed data may never end. */
#define READS(name)     { name, FX_READ, FALSE, DS_NONE, FALSE, FALSE }
/* Touches only state outside the memory map: the random number generator. */
#define RNG(name)       { name, FX_RNG, TRUE, DS_NONE, FALSE, FALSE }
/* Works on the VM stack of its routine, and on nothing else. */
#define STACK(name)     { name, FX_ALL, FALSE, DS_USES, TRUE, FALSE }
/* Takes a counted number of values from the stack. */
#define COUNTED(name, calls) { name, FX_ALL, FALSE, DS_COUNTED, FALSE, calls }
/* Calls the routine which is its first operand, with the others. */
#define CALLS(name)     { name, FX_ALL, FALSE, DS_NONE, FALSE, TRUE }

static const opcode_rule opcode_rules[] = {
    PURE("numtof"), PURE("ftonumz"), PURE("ftonumn"), PURE("ceil"),
    PURE("floor"), PURE("fadd"), PURE("fsub"), PURE("fmul"), PURE("fdiv"),
    PURE("sqrt"), PURE("exp"), PURE("log"), PURE("pow"),
    PURE("sin"), PURE("cos"), PURE("tan"), PURE("asin"), PURE("acos"),
    PURE("atan"), PURE("atan2"),
    PURE("dtonumz"), PURE("dtonumn"), PURE("dtof"),

    READS("aload"), READS("aloads"), READS("aloadb"), READS("aloadbit"),
    READS("linearsearch"), READS("binarysearch"), READS("linkedsearch"),
    READS("gestalt"),

    RNG("random"), RNG("setrandom"),

    STACK("stkcount"), STACK("stkpeek"), STACK("stkswap"), STACK("stkroll"),
    STACK("stkcopy"),

    COUNTED("call", TRUE), COUNTED("tailcall", TRUE), COUNTED("glk", FALSE),

    CALLS("callf"), CALLS("callfi"), CALLS("callfii"), CALLS("callfiii")
};

static const opcode_rule default_rule =
    { NULL, FX_ALL, FALSE, DS_NONE, FALSE, FALSE };

/* The helpers: what is not an instruction. */
static const struct helper_s {
    dialect_kind kind;
    const char *name;
    int n_args, has_result, effects, total, stack, own_frame;
    const char *count_error;
} helpers[] = {
    /* Has no effects, so that equal constants merge and unused ones vanish.
       What LLVM cannot do is to compute with its value: that is the point. */
    { DK_SYM, "sym", 3, TRUE, 0, TRUE, DS_NONE, FALSE, "sym arg count" },
    { DK_DEREF, "deref", 1, TRUE, FX_READ, FALSE, DS_NONE, FALSE,
        "deref arg count" },
    { DK_DEREF_STORE, "deref.store", 2, FALSE, FX_ALL, FALSE, DS_NONE, FALSE,
        "deref.store arg count" },
    { DK_STKPUSH, "stkpush", 1, FALSE, FX_ALL, FALSE, DS_USES, TRUE,
        "stkpush arg count" },
    { DK_STKPOP, "stkpop", 0, TRUE, FX_ALL, FALSE, DS_USES, TRUE,
        "stkpop arg count" },
    { DK_CATCHTOK, "catchtok", 0, TRUE, FX_ALL, FALSE, DS_NONE, FALSE,
        "catchtok arg count" },
    /* A throw comes back to it, into the frame it is in. */
    { DK_CATCHFLAG, "catchflag", 1, TRUE, FX_ALL, FALSE, DS_USES, FALSE,
        "catchflag arg count" },
    /* The bytes can do anything, and may name frame slots. */
    { DK_CODEBYTES, "codebytes", 0, FALSE, FX_ALL, FALSE, DS_USES, FALSE,
        "codebytes arg count" }
};
#define N_HELPERS ((int)(sizeof(helpers) / sizeof(helpers[0])))
#define CODEBYTES_PREFIX "codebytes."

static const struct helper_s *helper_of(dialect_kind kind)
{
    int i;
    for (i = 0; i < N_HELPERS; i++)
        if (helpers[i].kind == kind) return &helpers[i];
    return NULL;
}

/* The rule of each opcode, by internal number. */
static const opcode_rule **rule_of_opcode;

static const opcode_rule *rule_of(int32 opnum)
{
    int32 count = glulx_opcode_count(), i;
    if (!rule_of_opcode) {
        rule_of_opcode = malloc((size_t)count * sizeof(*rule_of_opcode));
        if (!rule_of_opcode)
            fatalerror("Out of memory for opcode rules");
        for (i = 0; i < count; i++)
            rule_of_opcode[i] = &default_rule;
        for (i = 0; i < (int32)(sizeof(opcode_rules) / sizeof(opcode_rules[0]));
             i++) {
            int32 n = glulx_opcode_by_name(opcode_rules[i].name);
            if (n < 0 || rule_of_opcode[n] != &default_rule)
                fatalerror("A rule in llvm_dialect.c is for an opcode which "
                    "does not exist, or has a rule already");
            rule_of_opcode[n] = &opcode_rules[i];
        }
    }
    return opnum >= 0 && opnum < count ? rule_of_opcode[opnum] : &default_rule;
}

extern void llvm_dialect_free(void)
{
    free(rule_of_opcode);
    rule_of_opcode = NULL;
}

/* ------------------------------------------------------------------------- */
/*   Descriptions                                                            */
/* ------------------------------------------------------------------------- */

static void clear_op(dialect_op *d)
{
    memset(d, 0, sizeof(*d));
    d->kind = DK_NONE;
    d->opnum = -1;
    d->index = -1;
    d->effects = FX_ALL;
}

extern void llvm_dialect_helper(dialect_op *d, dialect_kind kind, int32 index)
{
    const struct helper_s *h = helper_of(kind);
    clear_op(d);
    if (!h) return;
    d->kind = kind;
    d->index = kind == DK_CODEBYTES ? index : -1;
    d->n_args = h->n_args;
    d->has_result = h->has_result;
    d->effects = h->effects;
    d->total = h->total;
    d->stack = h->stack;
    d->own_frame = h->own_frame;
}

/* An opcode whose operands are free: the sources first, then whatever it
   stores to or branches to. */
extern const char *llvm_dialect_opcode(dialect_op *d, int32 opnum,
    int more_on_stack)
{
    const opcode_rule *rule;
    int flags, n, n_src, i;

    clear_op(d);
    if (opnum < 0 || opnum >= glulx_opcode_count())
        return "unknown opcode call";
    rule = rule_of(opnum);
    flags = glulx_opcode_flags(opnum);
    n = glulx_opcode_operand_count(opnum);
    n_src = n - ((flags & OPFLAG_BRANCH) ? 1 : 0)
        - ((flags & OPFLAG_STORE2) ? 2 : (flags & OPFLAG_STORE) ? 1 : 0);
    if (n > DIALECT_MAX_OPERANDS || n_src < 0)
        return "opcode with too many operands";
    /* @catch does both; it has helpers of its own. And there is nothing to
       ask of a branch which is always taken. */
    if ((flags & OPFLAG_BRANCH)
        && (flags & (OPFLAG_STORE | OPFLAG_STORE2 | OPFLAG_RETURNS)))
        return "unsupported branch opcode shape";
    if (more_on_stack && (rule->stack != DS_COUNTED || n_src < 2
            || (flags & (OPFLAG_BRANCH | OPFLAG_STORE2))))
        return "stack arguments for an opcode which counts none";

    d->kind = DK_OPCODE;
    d->opnum = opnum;
    d->code = glulx_opcode_code(opnum);
    d->flags = flags;
    for (i = 0; i < n_src; i++) d->roles[i] = 'v';
    if (flags & OPFLAG_STORE2) d->roles[i++] = 'p', d->roles[i++] = 'p';
    else if (flags & OPFLAG_STORE) d->roles[i++] = 'r';
    if (flags & OPFLAG_BRANCH) d->roles[i++] = 'b';
    d->roles[i] = 0;
    d->n_args = n_src;
    d->more_on_stack = more_on_stack;
    d->has_result = !(flags & OPFLAG_STORE2)
        && (flags & (OPFLAG_STORE | OPFLAG_BRANCH)) != 0;
    d->calls = rule->calls;
    d->stack = rule->stack;
    d->own_frame = rule->own_frame;
    d->effects = rule->effects;
    d->total = rule->total;
    if (flags & OPFLAG_STORE2) {
        /* It pushes its results. */
        d->stack = DS_USES;
        d->effects = FX_ALL;
        d->total = FALSE;
    }
    return NULL;
}

/* An opcode whose operands keep their forms: one letter for each but a branch
   target, of the roles in llvm_codegen.h. opnum is -1 for a custom opcode,
   which is known only by its code and flags. */
extern const char *llvm_dialect_verbatim(dialect_op *d, int32 opnum,
    int32 code, int flags, const char *forms)
{
    int n = (int)strlen(forms), is_branch, i;

    clear_op(d);
    if (opnum >= glulx_opcode_count())
        return "unknown verbatim opcode";
    if (opnum >= 0) {
        code = glulx_opcode_code(opnum);
        flags = glulx_opcode_flags(opnum);
    }
    else
        opnum = -1;
    if (flags & ~(OPFLAG_STORE | OPFLAG_BRANCH | OPFLAG_RETURNS
            | OPFLAG_STORE2))
        return "malformed verbatim call";
    is_branch = (flags & OPFLAG_BRANCH) != 0;
    if ((flags & OPFLAG_STORE2) || (is_branch && (flags & OPFLAG_STORE)))
        return "unsupported verbatim opcode shape";
    if (n + is_branch > DIALECT_MAX_OPERANDS)
        return "verbatim operand count exceeds encoder limit";
    if (opnum >= 0 && n + is_branch != glulx_opcode_operand_count(opnum))
        return "verbatim operand count mismatch";
    for (i = 0; i < n; i++) {
        int is_store = (flags & OPFLAG_STORE) && i == n - 1;
        /* Only a store can be the result, and it cannot be an argument. */
        if (!strchr("vgpr", forms[i]) || (forms[i] == 'r' && !is_store)
            || (forms[i] == 'v' && is_store))
            return "malformed verbatim operand forms";
        if (forms[i] == 'v' || forms[i] == 'g') d->n_args++;
        if (forms[i] == 'r') d->has_result = TRUE;
    }
    if ((flags & OPFLAG_STORE) && n == 0)
        return "malformed verbatim operand forms";

    d->kind = DK_VERBATIM;
    d->opnum = opnum;
    d->code = code;
    d->flags = flags;
    memcpy(d->roles, forms, (size_t)n);
    if (is_branch) {
        d->roles[n++] = 'b';
        d->has_result = TRUE;
    }
    d->roles[n] = 0;
    d->stack = DS_USES;     /* may branch by offsets, or name frame slots */
    return NULL;
}

/* ------------------------------------------------------------------------- */
/*   Names                                                                   */
/* ------------------------------------------------------------------------- */

static void name_of(const dialect_op *d, char *name)
{
    const struct helper_s *h = helper_of(d->kind);
    char forms[DIALECT_MAX_OPERANDS + 1];
    int is_branch = (d->flags & OPFLAG_BRANCH) != 0;

    switch (d->kind) {
    case DK_CODEBYTES:
        snprintf(name, DIALECT_NAME_MAX, PREFIX CODEBYTES_PREFIX "%ld",
            (long)d->index);
        return;
    case DK_OPCODE:
        snprintf(name, DIALECT_NAME_MAX, PREFIX "%.32s%s",
            glulx_opcode_name(d->opnum),
            (d->flags & OPFLAG_STORE2) ? ".ss2" : is_branch ? ".br"
                : d->more_on_stack ? ".s" : "");
        return;
    case DK_VERBATIM:
        strcpy(forms, d->roles);
        if (is_branch) forms[strlen(forms) - 1] = 0;
        if (d->opnum < 0)
            snprintf(name, DIALECT_NAME_MAX, PREFIX "custom.%ld.%d.%s%s",
                (long)d->code, d->flags, forms, is_branch ? ".br" : "");
        else
            snprintf(name, DIALECT_NAME_MAX, PREFIX "raw.%.24s.%s%s",
                glulx_opcode_name(d->opnum), forms, is_branch ? ".br" : "");
        return;
    default:
        snprintf(name, DIALECT_NAME_MAX, PREFIX "%s", h ? h->name : "");
        return;
    }
}

/* A number written in digits and nothing else, which fits. */
static int parse_number(const char *text, size_t len, int32 *value)
{
    size_t i;
    int32 v = 0;
    if (len == 0 || len > 9) return FALSE;
    for (i = 0; i < len; i++) {
        if (text[i] < '0' || text[i] > '9') return FALSE;
        v = v * 10 + (text[i] - '0');
    }
    *value = v;
    return TRUE;
}

/* The part of text up to the next dot, which it leaves text after: or up to
   the end, leaving NULL. */
static size_t next_part(const char **text, const char **part)
{
    const char *dot = strchr(*text, '.');
    size_t len = dot ? (size_t)(dot - *text) : strlen(*text);
    *part = *text;
    *text = dot ? dot + 1 : NULL;
    return len;
}

/* "<opcode>.<forms>" or "<code>.<flags>.<forms>", and perhaps ".br". */
static const char *parse_verbatim(const char *rest, int is_custom,
    dialect_op *d)
{
    char word[DIALECT_NAME_MAX], forms[DIALECT_MAX_OPERANDS + 1];
    const char *part, *why;
    int32 opnum = -1, code = 0, flags = 0;
    int named_branch = FALSE;
    size_t len;

    len = next_part(&rest, &part);
    if (!rest) return "malformed verbatim call";
    if (is_custom) {
        if (!parse_number(part, len, &code)) return "malformed verbatim call";
        len = next_part(&rest, &part);
        if (!rest || !parse_number(part, len, &flags))
            return "malformed verbatim call";
    }
    else {
        if (len >= sizeof(word)) return "malformed verbatim call";
        memcpy(word, part, len);
        word[len] = 0;
        opnum = glulx_opcode_by_name(word);
        if (opnum < 0) return "unknown verbatim opcode";
    }
    len = next_part(&rest, &part);
    if (len > DIALECT_MAX_OPERANDS) return "malformed verbatim call";
    memcpy(forms, part, len);
    forms[len] = 0;
    if (rest) {
        if (strcmp(rest, "br") != 0) return "malformed verbatim call";
        named_branch = TRUE;
    }
    why = llvm_dialect_verbatim(d, opnum, code, flags, forms);
    if (!why && !named_branch != !(d->flags & OPFLAG_BRANCH))
        why = "branch opcode call";
    return why;
}

/* Describe the function of this name. Gives NULL, with DK_NONE if the name
   is not of the dialect at all: or what is wrong with it. */
static const char *parse_name(const char *name, dialect_op *d)
{
    char word[DIALECT_NAME_MAX];
    const char *rest, *part, *why;
    int32 opnum, index;
    int flags, i, ss2, br, more;
    size_t len;

    clear_op(d);
    if (strncmp(name, PREFIX, PREFIX_LEN) != 0) return NULL;
    name += PREFIX_LEN;
    for (i = 0; i < N_HELPERS; i++)
        if (helpers[i].kind != DK_CODEBYTES
            && strcmp(name, helpers[i].name) == 0) {
            llvm_dialect_helper(d, helpers[i].kind, -1);
            return NULL;
        }
    if (strncmp(name, CODEBYTES_PREFIX, strlen(CODEBYTES_PREFIX)) == 0) {
        name += strlen(CODEBYTES_PREFIX);
        if (!parse_number(name, strlen(name), &index))
            return "malformed codebytes call";
        llvm_dialect_helper(d, DK_CODEBYTES, index);
        return NULL;
    }
    if (strncmp(name, "raw.", 4) == 0)
        return parse_verbatim(name + 4, FALSE, d);
    if (strncmp(name, "custom.", 7) == 0)
        return parse_verbatim(name + 7, TRUE, d);

    rest = name;
    len = next_part(&rest, &part);
    if (len >= sizeof(word)) return "unknown opcode call";
    memcpy(word, part, len);
    word[len] = 0;
    opnum = glulx_opcode_by_name(word);
    if (opnum < 0) return "unknown opcode call";
    ss2 = rest && strcmp(rest, "ss2") == 0;
    br = rest && strcmp(rest, "br") == 0;
    more = rest && strcmp(rest, "s") == 0;
    if (rest && !ss2 && !br && !more) return "unknown opcode call";
    flags = glulx_opcode_flags(opnum);
    if (!ss2 != !(flags & OPFLAG_STORE2)) return "two-store opcode";
    if (!br != !(flags & OPFLAG_BRANCH)) return "branch opcode call";
    why = llvm_dialect_opcode(d, opnum, more);
    if (why) clear_op(d);
    return why;
}

/* ------------------------------------------------------------------------- */
/*   Variables                                                               */
/* ------------------------------------------------------------------------- */

extern int llvm_dialect_variable(LLVMValueRef ptr, int *index)
{
    const char *name;
    size_t len;
    int32 n;
    int kind;

    if (!LLVMIsAGlobalVariable(ptr)) return DV_NONE;
    name = LLVMGetValueName2(ptr, &len);
    if (len <= VARIABLE_PREFIX_LEN) return DV_NONE;
    if (strncmp(name, GLOBAL_PREFIX, VARIABLE_PREFIX_LEN) == 0)
        kind = DV_GLOBAL;
    else if (strncmp(name, LOCAL_PREFIX, VARIABLE_PREFIX_LEN) == 0)
        kind = DV_LOCAL;
    else
        return DV_NONE;
    if (!parse_number(name + VARIABLE_PREFIX_LEN, len - VARIABLE_PREFIX_LEN,
            &n))
        return DV_NONE;
    /* Local 0 is the VM stack, which is no variable. */
    if (kind == DV_LOCAL && n < 1) return DV_NONE;
    if (LLVMGetTypeKind(LLVMGlobalGetValueType(ptr)) != LLVMIntegerTypeKind
        || LLVMGetIntTypeWidth(LLVMGlobalGetValueType(ptr)) != 32)
        return DV_NONE;
    if (index) *index = (int)n;
    return kind;
}

extern LLVMValueRef llvm_dialect_variable_for(LLVMModuleRef mod, int kind,
    int index)
{
    char name[DIALECT_NAME_MAX];
    LLVMValueRef var;
    snprintf(name, sizeof(name), "%s%d",
        kind == DV_LOCAL ? LOCAL_PREFIX : GLOBAL_PREFIX, index);
    var = LLVMGetNamedGlobal(mod, name);
    if (!var)
        var = LLVMAddGlobal(mod,
            LLVMInt32TypeInContext(LLVMGetModuleContext(mod)), name);
    return var;
}

/* ------------------------------------------------------------------------- */
/*   Effects                                                                 */
/*                                                                           */
/*   The "memory" attribute has a Ref (1) and a Mod (2) bit for each of four */
/*   kinds of memory. The second kind is what the program cannot get at,     */
/*   which here means state of the VM outside its memory map: the RNG. Only  */
/*   writing there counts, as there is nothing to read but what such a write */
/*   left.                                                                   */
/* ------------------------------------------------------------------------- */

#define MEMATTR_READS         0x55u
#define MEMATTR_WRITES        0xAAu
#define MEMATTR_INACCESSIBLE  0x0Cu

static uint64_t memory_bits(int effects)
{
    uint64_t bits = 0;
    if (effects & FX_READ)  bits |= MEMATTR_READS;
    if (effects & FX_WRITE) bits |= MEMATTR_WRITES;
    bits &= ~(uint64_t)MEMATTR_INACCESSIBLE;
    if (effects & FX_RNG)   bits |= MEMATTR_INACCESSIBLE;
    return bits;
}

static int effects_of_bits(uint64_t bits)
{
    int effects = 0;
    if (bits & MEMATTR_INACCESSIBLE & MEMATTR_WRITES) effects |= FX_RNG;
    bits &= ~(uint64_t)MEMATTR_INACCESSIBLE;
    if (bits & MEMATTR_READS)  effects |= FX_READ;
    if (bits & MEMATTR_WRITES) effects |= FX_WRITE;
    return effects;
}

static unsigned attribute_kind(const char *name)
{
    unsigned kind = LLVMGetEnumAttributeKindForName(name, strlen(name));
    if (!kind)
        fatalerror("This LLVM does not know an attribute which is needed");
    return kind;
}

static unsigned memory_kind(void)
{
    static unsigned kind;
    if (!kind) kind = attribute_kind("memory");
    return kind;
}

/* What the declaration of a function says. */
static int declared_effects(LLVMValueRef fn)
{
    LLVMAttributeRef attr = LLVMGetEnumAttributeAtIndex(fn,
        LLVMAttributeFunctionIndex, memory_kind());
    return attr ? effects_of_bits(LLVMGetEnumAttributeValue(attr)) : FX_ALL;
}

extern int llvm_call_effects(LLVMValueRef call)
{
    LLVMValueRef callee = LLVMGetCalledValue(call);
    LLVMAttributeRef attr;
    size_t len;

    if (LLVMIsAFunction(callee)
        && strncmp(LLVMGetValueName2(callee, &len), "llvm.", 5) == 0)
        return 0;
    attr = LLVMGetCallSiteEnumAttribute(call, LLVMAttributeFunctionIndex,
        memory_kind());
    if (attr) return effects_of_bits(LLVMGetEnumAttributeValue(attr));
    return LLVMIsAFunction(callee) ? declared_effects(callee) : FX_ALL;
}

extern void llvm_set_call_effects(LLVMValueRef call, int effects)
{
    LLVMAddCallSiteAttribute(call, LLVMAttributeFunctionIndex,
        LLVMCreateEnumAttribute(LLVMGetTypeContext(LLVMTypeOf(call)),
            memory_kind(), memory_bits(effects)));
}

static void add_attribute(LLVMValueRef fn, unsigned kind, uint64_t value)
{
    LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex,
        LLVMCreateEnumAttribute(LLVMGetTypeContext(LLVMTypeOf(fn)), kind,
            value));
}

/* ------------------------------------------------------------------------- */
/*   Declaring                                                               */
/* ------------------------------------------------------------------------- */

extern LLVMValueRef llvm_dialect_function(LLVMModuleRef mod,
    const dialect_op *d)
{
    LLVMContextRef ctx = LLVMGetModuleContext(mod);
    LLVMTypeRef i32t = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef params[DIALECT_MAX_OPERANDS];
    char name[DIALECT_NAME_MAX];
    LLVMValueRef fn;
    int i, n = 0;

    name_of(d, name);
    fn = LLVMGetNamedFunction(mod, name);
    if (fn) return fn;

    for (i = 0; d->roles[i]; i++)
        if (d->roles[i] == 'v') params[n++] = i32t;
        else if (d->roles[i] == 'g')
            params[n++] = LLVMPointerTypeInContext(ctx, 0);
    while (n < d->n_args) params[n++] = i32t;     /* a helper has no roles */
    fn = LLVMAddFunction(mod, name, LLVMFunctionType(
        d->has_result ? i32t : LLVMVoidTypeInContext(ctx), params,
        (unsigned)n, d->more_on_stack));

    if (d->effects != FX_ALL)
        add_attribute(fn, memory_kind(), memory_bits(d->effects));
    if (d->total) {
        add_attribute(fn, attribute_kind("nounwind"), 0);
        add_attribute(fn, attribute_kind("willreturn"), 0);
        if (!d->effects)
            add_attribute(fn, attribute_kind("speculatable"), 0);
    }
    return fn;
}

/* ------------------------------------------------------------------------- */
/*   Reading and checking                                                    */
/* ------------------------------------------------------------------------- */

static const char *callee_name(LLVMValueRef in)
{
    LLVMValueRef callee;
    size_t len;
    if (!LLVMIsACallInst(in)) return NULL;
    callee = LLVMGetCalledValue(in);
    return LLVMIsAFunction(callee) ? LLVMGetValueName2(callee, &len) : NULL;
}

extern dialect_kind llvm_dialect_describe(LLVMValueRef in, dialect_op *d)
{
    const char *name = callee_name(in);
    clear_op(d);
    if (name && parse_name(name, d)) clear_op(d);
    return d->kind;
}

extern int llvm_dialect_symbol(LLVMValueRef v, int32 *marker, int32 *value,
    int32 *symindex)
{
    const char *name = callee_name(v);
    unsigned i;
    if (!name || strcmp(name, PREFIX "sym") != 0
        || LLVMGetNumArgOperands(v) != 3)
        return FALSE;
    for (i = 0; i < 3; i++)
        if (!LLVMIsAConstantInt(LLVMGetOperand(v, i))) return FALSE;
    if (marker)
        *marker = (int32)LLVMConstIntGetSExtValue(LLVMGetOperand(v, 0));
    if (value)
        *value = (int32)LLVMConstIntGetSExtValue(LLVMGetOperand(v, 1));
    if (symindex)
        *symindex = (int32)LLVMConstIntGetSExtValue(LLVMGetOperand(v, 2));
    return TRUE;
}

/* An opcode which takes a counted number of values from the stack leaves it
   alone if the call lists just those. Otherwise they are there already, in a
   routine which uses the stack by itself. */
extern int llvm_dialect_uses_stack(LLVMValueRef call, const dialect_op *d)
{
    LLVMValueRef count;
    if (d->stack != DS_COUNTED) return d->stack == DS_USES;
    if (LLVMGetNumArgOperands(call) < 2) return TRUE;
    count = LLVMGetOperand(call, 1);
    return !LLVMIsAConstantInt(count)
        || LLVMConstIntGetZExtValue(count)
            != LLVMGetNumArgOperands(call) - (unsigned)d->n_args;
}

/* For a call which has not been checked: one that cannot be described is
   taken to use the stack. */
extern int llvm_call_uses_stack(LLVMValueRef call)
{
    const char *name = callee_name(call);
    dialect_op d;
    if (!name || strncmp(name, PREFIX, PREFIX_LEN) != 0) return FALSE;
    if (llvm_dialect_describe(call, &d) == DK_NONE) return TRUE;
    return llvm_dialect_uses_stack(call, &d);
}

/* An address which a DEREFERENCE_OT operand can hold: a constant, or one to
   be backpatched. */
static int is_fixed_address(LLVMValueRef v)
{
    return LLVMIsAConstantInt(v) || LLVMIsUndef(v) || LLVMIsPoison(v)
        || llvm_dialect_symbol(v, NULL, NULL, NULL);
}

static const char *check_call(LLVMValueRef in, dialect_op *d)
{
    LLVMValueRef callee = LLVMGetCalledValue(in);
    LLVMTypeRef i32t =
        LLVMInt32TypeInContext(LLVMGetTypeContext(LLVMTypeOf(in)));
    const struct helper_s *h;
    const char *name, *why;
    unsigned nargs = LLVMGetNumArgOperands(in), i, arg = 0;
    size_t len;

    if (!LLVMIsAFunction(callee)) return "indirect call";
    name = LLVMGetValueName2(callee, &len);
    why = parse_name(name, d);
    if (why) return why;
    if (d->kind == DK_NONE) return NULL;
    h = helper_of(d->kind);

    /* The type which the name stands for. */
    if (d->more_on_stack ? nargs < (unsigned)d->n_args
        : nargs != (unsigned)d->n_args)
        return h ? h->count_error
            : d->kind == DK_VERBATIM ? "verbatim call arg count mismatch"
            : "opcode call arg count mismatch";
    if (LLVMGetCalledFunctionType(in) != LLVMGlobalGetValueType(callee))
        return "dialect call of another type than its function";
    if (d->has_result ? LLVMTypeOf(in) != i32t
        : LLVMGetTypeKind(LLVMTypeOf(in)) != LLVMVoidTypeKind)
        return "dialect call with the wrong kind of result";
    for (i = 0; d->roles[i]; i++) {
        if (d->roles[i] == 'g') {
            int index;
            if (llvm_dialect_variable(LLVMGetOperand(in, arg++), &index)
                != DV_GLOBAL)
                return "verbatim operand is not a global variable";
        }
        else if (d->roles[i] == 'v'
            && LLVMTypeOf(LLVMGetOperand(in, arg++)) != i32t)
            return "dialect call argument is not a word";
    }
    for (; arg < nargs; arg++)
        if (LLVMTypeOf(LLVMGetOperand(in, arg)) != i32t)
            return "dialect call argument is not a word";

    /* The function must not be declared to do less than the operation does. */
    if (d->effects & ~declared_effects(callee))
        return "dialect function declared with too few effects";

    /* What the operands have to be. */
    switch (d->kind) {
    case DK_SYM:
        if (!llvm_dialect_symbol(in, NULL, NULL, NULL))
            return "symbolic constant with computed parts";
        break;
    case DK_DEREF:
    case DK_DEREF_STORE:
        if (!is_fixed_address(LLVMGetOperand(in, 0)))
            return "computed deref address";
        break;
    case DK_CATCHFLAG:
        name = callee_name(LLVMGetOperand(in, 0));
        if (!name || strcmp(name, PREFIX "catchtok") != 0)
            return "catchflag without token slot";
        break;
    case DK_OPCODE:
        if (d->more_on_stack && llvm_dialect_uses_stack(in, d))
            return "stack argument count mismatch";
        break;
    default:
        break;
    }
    return NULL;
}

extern const char *llvm_dialect_check(LLVMValueRef in, dialect_op *d)
{
    int i, n = LLVMGetNumOperands(in), index;

    clear_op(d);
    for (i = 0; i < n; i++) {
        LLVMValueRef v = LLVMGetOperand(in, (unsigned)i);
        if (!LLVMIsAGlobalVariable(v)) continue;
        switch (llvm_dialect_variable(v, &index)) {
        case DV_GLOBAL:
            break;
        case DV_LOCAL:
            /* It is kept in the frame slot of the argument. */
            if ((unsigned)index <= LLVMCountParams(LLVMGetBasicBlockParent(
                    LLVMGetInstructionParent(in))))
                break;
            /* Fall through. */
        default:
            return "unknown global variable";
        }
    }
    return LLVMIsACallInst(in) ? check_call(in, d) : NULL;
}

extern const char *llvm_dialect_check_function(LLVMValueRef fn)
{
    LLVMBasicBlockRef bb;
    LLVMValueRef in;
    const char *why, *name;
    dialect_op d;

    for (bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb))
        for (in = LLVMGetFirstInstruction(bb); in;
             in = LLVMGetNextInstruction(in)) {
            why = llvm_dialect_check(in, &d);
            if (why) return why;
            name = callee_name(in);
            if (d.kind == DK_NONE && name && strncmp(name, "llvm.", 5) != 0)
                return "call to unknown function";
        }
    return NULL;
}
