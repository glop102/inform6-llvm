/* ------------------------------------------------------------------------- */
/*   "asm" : The Inform assembler                                            */
/*                                                                           */
/*   Part of Inform 6.45                                                     */
/*   copyright (c) Graham Nelson 1993 - 2025                                 */
/*                                                                           */
/* ------------------------------------------------------------------------- */

#include "header.h"

static uchar *zcode_holding_area;  /* Area holding code yet to be transferred
                                      to either zcode_area or temp file no 1 */
static memory_list zcode_holding_area_memlist;
static uchar *zcode_markers;       /* Bytes holding marker values for this
                                      code                                   */
static memory_list zcode_markers_memlist;
static int zcode_ha_size;          /* Number of bytes in holding area        */

uchar *zcode_area;                 /* Array to hold assembled code           */

memory_list zcode_area_memlist;    /* Manages zcode_area                     */

int32 zmachine_pc;                 /* PC position of assembly (byte offset
                                      from start of Z-code area)             */

int32 no_instructions;             /* Number of instructions assembled       */
int execution_never_reaches_here;  /* nonzero if the current PC value in the
                                      code area cannot be reached: e.g. if
                                      the previous instruction was a "quit"
                                      opcode and no label is set to here
                                      (see EXECSTATE flags for more) */
static int next_label,             /* Used to count the labels created all
                                      over Inform in current routine, from 0 */
    next_sequence_point;           /* Likewise, for sequence points          */
int no_sequence_points;            /* Total over all routines; kept for
                                      statistics purposes only               */

static int label_moved_error_already_given;
                                   /* When one label has moved, all subsequent
                                      ones probably have too, and this flag
                                      suppresses the runaway chain of error
                                      messages which would otherwise result  */

int  sequence_point_follows;       /* Will the next instruction assembled    */
                                   /* be at a sequence point in the routine? */

int uses_unicode_features;         /* Makes use of Glulx Unicode (3.0)
                                      features?                              */
int uses_memheap_features;         /* Makes use of Glulx mem/heap (3.1)
                                      features?                              */
int uses_acceleration_features;    /* Makes use of Glulx acceleration (3.1.1)
                                      features?                              */
int uses_float_features;           /* Makes use of Glulx floating-point (3.1.2)
                                      features?                              */
int uses_extundo_features;         /* Makes use of Glulx extended undo (3.1.3)
                                      features?                              */
int uses_double_features;          /* Makes use of Glulx double-prec (3.1.3)
                                      features?                              */

debug_location statement_debug_location;
                                   /* Location of current statement          */


variableinfo *variables;           /* The allocated size is 
                                      (MAX_LOCAL_VARIABLES + no_globals).
                                      Local variables first, then globals.   */
memory_list variables_memlist;

assembly_instruction AI;           /* A structure used to hold the full
                                      specification of a single Z-code
                                      instruction: effectively this is the
                                      input to the routine
                                      assemble_instruction()                 */

static char opcode_syntax_string[128];  /*  Text buffer holding the correct
                                      syntax for an opcode: used to produce
                                      helpful assembler error messages       */

static int routine_symbol;         /* The symbol index of the routine currently
                                      being compiled */
static memory_list current_routine_name; /* The name of the routine currently
                                      being compiled. (This may not be a
                                      simple symbol, e.g. for an "obj.prop"
                                      property routine.)                     */

static int32 routine_start_pc;

int32 *named_routine_symbols;      /* Allocated up to no_named_routines      */
static memory_list named_routine_symbols_memlist;

static void transfer_routine_z(void);
static void transfer_routine_g(void);
static int llvm_patch_routine_locals(int newcount);

/* ------------------------------------------------------------------------- */
/*   Label data                                                              */
/* ------------------------------------------------------------------------- */

static labelinfo *labels; /* Label offsets  (i.e. zmachine_pc values).
                             These are allocated sequentially, but accessed
                             as a double-linked list from first_label
                             to last_label (in PC order). */
static memory_list labels_memlist;
static int first_label, last_label;

/* The allocation plan for labels (labels_memlist) is a bit occult.
   The codegen in states.c, expressc.c, etc will call alloc_label(),
   and then later fill in the entry by calling assemble_label_no() or
   assemble_forward_label_no().

   Every allocated label should eventually be filled in. But if the code
   has a "no such label" error, this will not be true.
 */

static int *labeluse;     /* Counters indicating how many times a given label
                             has been used as a branch target. */
static memory_list labeluse_memlist;
static int labeluse_size; /* Entries up to here are initialized */

static sequencepointinfo *sequence_points; /* Allocated to next_sequence_point.
                                              Only used when debugfile_switch
                                              is set.                        */
static memory_list sequence_points_memlist;

/* ------------------------------------------------------------------------- */
/*   Label management                                                        */
/* ------------------------------------------------------------------------- */

/* The stripping of unreachable code requires a bit of explanation.

   As we compile a function, we update the execution_never_reaches_here
   flag to reflect whether the current line is reachable. If the flag
   is set (EXECSTATE_UNREACHABLE), we skip generating opcodes,
   compiling strings, and so on. (See assemblez_instruction(),
   assembleg_instruction(), and compile_string() for these checks.)

   If we're *between* functions, the execution_never_reaches_here flag
   is always clear (EXECSTATE_REACHABLE), so global strings are
   compiled correctly.

   In general, every time we compile a JUMP or RETURN opcode, the flag
   gets set. Every time we compile a label, the flag gets cleared.
   This makes sense if you consider a common "while" loop:

     while (true) {
       ...
       if (flag) break;
       ...
     }
     ...

   This is compiled as:

     .TopLabel;
     ...
     @jnz flag ?ExitLabel;
     ...
     @jump TopLabel;
     .ExitLabel;
     ...
   
   Code after an unconditional JUMP is obviously unreachable. But the
   next thing that happens is the .ExitLabel, which is the target of a
   branch, so the next line is reachable again.

   However, if the unreachable flag is set when we *begin* a statement
   (or braced block of statements), we can get tougher. We set the
   EXECSTATE_ENTIRE flag for the entire duration of the statement or
   block. This flag cannot be cleared by compiling labels. An example
   of this:

     if (DOSTUFF) {
       while (true) {
         if (flag) break;
       }
     }

   If the DOSTUFF constant is false, the entire "while" loop is definitely
   unreachable. So we should skip .TopLabel, .ExitLabel, and everything
   in between. To ensure this, we set EXECSTATE_ENTIRE upon entering the
   "if {...}" braced block, and reset it upon leaving.

   (See parse_code_block() and parse_statement() for the (slightly fugly)
   bit-fidding that accomplishes this.)

   As an added optimization, some labels are known to be "forward"; they
   are only reached by forward jumps. (.ExitLabel above is an example.)
   If we reach a forward label and nothing has in fact jumped there,
   the label is dead and we can skip it. (And thus also skip clearing
   the unreachable flag!)

   To understand *that*, consider a "while true" loop with no "break":

     while (true) {
       ...
       if (flag) return;
       ...
     }

   This never branches to .ExitLabel. So when we reach .ExitLabel,
   we can say for sure that *nothing* branches there. So we skip
   compiling that label. The unreachable flag is left set (because we
   just finished the jump to .TopLabel). Thus, any code following the
   entire loop is known to be unreachable, and we can righteously
   complain about it.

   (In contrast, .TopLabel cannot be skipped because it might be the
   target of a *backwards* branch later on. In fact there might be
   several -- any "continue" in the loop will jump to .TopLabel.)
*/

extern int alloc_label(void)
{
    int label = next_label++;

    ensure_memory_list_available(&labels_memlist, label+1);
    labels[label].offset = -1;
    labels[label].symbol = -1;
    labels[label].never_reaches = FALSE;
    labels[label].prev = -1;
    labels[label].next = -1;

    return label;
}

/* Set the position of the given label. The offset will be the current
   zmachine_pc, or -1 if the label is definitely unused.

   This adds the label to a linked list (via first_label, last_label).

   The linked list must be in increasing PC order. We know this will
   be true because we call this as we run through the function, so
   zmachine_pc always increases.

   (It won't necessarily be in *label index* order, though.)
*/
static void set_label_offset(int label, int32 offset)
{
    if (label < 0 || label >= next_label)
        fatalerror("Called set_label_offset on unallocated label");

    labels[label].offset = offset;
    labels[label].symbol = -1;
    labels[label].never_reaches = execution_never_reaches_here;
    
    if (offset < 0) {
        /* Mark this label as invalid and don't put it in the linked list. */
        labels[label].prev = -1;
        labels[label].next = -1;
        labels[label].never_reaches = TRUE;
        return;
    }
    
    if (last_label == -1)
    {   labels[label].prev = -1;
        first_label = label;
    }
    else
    {   labels[label].prev = last_label;
        labels[last_label].next = label;
    }
    last_label = label;
    labels[label].next = -1;
}

/* Increase the counter indicating how many times the given label is
   jumped to.
   Note that we may do this for labels that aren't yet allocated. That's
   why labeluse[] is a separate array, with a separate allocation
   count (labeluse_size).
*/
static void mark_label_used(int label)
{
    if (label < 0)
        return;

    /* Entries from 0 to labeluse_size have meaningful values.
       If we have to increase labeluse_size, initialize the new
       entries to FALSE. */
    ensure_memory_list_available(&labeluse_memlist, label+1);
    for (; labeluse_size < label+1; labeluse_size++) {
        labeluse[labeluse_size] = 0;
    }
    labeluse[label] += 1;
}

/* Parser-visible assembly bookkeeping. Shadow capture is the sole source-time
   writer while direct IR is being introduced; final replay recomputes the
   selected output stream after resetting the encoder state. */
extern int asm_parser_take_sequence_point(void)
{
    if (veneer_mode)
        sequence_point_follows = FALSE;
    if (!sequence_point_follows)
        return FALSE;
    sequence_point_follows = FALSE;
    return TRUE;
}

extern void asm_parser_note_opcode(int terminates_flow)
{
    execution_never_reaches_here = (terminates_flow
        ? EXECSTATE_UNREACHABLE : EXECSTATE_REACHABLE);
}

extern void asm_parser_note_branch(int32 label)
{
    mark_label_used(label);
}

extern void asm_parser_note_label(void)
{
    execution_never_reaches_here = EXECSTATE_REACHABLE;
}

/* Decrement the counter. We do this in the transfer_routine phase as
   branches are optimized away.
*/
static void mark_label_unused(int label)
{
    if (label < 0 || label >= next_label)
        return;
    
    if (label >= labeluse_size || labeluse[label] == 0) {
        compiler_error("Tried to mark never-used label as less used");
        return;
    }

    labeluse[label] -= 1;
}

/* ------------------------------------------------------------------------- */
/*   Useful tool for building operands                                       */
/* ------------------------------------------------------------------------- */

extern void set_constant_otv(assembly_operand *AO, int32 val)
{
    AO->value = val;
    set_constant_ot(AO);
}

extern void set_constant_ot(assembly_operand *AO)
{
    if (!glulx_mode) {
        if (AO->value >= 0 && AO->value <= 255)
            AO->type = SHORT_CONSTANT_OT;
        else
            AO->type = LONG_CONSTANT_OT;
    }
    else {
        if (AO->value == 0)
            AO->type = ZEROCONSTANT_OT;
        else if (AO->value >= -0x80 && AO->value < 0x80)
            AO->type = BYTECONSTANT_OT;
        else if (AO->value >= -0x8000 && AO->value < 0x8000) 
            AO->type = HALFCONSTANT_OT;
        else
            AO->type = CONSTANT_OT;
    }
}

extern int is_constant_ot(int otval)
{
    if (!glulx_mode) {
        return ((otval == LONG_CONSTANT_OT) 
                || (otval == SHORT_CONSTANT_OT));
    }
    else {
        return ((otval == CONSTANT_OT)
                || (otval == HALFCONSTANT_OT)
                || (otval == BYTECONSTANT_OT)
                || (otval == ZEROCONSTANT_OT));
    }
}

extern int is_variable_ot(int otval)
{
    if (!glulx_mode) {
        return (otval == VARIABLE_OT);
    }
    else {
        return ((otval == LOCALVAR_OT)
                || (otval == GLOBALVAR_OT));
    }
}

extern int operands_identical(const assembly_operand *AO1, const assembly_operand *AO2)
{
    /* We don't need to check the symindex; that doesn't affect value generation. */
    return (AO1->value == AO2->value
        && AO1->type == AO2->type
        && AO1->marker == AO2->marker);
}

/* ------------------------------------------------------------------------- */
/*   Used in printing assembly traces                                        */
/* ------------------------------------------------------------------------- */

extern char *variable_name(int32 i)
{
    if (i==0) return("sp");
    if (i<MAX_LOCAL_VARIABLES) return get_local_variable_name(i-1);

    if (!glulx_mode) {
        if (i == globalv_z_temp_var1) return("TEMP1");
        if (i == globalv_z_temp_var2) return("TEMP2");
        if (i == globalv_z_temp_var3) return("TEMP3");
        if (i == globalv_z_temp_var4) return("TEMP4");
        if (i == globalv_z_self) return("self");
        if (i == globalv_z_sender) return("sender");
        if (i == globalv_z_sw__var) return("sw__var");
        if (i >= 256 && i < 286)
            {   if (i - 256 < NUMBER_SYSTEM_FUNCTIONS) return system_functions.keywords[i - 256];
                return "<unnamed system function>";
            }
    }
    else {
        switch (i - MAX_LOCAL_VARIABLES) {
        case 0: return "temp_global";
        case 1: return "temp__global2";
        case 2: return "temp__global3";
        case 3: return "temp__global4";
        case 4: return "self";
        case 5: return "sender";
        case 6: return "sw__var";
        case 7: return "sys__glob0";
        case 8: return "sys__glob1";
        case 9: return "sys__glob2";
        case 10: return "sys_statusline_flag";
        }
    }

    return (symbols[variables[i].token].name);
}

/* Print symbolic information about the AO, if there is any. */
static void print_operand_annotation(const assembly_operand *o)
{
    int any = FALSE;
    if (o->marker) {
        printf((!any) ? " (" : ": ");
        any = TRUE;
        printf("%s", describe_mv(o->marker));
        switch (o->marker) {
        case VROUTINE_MV:
            printf(": %s", veneer_routine_name(o->value));
            break;
        case INCON_MV:
            printf(": %s", name_of_system_constant(o->value));
            break;
        case DWORD_MV:
            printf(": '");
            print_dict_word(o->value);
            printf("'");
            break;
        }
    }
    if (o->symindex >= 0 && o->symindex < no_symbols) {
        printf((!any) ? " (" : ": ");
        any = TRUE;
        printf("%s", symbols[o->symindex].name);
    }
    if (any) printf(")");       
}

static void print_operand_z(const assembly_operand *o, int annotate)
{   switch(o->type)
    {   case EXPRESSION_OT: printf("expr_"); break;
        case LONG_CONSTANT_OT: printf("long_"); break;
        case SHORT_CONSTANT_OT: printf("short_"); break;
        case VARIABLE_OT:
             if (o->value==0) { printf("sp"); return; }
             printf("%s", variable_name(o->value)); return;
        case OMITTED_OT: printf("<no value>"); return;
    }
    printf("%d", o->value);
    if (annotate)
        print_operand_annotation(o);
}

static void print_operand_g(const assembly_operand *o, int annotate)
{
    switch (o->type) {
    case EXPRESSION_OT: printf("expr_"); break;
    case CONSTANT_OT: printf("long_"); break;
    case HALFCONSTANT_OT: printf("short_"); break;
    case BYTECONSTANT_OT: printf("byte_"); break;
    case ZEROCONSTANT_OT: printf("zero_"); return;
    case DEREFERENCE_OT: printf("*"); break;
    case GLOBALVAR_OT: 
        printf("global_%d (%s)", o->value, variable_name(o->value)); 
        return;
    case LOCALVAR_OT: 
        if (o->value == 0)
            printf("stackptr"); 
        else
            printf("local_%d (%s)", o->value-1, variable_name(o->value)); 
        return;
    case SYSFUN_OT:
        if (o->value >= 0 && o->value < NUMBER_SYSTEM_FUNCTIONS)
            printf("%s", system_functions.keywords[o->value]);
        else
            printf("<unnamed system function>");
        return;
    case OMITTED_OT: printf("<no value>"); return;
    default: printf("???_"); break; 
    }
    printf("%d", o->value);
    if (annotate)
        print_operand_annotation(o);
}

extern void print_operand(const assembly_operand *o, int annotate)
{
    if (!glulx_mode)
        print_operand_z(o, annotate);
    else
        print_operand_g(o, annotate);
}

/* ------------------------------------------------------------------------- */
/*   Writing bytes to the code area                                          */
/* ------------------------------------------------------------------------- */

static void byteout(int32 i, int mv)
{
    ensure_memory_list_available(&zcode_markers_memlist, zcode_ha_size+1);
    ensure_memory_list_available(&zcode_holding_area_memlist, zcode_ha_size+1);
    zcode_markers[zcode_ha_size] = (uchar) mv;
    zcode_holding_area[zcode_ha_size++] = (uchar) i;
    zmachine_pc++;
}

/* ------------------------------------------------------------------------- */
/*   A database of the 115 canonical Infocom opcodes in Versions 3 to 6      */
/*   And of the however-many-there-are Glulx opcodes                         */
/* ------------------------------------------------------------------------- */

typedef struct opcodez
{   uchar *name;      /* Lower case standard name */
    int version1;     /* Valid from this version number... */
    int version2;     /* ...until this one (or forever if this is 0) */
    int extension;    /* In later versions, see this line in extension table:
                         if -1, the opcode is illegal in later versions */
    int code;         /* Opcode number within its operand-number block */
    int flags;        /* Flags (see below) */
    int op_rules;     /* Any unusual operand rule applying (see below) */
    int flags2_set;   /* If not zero, set this bit in Flags 2 in the header
                         of any game using the opcode */
    int no;           /* Number of operands (see below) */
} opcodez;

typedef struct opcodeg
{   uchar *name;      /* Lower case standard name */
    int32 code;       /* Opcode number */
    int flags;        /* Flags (see below) */
    int op_rules;     /* Any unusual operand rule applying (see below) */
    int no;           /* Number of operands */
} opcodeg;

    /* Flags which can be set */

#define St      1     /* Store */
#define Br      2     /* Branch */
#define Rf      4     /* "Return flag": execution never continues after this
                         opcode (e.g., is a return or unconditional jump) */
#define St2 8     /* Store2 (second-to-last operand is store (Glulx)) */

    /* Codes for any unusual operand assembly rules */

    /* Z-code: */

#define VARIAB   1    /* First operand expected to be a variable name and
                         assembled to a short constant: the variable number */
#define TEXT     2    /* One text operand, to be Z-encoded into the program */
#define LABEL    3    /* One operand, a label, given as long constant offset */
#define CALL     4    /* First operand is name of a routine, to be assembled
                         as long constant (the routine's packed address):
                         as if the name were prefixed by #r$ */

    /* Glulx: (bit flags for Glulx VM features) */

#define GOP_Unicode      1   /* uses_unicode_features */
#define GOP_MemHeap      2   /* uses_memheap_features */
#define GOP_Acceleration 4   /* uses_acceleration_features */
#define GOP_Float        8   /* uses_float_features */
#define GOP_ExtUndo     16   /* uses_extundo_features */
#define GOP_Double      32   /* uses_double_features */

    /* Codes for the number of operands */

#define TWO      1    /* 2 (with certain types of operand, compiled as VAR) */
#define VAR      2    /* 0 to 4 */
#define VAR_LONG 3    /* 0 to 8 */
#define ONE      4    /* 1 */
#define ZERO     5    /* 0 */
#define EXT      6    /* Extended opcode set VAR: 0 to 4 */
#define EXT_LONG 7    /* Extended: 0 to 8 (not used by the canonical opcodes) */

static opcodez opcodes_table_z[] =
{
    /* Opcodes introduced in Version 3 */

/* 0 */ { (uchar *) "je",              3, 0, -1, 0x01,     Br,      0, 0, TWO },
/* 1 */ { (uchar *) "jl",              3, 0, -1, 0x02,     Br,      0, 0, TWO },
/* 2 */ { (uchar *) "jg",              3, 0, -1, 0x03,     Br,      0, 0, TWO },
/* 3 */ { (uchar *) "dec_chk",         3, 0, -1, 0x04,     Br, VARIAB, 0, TWO },
/* 4 */ { (uchar *) "inc_chk",         3, 0, -1, 0x05,     Br, VARIAB, 0, TWO },
/* 5 */ { (uchar *) "jin",             3, 0, -1, 0x06,     Br,      0, 0, TWO },
/* 6 */ { (uchar *) "test",            3, 0, -1, 0x07,     Br,      0, 0, TWO },
/* 7 */ { (uchar *) "or",              3, 0, -1, 0x08,     St,      0, 0, TWO },
/* 8 */ { (uchar *) "and",             3, 0, -1, 0x09,     St,      0, 0, TWO },
/* 9 */ { (uchar *) "test_attr",       3, 0, -1, 0x0A,     Br,      0, 0, TWO },
/* 10 */ {(uchar *) "set_attr",        3, 0, -1, 0x0B,      0,      0, 0, TWO },
/* 11 */ {(uchar *) "clear_attr",      3, 0, -1, 0x0C,      0,      0, 0, TWO },
/* 12 */ {(uchar *) "store",           3, 0, -1, 0x0D,      0, VARIAB, 0, TWO },
/* 13 */ {(uchar *) "insert_obj",      3, 0, -1, 0x0E,      0,      0, 0, TWO },
/* 14 */ {(uchar *) "loadw",           3, 0, -1, 0x0F,     St,      0, 0, TWO },
/* 15 */ {(uchar *) "loadb",           3, 0, -1, 0x10,     St,      0, 0, TWO },
/* 16 */ {(uchar *) "get_prop",        3, 0, -1, 0x11,     St,      0, 0, TWO },
/* 17 */ {(uchar *) "get_prop_addr",   3, 0, -1, 0x12,     St,      0, 0, TWO },
/* 18 */ {(uchar *) "get_next_prop",   3, 0, -1, 0x13,     St,      0, 0, TWO },
/* 19 */ {(uchar *) "add",             3, 0, -1, 0x14,     St,      0, 0, TWO },
/* 20 */ {(uchar *) "sub",             3, 0, -1, 0x15,     St,      0, 0, TWO },
/* 21 */ {(uchar *) "mul",             3, 0, -1, 0x16,     St,      0, 0, TWO },
/* 22 */ {(uchar *) "div",             3, 0, -1, 0x17,     St,      0, 0, TWO },
/* 23 */ {(uchar *) "mod",             3, 0, -1, 0x18,     St,      0, 0, TWO },
/* 24 */ {(uchar *) "call",            3, 0, -1, 0x20,     St,   CALL, 0, VAR },
/* 25 */ {(uchar *) "storew",          3, 0, -1, 0x21,      0,      0, 0, VAR },
/* 26 */ {(uchar *) "storeb",          3, 0, -1, 0x22,      0,      0, 0, VAR },
/* 27 */ {(uchar *) "put_prop",        3, 0, -1, 0x23,      0,      0, 0, VAR },
            /* This is the version of "read" called "sread" internally: */
/* 28 */ {(uchar *) "read",            3, 4, -1, 0x24,      0,      0, 0, VAR },
/* 29 */ {(uchar *) "print_char",      3, 0, -1, 0x25,      0,      0, 0, VAR },
/* 30 */ {(uchar *) "print_num",       3, 0, -1, 0x26,      0,      0, 0, VAR },
/* 31 */ {(uchar *) "random",          3, 0, -1, 0x27,     St,      0, 0, VAR },
/* 32 */ {(uchar *) "push",            3, 0, -1, 0x28,      0,      0, 0, VAR },
/* 33 */ {(uchar *) "pull",            3, 5,  6, 0x29,      0, VARIAB, 0, VAR },
/* 34 */ {(uchar *) "split_window",    3, 0, -1, 0x2A,      0,      0, 0, VAR },
/* 35 */ {(uchar *) "set_window",      3, 0, -1, 0x2B,      0,      0, 0, VAR },
/* 36 */ {(uchar *) "output_stream",   3, 0, -1, 0x33,      0,      0, 0, VAR },
/* 37 */ {(uchar *) "input_stream",    3, 0, -1, 0x34,      0,      0, 0, VAR },
/* 38 */ {(uchar *) "sound_effect",    3, 0, -1, 0x35,      0,      0, 7, VAR },
/* 39 */ {(uchar *) "jz",              3, 0, -1, 0x00,     Br,      0, 0, ONE },
/* 40 */ {(uchar *) "get_sibling",     3, 0, -1, 0x01,  St+Br,      0, 0, ONE },
/* 41 */ {(uchar *) "get_child",       3, 0, -1, 0x02,  St+Br,      0, 0, ONE },
/* 42 */ {(uchar *) "get_parent",      3, 0, -1, 0x03,     St,      0, 0, ONE },
/* 43 */ {(uchar *) "get_prop_len",    3, 0, -1, 0x04,     St,      0, 0, ONE },
/* 44 */ {(uchar *) "inc",             3, 0, -1, 0x05,      0, VARIAB, 0, ONE },
/* 45 */ {(uchar *) "dec",             3, 0, -1, 0x06,      0, VARIAB, 0, ONE },
/* 46 */ {(uchar *) "print_addr",      3, 0, -1, 0x07,      0,      0, 0, ONE },
/* 47 */ {(uchar *) "remove_obj",      3, 0, -1, 0x09,      0,      0, 0, ONE },
/* 48 */ {(uchar *) "print_obj",       3, 0, -1, 0x0A,      0,      0, 0, ONE },
/* 49 */ {(uchar *) "ret",             3, 0, -1, 0x0B,     Rf,      0, 0, ONE },
/* 50 */ {(uchar *) "jump",            3, 0, -1, 0x0C,     Rf,  LABEL, 0, ONE },
/* 51 */ {(uchar *) "print_paddr",     3, 0, -1, 0x0D,      0,      0, 0, ONE },
/* 52 */ {(uchar *) "load",            3, 0, -1, 0x0E,     St, VARIAB, 0, ONE },
/* 53 */ {(uchar *) "not",             3, 3,  0, 0x0F,     St,      0, 0, ONE },
/* 54 */ {(uchar *) "rtrue",           3, 0, -1, 0x00,     Rf,      0, 0,ZERO },
/* 55 */ {(uchar *) "rfalse",          3, 0, -1, 0x01,     Rf,      0, 0,ZERO },
/* 56 */ {(uchar *) "print",           3, 0, -1, 0x02,      0,   TEXT, 0,ZERO },
/* 57 */ {(uchar *) "print_ret",       3, 0, -1, 0x03,     Rf,   TEXT, 0,ZERO },
/* 58 */ {(uchar *) "nop",             3, 0, -1, 0x04,      0,      0, 0,ZERO },
/* 59 */ {(uchar *) "save",            3, 3,  1, 0x05,     Br,      0, 0,ZERO },
/* 60 */ {(uchar *) "restore",         3, 3,  2, 0x06,     Br,      0, 0,ZERO },
/* 61 */ {(uchar *) "restart",         3, 0, -1, 0x07,      0,      0, 0,ZERO },
/* 62 */ {(uchar *) "ret_popped",      3, 0, -1, 0x08,     Rf,      0, 0,ZERO },
/* 63 */ {(uchar *) "pop",             3, 4, -1, 0x09,      0,      0, 0,ZERO },
/* 64 */ {(uchar *) "quit",            3, 0, -1, 0x0A,     Rf,      0, 0,ZERO },
/* 65 */ {(uchar *) "new_line",        3, 0, -1, 0x0B,      0,      0, 0,ZERO },
/* 66 */ {(uchar *) "show_status",     3, 3, -1, 0x0C,      0,      0, 0,ZERO },
/* 67 */ {(uchar *) "verify",          3, 0, -1, 0x0D,     Br,      0, 0,ZERO },

    /* Opcodes introduced in Version 4 */

/* 68 */ {(uchar *) "call_2s",         4, 0, -1, 0x19,     St,   CALL, 0, TWO },
/* 69 */ {(uchar *) "call_vs",         4, 0, -1, 0x20,     St,   CALL, 0, VAR },
            /* This is the version of "read" called "aread" internally: */
/* 70 */ {(uchar *) "read",            5, 0, -1, 0x24,     St,      0, 0, VAR },
/* 71 */ {(uchar *) "call_vs2",        4, 0, -1, 0x2C,     St,   CALL, 0,
                                                                     VAR_LONG },
/* 72 */ {(uchar *) "erase_window",    4, 0, -1, 0x2D,      0,      0, 0, VAR },
/* 73 */ {(uchar *) "erase_line",      4, 0, -1, 0x2E,      0,      0, 0, VAR },
/* 74 */ {(uchar *) "set_cursor",      4, 0, -1, 0x2F,      0,      0, 0, VAR },
/* 75 */ {(uchar *) "get_cursor",      4, 0, -1, 0x30,      0,      0, 0, VAR },
/* 76 */ {(uchar *) "set_text_style",  4, 0, -1, 0x31,      0,      0, 0, VAR },
/* 77 */ {(uchar *) "buffer_mode",     4, 0, -1, 0x32,      0,      0, 0, VAR },
/* 78 */ {(uchar *) "read_char",       4, 0, -1, 0x36,     St,      0, 0, VAR },
/* 79 */ {(uchar *) "scan_table",      4, 0, -1, 0x37,  St+Br,      0, 0, VAR },
/* 80 */ {(uchar *) "call_1s",         4, 0, -1, 0x08,     St,   CALL, 0, ONE },

    /* Opcodes introduced in Version 5 */

/* 81 */ {(uchar *) "call_2n",         5, 0, -1, 0x1a,      0,   CALL, 0, TWO },
/* 82 */ {(uchar *) "set_colour",      5, 0, -1, 0x1b,      0,      0, 6, TWO },
/* 83 */ {(uchar *) "throw",           5, 0, -1, 0x1c,      0,      0, 0, TWO },
/* 84 */ {(uchar *) "call_vn",         5, 0, -1, 0x39,      0,   CALL, 0, VAR },
/* 85 */ {(uchar *) "call_vn2",        5, 0, -1, 0x3a,      0,   CALL, 0,
                                                                     VAR_LONG },
/* 86 */ {(uchar *) "tokenise",        5, 0, -1, 0x3b,      0,      0, 0, VAR },
/* 87 */ {(uchar *) "encode_text",     5, 0, -1, 0x3c,      0,      0, 0, VAR },
/* 88 */ {(uchar *) "copy_table",      5, 0, -1, 0x3d,      0,      0, 0, VAR },
/* 89 */ {(uchar *) "print_table",     5, 0, -1, 0x3e,      0,      0, 0, VAR },
/* 90 */ {(uchar *) "check_arg_count", 5, 0, -1, 0x3f,     Br,      0, 0, VAR },
/* 91 */ {(uchar *) "call_1n",         5, 0, -1, 0x0F,      0,   CALL, 0, ONE },
/* 92 */ {(uchar *) "catch",           5, 0, -1, 0x09,     St,      0, 0, ZERO },
/* 93 */ {(uchar *) "piracy",          5, 0, -1, 0x0F,     Br,      0, 0, ZERO },
/* 94 */ {(uchar *) "log_shift",       5, 0, -1, 0x02,     St,      0, 0, EXT },
/* 95 */ {(uchar *) "art_shift",       5, 0, -1, 0x03,     St,      0, 0, EXT },
/* 96 */ {(uchar *) "set_font",        5, 0, -1, 0x04,     St,      0, 0, EXT },
/* 97 */ {(uchar *) "save_undo",       5, 0, -1, 0x09,     St,      0, 4, EXT },
/* 98 */ {(uchar *) "restore_undo",    5, 0, -1, 0x0A,     St,      0, 4, EXT },

    /* Opcodes introduced in Version 6 */

/* 99 */  { (uchar *) "draw_picture",  6, 6, -1, 0x05,      0,      0, 3, EXT },
/* 100 */ { (uchar *) "picture_data",  6, 6, -1, 0x06,     Br,      0, 3, EXT },
/* 101 */ { (uchar *) "erase_picture", 6, 6, -1, 0x07,      0,      0, 3, EXT },
/* 102 */ { (uchar *) "set_margins",   6, 6, -1, 0x08,      0,      0, 0, EXT },
/* 103 */ { (uchar *) "move_window",   6, 6, -1, 0x10,      0,      0, 0, EXT },
/* 104 */ { (uchar *) "window_size",   6, 6, -1, 0x11,      0,      0, 0, EXT },
/* 105 */ { (uchar *) "window_style",  6, 6, -1, 0x12,      0,      0, 0, EXT },
/* 106 */ { (uchar *) "get_wind_prop", 6, 6, -1, 0x13,     St,      0, 0, EXT },
/* 107 */ { (uchar *) "scroll_window", 6, 6, -1, 0x14,      0,      0, 0, EXT },
/* 108 */ { (uchar *) "pop_stack",     6, 6, -1, 0x15,      0,      0, 0, EXT },
/* 109 */ { (uchar *) "read_mouse",    6, 6, -1, 0x16,      0,      0, 5, EXT },
/* 110 */ { (uchar *) "mouse_window",  6, 6, -1, 0x17,      0,      0, 5, EXT },
/* 111 */ { (uchar *) "push_stack",    6, 6, -1, 0x18,     Br,      0, 0, EXT },
/* 112 */ { (uchar *) "put_wind_prop", 6, 6, -1, 0x19,      0,      0, 0, EXT },
/* 113 */ { (uchar *) "print_form",    6, 6, -1, 0x1a,      0,      0, 0, EXT },
/* 114 */ { (uchar *) "make_menu",     6, 6, -1, 0x1b,     Br,      0, 8, EXT },
/* 115 */ { (uchar *) "picture_table", 6, 6, -1, 0x1c,      0,      0, 3, EXT },

    /* Opcodes introduced in Z-Machine Specification Standard 1.0 */

/* 116 */ { (uchar *) "print_unicode", 5, 0, -1, 0x0b,      0,      0, 0, EXT },
/* 117 */ { (uchar *) "check_unicode", 5, 0, -1, 0x0c,     St,      0, 0, EXT },

    /* Opcodes introduced in Z-Machine Specification Standard 1.1 */

/* 118 */ { (uchar *) "set_true_colour", 5, 0, -1, 0x0d,    0,      0, 0, EXT },
/* 119 */ { (uchar *) "buffer_screen",   6, 6, -1, 0x1d,   St,      0, 0, EXT }
};

    /* Subsequent forms for opcodes whose meaning changes with version */

static opcodez extension_table_z[] =
{
/* 0 */ { (uchar *) "not",             4, 4,  3, 0x0F,     St,      0, 0, ONE },
/* 1 */ { (uchar *) "save",            4, 4,  4, 0x05,     St,      0, 0,ZERO },
/* 2 */ { (uchar *) "restore",         4, 4,  5, 0x06,     St,      0, 0,ZERO },
/* 3 */ { (uchar *) "not",             5, 0, -1, 0x38,     St,      0, 0, VAR },
/* 4 */ { (uchar *) "save",            5, 0, -1, 0x00,     St,      0, 0, EXT },
/* 5 */ { (uchar *) "restore",         5, 0, -1, 0x01,     St,      0, 0, EXT },
/* 6 */ { (uchar *) "pull",            6, 6, -1, 0x29,     St,      0, 0, VAR }
};

static opcodez invalid_opcode_z =
        { (uchar *) "invalid",         0, 0, -1, 0xff,      0,      0, 0, ZERO};

static opcodez custom_opcode_z;

/* Note that this table assumes that all opcodes have at most two 
   branch-label or store operands, and that if they exist, they are the
   last operands. Glulx does not actually guarantee this. But it is
   true for all opcodes in the current Glulx spec, so we will assume
   it for now.

   Also note that Inform can only compile branches to constant offsets,
   even though the Glulx machine can handle stack or memory-loaded
   operands in a branch instruction.
*/

static opcodeg opcodes_table_g[] = {
    { (uchar *) "nop",        0x00,  0, 0, 0 },
    { (uchar *) "add",        0x10, St, 0, 3 },
    { (uchar *) "sub",        0x11, St, 0, 3 },
    { (uchar *) "mul",        0x12, St, 0, 3 },
    { (uchar *) "div",        0x13, St, 0, 3 },
    { (uchar *) "mod",        0x14, St, 0, 3 },
    { (uchar *) "neg",        0x15, St, 0, 2 },
    { (uchar *) "bitand",     0x18, St, 0, 3 },
    { (uchar *) "bitor",      0x19, St, 0, 3 },
    { (uchar *) "bitxor",     0x1A, St, 0, 3 },
    { (uchar *) "bitnot",     0x1B, St, 0, 2 },
    { (uchar *) "shiftl",     0x1C, St, 0, 3 },
    { (uchar *) "sshiftr",    0x1D, St, 0, 3 },
    { (uchar *) "ushiftr",    0x1E, St, 0, 3 },
    { (uchar *) "jump",       0x20, Br|Rf, 0, 1 },
    { (uchar *) "jz",         0x22, Br, 0, 2 },
    { (uchar *) "jnz",        0x23, Br, 0, 2 },
    { (uchar *) "jeq",        0x24, Br, 0, 3 },
    { (uchar *) "jne",        0x25, Br, 0, 3 },
    { (uchar *) "jlt",        0x26, Br, 0, 3 },
    { (uchar *) "jge",        0x27, Br, 0, 3 },
    { (uchar *) "jgt",        0x28, Br, 0, 3 },
    { (uchar *) "jle",        0x29, Br, 0, 3 },
    { (uchar *) "jltu",       0x2A, Br, 0, 3 },
    { (uchar *) "jgeu",       0x2B, Br, 0, 3 },
    { (uchar *) "jgtu",       0x2C, Br, 0, 3 },
    { (uchar *) "jleu",       0x2D, Br, 0, 3 },
    { (uchar *) "call",       0x30, St, 0, 3 },
    { (uchar *) "return",     0x31, Rf, 0, 1 },
    { (uchar *) "catch",      0x32, Br|St, 0, 2 },
    { (uchar *) "throw",      0x33, Rf, 0, 2 },
    { (uchar *) "tailcall",   0x34, Rf, 0, 2 },
    { (uchar *) "copy",       0x40, St, 0, 2 },
    { (uchar *) "copys",      0x41, St, 0, 2 },
    { (uchar *) "copyb",      0x42, St, 0, 2 },
    { (uchar *) "sexs",       0x44, St, 0, 2 },
    { (uchar *) "sexb",       0x45, St, 0, 2 },
    { (uchar *) "aload",      0x48, St, 0, 3 },
    { (uchar *) "aloads",     0x49, St, 0, 3 },
    { (uchar *) "aloadb",     0x4A, St, 0, 3 },
    { (uchar *) "aloadbit",   0x4B, St, 0, 3 },
    { (uchar *) "astore",     0x4C,  0, 0, 3 },
    { (uchar *) "astores",    0x4D,  0, 0, 3 },
    { (uchar *) "astoreb",    0x4E,  0, 0, 3 },
    { (uchar *) "astorebit",  0x4F,  0, 0, 3 },
    { (uchar *) "stkcount",   0x50, St, 0, 1 },
    { (uchar *) "stkpeek",    0x51, St, 0, 2 },
    { (uchar *) "stkswap",    0x52,  0, 0, 0 },
    { (uchar *) "stkroll",    0x53,  0, 0, 2 },
    { (uchar *) "stkcopy",    0x54,  0, 0, 1 },
    { (uchar *) "streamchar", 0x70,  0, 0, 1 },
    { (uchar *) "streamnum",  0x71,  0, 0, 1 },
    { (uchar *) "streamstr",  0x72,  0, 0, 1 },
    { (uchar *) "gestalt",    0x0100, St, 0, 3 },
    { (uchar *) "debugtrap",  0x0101, 0, 0, 1 },
    { (uchar *) "getmemsize",     0x0102, St, 0, 1 },
    { (uchar *) "setmemsize",     0x0103, St, 0, 2 },
    { (uchar *) "jumpabs",    0x0104, Rf, 0, 1 },
    { (uchar *) "random",     0x0110, St, 0, 2 },
    { (uchar *) "setrandom",  0x0111,  0, 0, 1 },
    { (uchar *) "quit",       0x0120, Rf, 0, 0 },
    { (uchar *) "verify",     0x0121, St, 0, 1 },
    { (uchar *) "restart",    0x0122,  0, 0, 0 },
    { (uchar *) "save",       0x0123, St, 0, 2 },
    { (uchar *) "restore",    0x0124, St, 0, 2 },
    { (uchar *) "saveundo",   0x0125, St, 0, 1 },
    { (uchar *) "restoreundo",    0x0126, St, 0, 1 },
    { (uchar *) "protect",    0x0127,  0, 0, 2 },
    { (uchar *) "glk",        0x0130, St, 0, 3 },
    { (uchar *) "getstringtbl",   0x0140, St, 0, 1 },
    { (uchar *) "setstringtbl",   0x0141, 0, 0, 1 },
    { (uchar *) "getiosys",   0x0148, St|St2, 0, 2 },
    { (uchar *) "setiosys",   0x0149, 0, 0, 2 },
    { (uchar *) "linearsearch",   0x0150, St, 0, 8 },
    { (uchar *) "binarysearch",   0x0151, St, 0, 8 },
    { (uchar *) "linkedsearch",   0x0152, St, 0, 7 },
    { (uchar *) "callf",      0x0160, St, 0, 2 },
    { (uchar *) "callfi",     0x0161, St, 0, 3 },
    { (uchar *) "callfii",    0x0162, St, 0, 4 },
    { (uchar *) "callfiii",   0x0163, St, 0, 5 },
    { (uchar *) "streamunichar", 0x73,  0, GOP_Unicode, 1 },
    { (uchar *) "mzero",      0x170,  0, GOP_MemHeap, 2 },
    { (uchar *) "mcopy",      0x171,  0, GOP_MemHeap, 3 },
    { (uchar *) "malloc",     0x178,  St, GOP_MemHeap, 2 },
    { (uchar *) "mfree",      0x179,  0, GOP_MemHeap, 1 },
    { (uchar *) "accelfunc",  0x180,  0, GOP_Acceleration, 2 },
    { (uchar *) "accelparam", 0x181,  0, GOP_Acceleration, 2 },
    { (uchar *) "hasundo",    0x128,  St, GOP_ExtUndo, 1 },
    { (uchar *) "discardundo",0x129,   0, GOP_ExtUndo, 0 },
    { (uchar *) "numtof",     0x190,  St, GOP_Float, 2 },
    { (uchar *) "ftonumz",    0x191,  St, GOP_Float, 2 },
    { (uchar *) "ftonumn",    0x192,  St, GOP_Float, 2 },
    { (uchar *) "ceil",       0x198,  St, GOP_Float, 2 },
    { (uchar *) "floor",      0x199,  St, GOP_Float, 2 },
    { (uchar *) "fadd",       0x1A0,  St, GOP_Float, 3 },
    { (uchar *) "fsub",       0x1A1,  St, GOP_Float, 3 },
    { (uchar *) "fmul",       0x1A2,  St, GOP_Float, 3 },
    { (uchar *) "fdiv",       0x1A3,  St, GOP_Float, 3 },
    { (uchar *) "fmod",       0x1A4,  St|St2, GOP_Float, 4 },
    { (uchar *) "sqrt",       0x1A8,  St, GOP_Float, 2 },
    { (uchar *) "exp",        0x1A9,  St, GOP_Float, 2 },
    { (uchar *) "log",        0x1AA,  St, GOP_Float, 2 },
    { (uchar *) "pow",        0x1AB,  St, GOP_Float, 3 },
    { (uchar *) "sin",        0x1B0,  St, GOP_Float, 2 },
    { (uchar *) "cos",        0x1B1,  St, GOP_Float, 2 },
    { (uchar *) "tan",        0x1B2,  St, GOP_Float, 2 },
    { (uchar *) "asin",       0x1B3,  St, GOP_Float, 2 },
    { (uchar *) "acos",       0x1B4,  St, GOP_Float, 2 },
    { (uchar *) "atan",       0x1B5,  St, GOP_Float, 2 },
    { (uchar *) "atan2",      0x1B6,  St, GOP_Float, 3 },
    { (uchar *) "jfeq",       0x1C0,  Br, GOP_Float, 4 },
    { (uchar *) "jfne",       0x1C1,  Br, GOP_Float, 4 },
    { (uchar *) "jflt",       0x1C2,  Br, GOP_Float, 3 },
    { (uchar *) "jfle",       0x1C3,  Br, GOP_Float, 3 },
    { (uchar *) "jfgt",       0x1C4,  Br, GOP_Float, 3 },
    { (uchar *) "jfge",       0x1C5,  Br, GOP_Float, 3 },
    { (uchar *) "jisnan",     0x1C8,  Br, GOP_Float, 2 },
    { (uchar *) "jisinf",     0x1C9,  Br, GOP_Float, 2 },
    { (uchar *) "numtod",     0x200,  St|St2, GOP_Double, 3 },
    { (uchar *) "dtonumz",    0x201,  St, GOP_Double, 3 },
    { (uchar *) "dtonumn",    0x202,  St, GOP_Double, 3 },
    { (uchar *) "ftod",       0x203,  St|St2, GOP_Double, 3 },
    { (uchar *) "dtof",       0x204,  St, GOP_Double, 3 },
    { (uchar *) "dceil",      0x208,  St|St2, GOP_Double, 4 },
    { (uchar *) "dfloor",     0x209,  St|St2, GOP_Double, 4 },
    { (uchar *) "dadd",       0x210,  St|St2, GOP_Double, 6 },
    { (uchar *) "dsub",       0x211,  St|St2, GOP_Double, 6 },
    { (uchar *) "dmul",       0x212,  St|St2, GOP_Double, 6 },
    { (uchar *) "ddiv",       0x213,  St|St2, GOP_Double, 6 },
    { (uchar *) "dmodr",      0x214,  St|St2, GOP_Double, 6 },
    { (uchar *) "dmodq",      0x215,  St|St2, GOP_Double, 6 },
    { (uchar *) "dsqrt",      0x218,  St|St2, GOP_Double, 4 },
    { (uchar *) "dexp",       0x219,  St|St2, GOP_Double, 4 },
    { (uchar *) "dlog",       0x21A,  St|St2, GOP_Double, 4 },
    { (uchar *) "dpow",       0x21B,  St|St2, GOP_Double, 6 },
    { (uchar *) "dsin",       0x220,  St|St2, GOP_Double, 4 },
    { (uchar *) "dcos",       0x221,  St|St2, GOP_Double, 4 },
    { (uchar *) "dtan",       0x222,  St|St2, GOP_Double, 4 },
    { (uchar *) "dasin",      0x223,  St|St2, GOP_Double, 4 },
    { (uchar *) "dacos",      0x224,  St|St2, GOP_Double, 4 },
    { (uchar *) "datan",      0x225,  St|St2, GOP_Double, 4 },
    { (uchar *) "datan2",     0x226,  St|St2, GOP_Double, 6 },
    { (uchar *) "jdeq",       0x230,  Br, GOP_Double, 7 },
    { (uchar *) "jdne",       0x231,  Br, GOP_Double, 7 },
    { (uchar *) "jdlt",       0x232,  Br, GOP_Double, 5 },
    { (uchar *) "jdle",       0x233,  Br, GOP_Double, 5 },
    { (uchar *) "jdgt",       0x234,  Br, GOP_Double, 5 },
    { (uchar *) "jdge",       0x235,  Br, GOP_Double, 5 },
    { (uchar *) "jdisnan",    0x238,  Br, GOP_Double, 3 },
    { (uchar *) "jdisinf",    0x239,  Br, GOP_Double, 3 },
};

/* The opmacros table is used for fake opcodes. The opcode numbers are
   ignored; this table is only used for argument parsing. */
static opcodeg opmacros_table_g[] = {
    { (uchar *) "pull",   pull_gm,       St, 0, 1 },
    { (uchar *) "push",   push_gm,        0, 0, 1 },
    { (uchar *) "dload",  dload_gm,  St|St2, 0, 3 },
    { (uchar *) "dstore", dstore_gm,      0, 0, 3 },
};

static opcodeg custom_opcode_g;

static opcodez internal_number_to_opcode_z(int32 i)
{   opcodez x;
    ASSERT_ZCODE();
    if (i == -1) return custom_opcode_z;
    x = opcodes_table_z[i];
    if (instruction_set_number < x.version1) return invalid_opcode_z;
    if (x.version2 == 0) return x;
    if (instruction_set_number <= x.version2) return x;
    i = x.extension;
    if (i < 0) return invalid_opcode_z;
    x = extension_table_z[i];
    if (instruction_set_number < x.version1) return invalid_opcode_z;
    if (x.version2 == 0) return x;
    if (instruction_set_number <= x.version2) return x;
    return extension_table_z[x.extension];
}

static char *opcode_name_z(int32 i)
{
    if (i >= 0 && i < MAX_KEYWORD_GROUP_SIZE && opcode_names.keywords[i])
        return opcode_names.keywords[i];
    return "(unnamed)";
}

static void make_opcode_syntax_z(opcodez opco)
{   char *p = "", *q = opcode_syntax_string;
    /* TODO: opcode_syntax_string[128] is unsafe */
    sprintf(q, "%s", opco.name);
    switch(opco.no)
    {   case ONE: p=" <operand>"; break;
        case TWO: p=" <operand1> <operand2>"; break;
        case EXT:
        case VAR: p=" <0 to 4 operands>"; break;
        case VAR_LONG: p=" <0 to 8 operands>"; break;
    }
    switch(opco.op_rules)
    {   case TEXT: sprintf(q+strlen(q), " <text>"); return;
        case LABEL: sprintf(q+strlen(q), " <label>"); return;
        case VARIAB:
            sprintf(q+strlen(q), " <variable>");
            /* Fall through */
        case CALL:
            if (opco.op_rules==CALL) sprintf(q+strlen(q), " <routine>");
            switch(opco.no)
            {   case ONE: p=""; break;
                case TWO: p=" <operand>"; break;
                case EXT:
                case VAR: p=" <1 to 4 operands>"; break;
                case VAR_LONG: p=" <1 to 8 operands>"; break;
            }
            break;
    }
    sprintf(q+strlen(q), "%s", p);
    if ((opco.flags & St) != 0) sprintf(q+strlen(q), " -> <result-variable>");
    if ((opco.flags & Br) != 0) sprintf(q+strlen(q), " ?[~]<label>");
}

static opcodeg internal_number_to_opcode_g(int32 i)
{   
    opcodeg x;
    if (i == -1) return custom_opcode_g;
    x = opcodes_table_g[i];
    return x;
}

static opcodeg internal_number_to_opmacro_g(int32 i)
{
    return opmacros_table_g[i];
}

static void make_opcode_syntax_g(opcodeg opco)
{
    int ix;
    char *cx;
    char *q = opcode_syntax_string;
    /* TODO: opcode_syntax_string[128] is unsafe */

    sprintf(q, "%s", opco.name);
    sprintf(q+strlen(q), " <%d operand%s", opco.no,
        ((opco.no==1) ? "" : "s"));
    if (opco.no) {
        cx = q+strlen(q);
        strcpy(cx, ": ");
        cx += strlen(cx);
        for (ix=0; ix<opco.no; ix++) {
            if (ix) {
                *cx = ' ';
                cx++;
            }
            if (ix == opco.no-1) {
                if (opco.flags & Br) {
                    strcpy(cx, "Lb");
                }
                else if (opco.flags & St) {
                    strcpy(cx, "S");
                }
                else {
                    strcpy(cx, "L");
                }
            }
            else if (ix == opco.no-2 && (opco.flags & Br) && (opco.flags & St)) {
                strcpy(cx, "S");
            }
            else if (ix == opco.no-2 && (opco.flags & St2)) {
                strcpy(cx, "S");
            }
            else {
                strcpy(cx, "L");
            }
            cx += strlen(cx);
            sprintf(cx, "%d", ix+1);
            cx += strlen(cx);
        }
    }
    sprintf(q+strlen(q), ">");
}

/* ------------------------------------------------------------------------- */
/*   LLVM capture seam (Glulx only).                                          */
/*                                                                            */
/*   When LLVM_CODEGEN is set, each routine's instruction and label stream    */
/*   is suppressed instead of being encoded immediately; the direct backend   */
/*   builds LLVM IR from the same parse in parallel. At                       */
/*   routine end the LLVM pipeline lowers that IR into a transactional        */
/*   product, commits it to the event buffer, and replays it through the       */
/*   classic encoder. If the routine cannot be handled (or the pipeline       */
/*   is not built in), the                                                    */
/*   front-end shadow stream retained in the same buffer is replayed          */
/*   verbatim instead, producing byte-identical classic output.               */
/*                                                                            */
/*   The seam separates two concerns:                                         */
/*                                                                            */
/*   1. Parser bookkeeping. Statement parsing depends on side effects of      */
/*      instruction and label emission, so the capture stubs must mirror      */
/*      them through the backend-independent asm_parser_* helpers:            */
/*        - consuming sequence_point_follows,                                 */
/*        - updating execution_never_reaches_here from the opcode's Rf flag,  */
/*        - counting forward branches in labeluse[] (read back by             */
/*          assemble_forward_label_no and the label-strip logic).             */
/*      This bookkeeping runs for every suppressed instruction whether or     */
/*      not its event is stored, and must have exactly one writer: the        */
/*      capture stubs at parse time, the encoder at replay time.              */
/*                                                                            */
/*   2. Output buffering. Storing the shadow events exists only so a          */
/*      routine the pipeline rejects can still be emitted classically.        */
/*      cur_emit.shadow_store gates it; I6_LLVM_SHADOW=0 (a diagnostic mode)      */
/*      disables retention to prove parsing does not depend on                */
/*      the stored stream, at the cost of a compile error should any          */
/*      routine actually fall back. A complete lowered product replaces the   */
/*      buffer atomically through llvm_commit_lowered_routine().              */
/*                                                                            */
/*   At replay time the encoder recomputes all bookkeeping; labeluse[] is     */
/*   reset first so the counts aren't doubled (transfer_routine_g             */
/*   decrements them as it optimizes branches away, so exact counts           */
/*   matter).                                                                 */
/* ------------------------------------------------------------------------- */

/* One captured code-generation event: either an instruction or a label
   definition. */
typedef struct llvm_event_s
{   int is_label;           /* TRUE: label event; FALSE: instruction event   */
    int is_bytes;           /* TRUE: raw code-byte blob event                */
    int label;              /* label number, for label events                */
    int bytes_index;        /* blob index, for byte events                   */
    int exec_state;         /* execution_never_reaches_here at capture time  */
    int seq_point;          /* sequence_point_follows at capture time        */
    assembly_instruction ai;
    /* Snapshot of the custom @"..." opcode (ai.internal_number == -1).
       The assembler keeps only the most recently parsed custom opcode in
       a static, so it must be restored before this event is replayed. */
    int32 custom_code;
    int custom_flags;
    int custom_op_rules;
    int custom_no;
} llvm_event;

/* Per-routine direct-IR capture/emission state, gathered into one
   container. Today exactly one routine is captured at a time (`cur_emit`,
   reset at each routine header), so this is a byte-identical regrouping
   of the former loose statics. The point is the datatype: end-of-pass
   deferral captures a routine's stream and replays it out of parse
   order, which becomes a copy of this record rather than wrangling ten
   globals.

   The parse-visible single-writer flags (execution_never_reaches_here,
   sequence_point_follows, labeluse[]) deliberately stay loose globals:
   the parser reads and writes them while generating the rest of the
   routine, so they are not part of the retainable emission product. */
typedef struct routine_emission_s {
    /* The captured/lowered instruction+label stream for this routine. */
    llvm_event  *events;
    memory_list  events_memlist;
    int          event_count;
    /* Capture/replay control for the current routine. */
    int          capturing;    /* suppressing encoding for this routine   */
    int          replaying;    /* replaying the buffer through the encoder */
    int          shadow_store; /* retaining shadow events for fallback     */
    /* Whether the direct IR builder ran for this routine, plus the error
       counts at that point (a later error abandons the direct attempt). */
    int          direct_started;
    int          direct_errors;
    int          direct_compiler_errors;
    /* The Glulx routine header's location in the holding area, so a
       local-count rewrite (llvm_patch_routine_locals) can find it. */
    int32        header_ha_start;
    int32        header_ha_end;
    int          header_stackargs;
} routine_emission;

/* The one routine currently being captured/emitted. */
static routine_emission cur_emit;

/* Diagnostic mode: I6_LLVM_SHADOW=0 disables shadow event retention. */
static int llvm_shadow_enabled(void)
{   const char *value = getenv("I6_LLVM_SHADOW");
    return !(value && value[0] && strcmp(value, "0") == 0);
}

/* Opcode metadata accessors for the LLVM pipeline. The OPFLAG_* bits in
   header.h are defined to match the St/Br/Rf/St2 flag bits used here. */
extern const char *glulx_opcode_name(int32 internal_number)
{   return (const char *) internal_number_to_opcode_g(internal_number).name;
}
extern int glulx_opcode_flags(int32 internal_number)
{   return internal_number_to_opcode_g(internal_number).flags;
}
extern int glulx_opcode_operand_count(int32 internal_number)
{   return internal_number_to_opcode_g(internal_number).no;
}
extern int32 glulx_opcode_code(int32 internal_number)
{   return internal_number_to_opcode_g(internal_number).code;
}
/* Restore the custom @"..." descriptor before a lowered custom opcode
   (internal_number -1) is buffered: capture snapshots these fields. */
static void glulx_set_custom_opcode(int32 code, int flags, int no)
{   custom_opcode_g.name = (uchar *) "@custom";
    custom_opcode_g.code = code;
    custom_opcode_g.flags = flags;
    custom_opcode_g.op_rules = 0;
    custom_opcode_g.no = no;
}
extern char *llvm_current_routine_name(void)
{   return current_routine_name.data;
}

static void llvm_capture_instruction(const assembly_instruction *AI)
{   llvm_event *ev;
    opcodeg opco = internal_number_to_opcode_g(AI->internal_number);

    ensure_memory_list_available(&cur_emit.events_memlist, cur_emit.event_count+1);
    ev = &cur_emit.events[cur_emit.event_count++];
    ev->is_label = FALSE;
    ev->is_bytes = FALSE;
    ev->label = -1;
    ev->exec_state = execution_never_reaches_here;
    ev->seq_point = sequence_point_follows;
    ev->ai = *AI;
    /* Glulx instructions never use the text field, and token_text is a
       transient buffer; don't keep the pointer around. */
    ev->ai.text = NULL;
    /* Custom @"..." opcodes live only in the custom_opcode_g static, which
       a later custom opcode overwrites; snapshot it for replay. */
    if (AI->internal_number == -1) {
        ev->custom_code = opco.code;
        ev->custom_flags = opco.flags;
        ev->custom_op_rules = opco.op_rules;
        ev->custom_no = opco.no;
    }

}

static void llvm_capture_label(int n)
{   llvm_event *ev;

    ensure_memory_list_available(&cur_emit.events_memlist, cur_emit.event_count+1);
    ev = &cur_emit.events[cur_emit.event_count++];
    ev->is_label = TRUE;
    ev->is_bytes = FALSE;
    ev->label = n;
    /* The strip-label check has already run (and declined to strip), so it
       must not fire again at replay time: clear the ENTIRE bit. The
       UNREACHABLE bit is kept so that labels[].never_reaches comes out
       truthy exactly as it would have in a classic compile. */
    ev->exec_state = execution_never_reaches_here & ~EXECSTATE_ENTIRE;
    ev->seq_point = FALSE;

}

/* Raw code-byte arrays (@ -> ... / @ --> ...), kept per blob in a
   compile-lifetime side table so both the shadow stream and the lowered
   stream can re-emit them verbatim. A word entry may carry a backpatch
   marker on its first byte, exactly as classic emits it. */
typedef struct code_byte_entry_s {
    int32 value;
    int   marker;
    int   isword;
} code_byte_entry;

static code_byte_entry *code_byte_entries;
static int32 code_byte_entry_count, code_byte_entry_cap;
typedef struct code_byte_blob_s { int32 start; int32 count; } code_byte_blob;
static code_byte_blob *code_byte_blobs;
static int32 code_byte_blob_count, code_byte_blob_cap;

static void code_byte_entry_add(int32 value, int marker, int isword)
{
    if (code_byte_entry_count >= code_byte_entry_cap) {
        int32 nc = code_byte_entry_cap ? code_byte_entry_cap * 2 : 64;
        code_byte_entry *n = realloc(code_byte_entries,
            (size_t)nc * sizeof(*n));
        if (!n) fatalerror("Out of memory storing code byte arrays");
        code_byte_entries = n;
        code_byte_entry_cap = nc;
    }
    code_byte_entries[code_byte_entry_count].value = value;
    code_byte_entries[code_byte_entry_count].marker = marker;
    code_byte_entries[code_byte_entry_count].isword = isword;
    code_byte_entry_count++;
}

static int32 code_byte_blob_note(int32 start, int32 count)
{
    if (code_byte_blob_count >= code_byte_blob_cap) {
        int32 nc = code_byte_blob_cap ? code_byte_blob_cap * 2 : 16;
        code_byte_blob *n = realloc(code_byte_blobs, (size_t)nc * sizeof(*n));
        if (!n) fatalerror("Out of memory storing code byte arrays");
        code_byte_blobs = n;
        code_byte_blob_cap = nc;
    }
    code_byte_blobs[code_byte_blob_count].start = start;
    code_byte_blobs[code_byte_blob_count].count = count;
    return code_byte_blob_count++;
}

/* Encode blob n at the current position, exactly as the classic parse
   loop byteouts it. */
static void emit_code_byte_blob(int32 n)
{
    int32 i;
    code_byte_blob *blob;
    if (n < 0 || n >= code_byte_blob_count) {
        compiler_error("Code byte blob index out of range");
        return;
    }
    blob = &code_byte_blobs[n];
    for (i = 0; i < blob->count; i++) {
        code_byte_entry *e = &code_byte_entries[blob->start + i];
        if (!e->isword) {
            byteout((e->value & 0xFF), 0);
        }
        else {
            byteout(((e->value >> 24) & 0xFF), e->marker);
            byteout(((e->value >> 16) & 0xFF), 0);
            byteout(((e->value >> 8) & 0xFF), 0);
            byteout((e->value & 0xFF), 0);
        }
    }
}

static void llvm_capture_bytes(int32 n)
{   llvm_event *ev;

    ensure_memory_list_available(&cur_emit.events_memlist, cur_emit.event_count+1);
    ev = &cur_emit.events[cur_emit.event_count++];
    ev->is_label = FALSE;
    ev->is_bytes = TRUE;
    ev->label = -1;
    ev->bytes_index = n;
    ev->exec_state = execution_never_reaches_here;
    ev->seq_point = FALSE;
}

/* The parse-visible side effects of assembling one Glulx instruction,
   without encoding it. The single writer of this state at parse time. */
static void shadow_note_instruction(const assembly_instruction *ai,
    const opcodeg *opco)
{
    (void) asm_parser_take_sequence_point();
    asm_parser_note_opcode((opco->flags & Rf) != 0);
    if ((opco->flags & Br) && ai->operand_count == opco->no)
        asm_parser_note_branch(ai->operand[ai->operand_count-1].value);
}

/* Replay the captured routine through the classic encoder, then reset the
   capture state. */
static void llvm_replay_routine(void)
{   int i;

    cur_emit.replaying = TRUE;

    /* The encoder recounts branch uses as it goes. */
    labeluse_size = 0;

    for (i=0; i<cur_emit.event_count; i++) {
        llvm_event *ev = &cur_emit.events[i];
        execution_never_reaches_here = ev->exec_state;
        if (ev->is_bytes) {
            emit_code_byte_blob(ev->bytes_index);
        }
        else if (ev->is_label) {
            /* assemble_label_no clears the label's symbol association
               (set by define_symbol_label after the capture stub ran),
               so preserve it across the call. */
            int sym = labels[ev->label].symbol;
            assemble_label_no(ev->label);
            labels[ev->label].symbol = sym;
        }
        else {
            if (ev->ai.internal_number == -1) {
                custom_opcode_g.name = (uchar *) "@custom";
                custom_opcode_g.code = ev->custom_code;
                custom_opcode_g.flags = ev->custom_flags;
                custom_opcode_g.op_rules = ev->custom_op_rules;
                custom_opcode_g.no = ev->custom_no;
            }
            sequence_point_follows = ev->seq_point;
            assembleg_instruction(&ev->ai);
        }
    }

    cur_emit.replaying = FALSE;
    cur_emit.capturing = FALSE;
    cur_emit.event_count = 0;
}

/* ------------------------------------------------------------------------- */
/*   Support for the LLVM lowering path (llvm_lower.c).                       */
/*                                                                            */
/*   When a routine is successfully optimized, the lowerer builds a complete  */
/*   product. Its commit discards the captured events and refills the buffer   */
/*   with the lowered instruction stream; asm.c then replays that buffer       */
/*   exactly as it would the original.                                        */
/* ------------------------------------------------------------------------- */

static void llvm_buffer_reset(void)
{   cur_emit.event_count = 0;
    execution_never_reaches_here = EXECSTATE_REACHABLE;
    sequence_point_follows = FALSE;
}

static void llvm_buffer_append_instruction(const assembly_instruction *AI2)
{   opcodeg opco = internal_number_to_opcode_g(AI2->internal_number);
    llvm_capture_instruction(AI2);
    shadow_note_instruction(AI2, &opco);
}

static void llvm_buffer_append_label(int n)
{   llvm_capture_label(n);
    asm_parser_note_label();
}

static void llvm_buffer_append_bytes(int n)
{   llvm_capture_bytes(n);
}

static int llvm_commit_operand_type_valid(int type)
{
    switch (type) {
    case CONSTANT_OT:
    case HALFCONSTANT_OT:
    case BYTECONSTANT_OT:
    case ZEROCONSTANT_OT:
    case DEREFERENCE_OT:
    case GLOBALVAR_OT:
    case LOCALVAR_OT:
        return TRUE;
    default:
        return FALSE;
    }
}

static int llvm_commit_store_operand_valid(const assembly_operand *op)
{
    return op->type != CONSTANT_OT && op->type != HALFCONSTANT_OT
        && op->type != BYTECONSTANT_OT;
}

static int llvm_commit_instruction_valid(const llvm_lowered_event *event)
{
    const assembly_instruction *ai = &event->ai;
    int opcode_count = (int)(sizeof(opcodes_table_g) / sizeof(opcodeg));
    int flags, expected, i;

    if (ai->operand_count < 0 || ai->operand_count > 8)
        return FALSE;
    if (event->custom_valid) {
        if (ai->internal_number != -1
            || event->custom_no != ai->operand_count)
            return FALSE;
        flags = event->custom_flags;
        expected = event->custom_no;
    }
    else {
        if (ai->internal_number < 0 || ai->internal_number >= opcode_count)
            return FALSE;
        flags = opcodes_table_g[ai->internal_number].flags;
        expected = opcodes_table_g[ai->internal_number].no;
    }
    if (ai->operand_count != expected)
        return FALSE;
    if (((flags & Br) && expected < 1)
        || ((flags & St) && expected < ((flags & Br) ? 2 : 1))
        || ((flags & St2) && expected < 2))
        return FALSE;

    for (i = 0; i < ai->operand_count; i++) {
        const assembly_operand *op = &ai->operand[i];
        int is_branch = (flags & Br) && i == ai->operand_count - 1;
        int is_store = (flags & St)
            && i == ai->operand_count - ((flags & Br) ? 2 : 1);
        int is_store2 = (flags & St2) && i == ai->operand_count - 2;

        if (!llvm_commit_operand_type_valid(op->type))
            return FALSE;
        if (is_branch) {
            if (op->type != CONSTANT_OT || op->marker != BRANCH_MV)
                return FALSE;
            if (op->value < 0 && op->value != -2
                && op->value != -3 && op->value != -4)
                return FALSE;
        }
        else if (op->marker >= BRANCH_MV && op->marker < BRANCHMAX_MV)
            return FALSE;
        if ((is_store || is_store2) && !llvm_commit_store_operand_valid(op))
            return FALSE;
        if (op->marker && (op->type == HALFCONSTANT_OT
            || op->type == BYTECONSTANT_OT || op->type == ZEROCONSTANT_OT))
            return FALSE;
    }
    return TRUE;
}

/* Commit a complete lowerer product. Product labels are private indexes, so
   validation and allocation happen here; no recoverable operation follows the
   header patch and buffer replacement. */
extern int llvm_commit_lowered_routine(const llvm_lowered_routine *routine)
{
    int *label_map;
    unsigned char *label_defined;
    int i, j;

    if (!routine || routine->required_local_count < no_locals
        || routine->event_count < 0 || routine->label_count < 0)
        return FALSE;

    label_map = routine->label_count
        ? malloc((size_t)routine->label_count * sizeof(*label_map)) : NULL;
    label_defined = routine->label_count
        ? calloc((size_t)routine->label_count, sizeof(*label_defined)) : NULL;
    if (routine->label_count && (!label_map || !label_defined))
        fatalerror("Out of memory committing lowered routine labels");

    /* Validate the whole product before touching assembler state. */
    for (i = 0; i < routine->event_count; i++) {
        const llvm_lowered_event *event = &routine->events[i];
        if (event->kind == LLVM_LOWER_EVENT_LABEL) {
            if (event->label < 0 || event->label >= routine->label_count
                || label_defined[event->label]) {
                free(label_map);
                free(label_defined);
                return FALSE;
            }
            label_defined[event->label] = TRUE;
        }
        else if (event->kind == LLVM_LOWER_EVENT_INSTRUCTION) {
            if (!llvm_commit_instruction_valid(event)) {
                free(label_map);
                free(label_defined);
                return FALSE;
            }
            for (j = 0; j < event->ai.operand_count; j++) {
                const assembly_operand *op = &event->ai.operand[j];
                if (op->marker == BRANCH_MV && op->value >= 0
                    && op->value >= routine->label_count) {
                    free(label_map);
                    free(label_defined);
                    return FALSE;
                }
            }
        }
        else if (event->kind == LLVM_LOWER_EVENT_BYTES) {
            if (event->bytes_index < 0
                || event->bytes_index >= code_byte_blob_count) {
                free(label_map);
                free(label_defined);
                return FALSE;
            }
        }
        else {
            free(label_map);
            free(label_defined);
            return FALSE;
        }
    }
    for (i = 0; i < routine->event_count; i++) {
        const llvm_lowered_event *event = &routine->events[i];
        if (event->kind != LLVM_LOWER_EVENT_INSTRUCTION) continue;
        for (j = 0; j < event->ai.operand_count; j++) {
            const assembly_operand *op = &event->ai.operand[j];
            if (op->marker == BRANCH_MV && op->value >= 0
                && !label_defined[op->value]) {
                free(label_map);
                free(label_defined);
                return FALSE;
            }
        }
    }

    if (!llvm_patch_routine_locals(routine->required_local_count)) {
        free(label_map);
        free(label_defined);
        return FALSE;
    }

    llvm_buffer_reset();
    for (i = 0; i < routine->label_count; i++)
        label_map[i] = alloc_label();

    for (i = 0; i < routine->event_count; i++) {
        const llvm_lowered_event *event = &routine->events[i];
        if (event->kind == LLVM_LOWER_EVENT_LABEL) {
            llvm_buffer_append_label(label_map[event->label]);
        }
        else if (event->kind == LLVM_LOWER_EVENT_BYTES) {
            llvm_buffer_append_bytes(event->bytes_index);
        }
        else {
            assembly_instruction ai = event->ai;
            for (j = 0; j < ai.operand_count; j++)
                if (ai.operand[j].marker == BRANCH_MV
                    && ai.operand[j].value >= 0)
                    ai.operand[j].value = label_map[ai.operand[j].value];
            if (event->custom_valid)
                glulx_set_custom_opcode(event->custom_code,
                    event->custom_flags, event->custom_no);
            llvm_buffer_append_instruction(&ai);
        }
    }

    free(label_map);
    free(label_defined);
    return TRUE;
}

/* Reverse lookup for the opaque-call naming scheme (@i6.<opcode name>). */
extern int32 glulx_opcode_by_name(const char *name)
{   int32 i;
    int32 count = (int32)(sizeof(opcodes_table_g)/sizeof(opcodeg));
    for (i = 0; i < count; i++)
        if (strcmp((const char *)opcodes_table_g[i].name, name) == 0)
            return i;
    return -1;
}

/* The Glulx routine header (type byte, locals-format list, and the
   stack-arg count copy for C0 functions) is emitted into the holding area
   before the routine body is captured. If lowering needs more local slots
   than the source declared, the header must be rewritten; these record
   where it is so llvm_patch_routine_locals() can rewind and re-emit it. */
static int llvm_patch_routine_locals(int newcount)
{   int i;

    /* If anything else landed in the holding area since the header (it
       never should), rewriting would corrupt it; the caller falls back. */
    if (zcode_ha_size != cur_emit.header_ha_end)
        return FALSE;

    zmachine_pc -= (zcode_ha_size - cur_emit.header_ha_start);
    zcode_ha_size = cur_emit.header_ha_start;

    byteout(cur_emit.header_stackargs ? 0xC0 : 0xC1, 0);
    i = newcount;
    while (i) {
        int j = i;
        if (j > 255)
            j = 255;
        byteout(4, 0);
        byteout(j, 0);
        i -= j;
    }
    byteout(0, 0);
    byteout(0, 0);
    if (cur_emit.header_stackargs) {
        /* @copy sp _vararg_count; */
        byteout(0x40, 0); byteout(0x98, 0); byteout(0x00, 0);
    }
    cur_emit.header_ha_end = zcode_ha_size;
    return TRUE;
}

/* ========================================================================= */
/*   The assembler itself does four things:                                  */
/*                                                                           */
/*       assembles instructions                                              */
/*       sets label N to the current code position                           */
/*       assembles routine headers                                           */
/*       assembles routine ends                                              */
/* ------------------------------------------------------------------------- */

/* This is for Z-code only. */
static void write_operand(assembly_operand op)
{   int32 j;
    j=op.value;
    switch(op.type)
    {   case LONG_CONSTANT_OT:
            byteout(j/256, op.marker); byteout(j%256, 0); return;
        case SHORT_CONSTANT_OT:
            if (op.marker == 0)
                byteout(j, 0);
            else
                byteout(j, 0x80 + op.marker);
            return;
        case VARIABLE_OT:
            byteout(j, 0); return;
        case CONSTANT_OT:
        case HALFCONSTANT_OT:
        case BYTECONSTANT_OT:
        case ZEROCONSTANT_OT:
        case SYSFUN_OT:
        case DEREFERENCE_OT:
        case LOCALVAR_OT:
        case GLOBALVAR_OT:
            compiler_error("Glulx OT in Z-code assembly operand.");
            return;
    }
}

#define MAX_TRACE_STRING_LEN (35)

extern void assemblez_instruction(const assembly_instruction *AI)
{
    int32 operands_pc;
    int32 start_pc;
    int32 offset, j, topbits=0, types_byte1, types_byte2;
    int operand_rules, min=0, max=0, no_operands_given, at_seq_point = FALSE;
    assembly_operand o1, o2;
    opcodez opco;

    ASSERT_ZCODE();

    if (execution_never_reaches_here) {
        if (!(execution_never_reaches_here & EXECSTATE_NOWARN)) {
            warning("This statement can never be reached");
            /* only show the warning once */
            execution_never_reaches_here |= EXECSTATE_NOWARN;
        }
        return;
    }

    offset = zmachine_pc;

    no_instructions++;

    if (asm_parser_take_sequence_point())
    {   at_seq_point = TRUE;
        if (debugfile_switch)
        {
            ensure_memory_list_available(&sequence_points_memlist, next_sequence_point+1);
            sequence_points[next_sequence_point].label = next_label;
            sequence_points[next_sequence_point].location =
                statement_debug_location;
            set_label_offset(alloc_label(), zmachine_pc);
        }
        next_sequence_point++;
    }

    opco = internal_number_to_opcode_z(AI->internal_number);
    if (opco.version1==0)
    {   error_named("Opcode unavailable in this Z-machine version",
            opcode_name_z(AI->internal_number));
        return;
    }

    operand_rules = opco.op_rules;
    asm_parser_note_opcode((opco.flags & Rf) != 0);

    if (opco.flags2_set != 0) flags2_requirements[opco.flags2_set] = 1;

    no_operands_given = AI->operand_count;

    if ((opco.no == TWO) && ((no_operands_given==3)||(no_operands_given==4)))
        opco.no = VAR;

    /* 1. Write the opcode byte(s) */

    start_pc = zcode_ha_size;

    switch(opco.no)
    {   case VAR_LONG: topbits=0xc0; min=0; max=8; break;
        case VAR:      topbits=0xc0; min=0; max=4; break;
        case ZERO:     topbits=0xb0; min=0; max=0; break;
        case ONE:      topbits=0x80; min=1; max=1; break;
        case TWO:      topbits=0x00; min=2; max=2; break;
        case EXT:      topbits=0x00; min=0; max=4;
                       byteout(0xbe, 0); opco.no=VAR; break;
        case EXT_LONG: topbits=0x00; min=0; max=8;
                       byteout(0xbe, 0); opco.no=VAR_LONG; break;
    }
    byteout(opco.code + topbits, 0);

    operands_pc = zcode_ha_size;

    /* 2. Dispose of the special rules LABEL and TEXT */

    if (operand_rules==LABEL)
    {   j = (AI->operand[0]).value;
        asm_parser_note_branch(j);
        byteout(j/256, JUMP_MV); byteout(j%256, 0);
        goto Instruction_Done;
    }

    if (operand_rules==TEXT)
    {   int32 i;
        j = translate_text(-1, AI->text, STRCTX_GAMEOPC);
        if (j < 0) {
            error("text translation failed");
            j = 0;
        }
        ensure_memory_list_available(&zcode_markers_memlist, zcode_ha_size+j);
        ensure_memory_list_available(&zcode_holding_area_memlist, zcode_ha_size+j);
        for (i=0; i<j; i++) {
            zcode_holding_area[zcode_ha_size] = translated_text[i];
            zcode_markers[zcode_ha_size] = 0;
            zcode_ha_size++;
        }
        zmachine_pc += j;
        goto Instruction_Done;
    }

    /* 3. Sort out the operands */

    if ((no_operands_given < min) || (no_operands_given > max))
        goto OpcodeSyntaxError;

    switch(opco.no)
    {   case VAR:
        case VAR_LONG:
            byteout(0, 0);
            if (opco.no == VAR_LONG) byteout(0, 0);
            types_byte1=0xff; types_byte2=0xff;
            for (j=0; j<no_operands_given; j++)
            {   int multi=0, mask=0;
                switch(j)
                {   case 0: case 4: multi=0x40; mask=0xc0; break;
                    case 1: case 5: multi=0x10; mask=0x30; break;
                    case 2: case 6: multi=0x04; mask=0x0c; break;
                    case 3: case 7: multi=0x01; mask=0x03; break;
                }
                o1 = AI->operand[j];
                write_operand(o1);
                if (j<4)
                    types_byte1 = (types_byte1 & (~mask)) + o1.type*multi;
                else
                    types_byte2 = (types_byte2 & (~mask)) + o1.type*multi;
            }
            zcode_holding_area[operands_pc]=types_byte1;
            if (opco.no == VAR_LONG) zcode_holding_area[operands_pc+1]=types_byte2;
            break;

        case ONE:
            o1 = AI->operand[0];
            zcode_holding_area[start_pc] += o1.type*0x10;
            write_operand(o1);
            break;

        case TWO:
            o1 = AI->operand[0];
            o2 = AI->operand[1];

            /* Transfer to VAR form if either operand is a long constant */

            if ((o1.type==LONG_CONSTANT_OT)||(o2.type==LONG_CONSTANT_OT))
            {   zcode_holding_area[start_pc] += 0xc0;
                byteout(o1.type*0x40 + o2.type*0x10 + 0x0f, 0);
            }
            else
            {   if (o1.type==VARIABLE_OT) zcode_holding_area[start_pc] += 0x40;
                if (o2.type==VARIABLE_OT) zcode_holding_area[start_pc] += 0x20;
            }
            write_operand(o1);
            write_operand(o2);
            break;
    }

    /* 4. Assemble a Store destination, if needed */

    if ((AI->store_variable_number) != -1)
    {   if (AI->store_variable_number >= MAX_LOCAL_VARIABLES+MAX_ZCODE_GLOBAL_VARS) {
            goto OpcodeSyntaxError;
        }
        o1.type = VARIABLE_OT;
        o1.value = AI->store_variable_number;
        variables[o1.value].usage = TRUE;
        o1.marker = 0;

        /*  Note that variable numbers 249 to 255 (i.e. globals 233 to 239)
            are used as scratch workspace, so need no mapping between
            modules and story files: nor do local variables 0 to 15.
            (Modules no longer exist but why drop a good comment.) */
        /*  (If COMPACT_GLOBALS is set, the scratch workspace is moved
            to beginning of the globals area.) */

        if ((o1.value >= MAX_LOCAL_VARIABLES) && (o1.value < zcode_highest_allowed_global))
            o1.marker = VARIABLE_MV;
        write_operand(o1);
    }

    /* 5. Assemble a branch, if needed */

    if (AI->branch_label_number != -1)
    {   int32 addr, long_form;
        int branch_on_true = (AI->branch_flag)?1:0;
        asm_parser_note_branch(AI->branch_label_number);
        switch (AI->branch_label_number)
        {   case -2: addr = 2; branch_on_true = 0; long_form = 0; break;
                                                 /* branch nowhere, carry on */
            case -3: addr = 0; long_form = 0; break;  /* rfalse on condition */
            case -4: addr = 1; long_form = 0; break;  /* rtrue on condition */
            default:
                long_form = 1; addr = AI->branch_label_number;
                break;
        }
        if (addr > 0x7fff) fatalerror("Too many branch points in routine.");
        if (long_form==1)
        {
            int marker = BRANCH_MV + (zmachine_pc - offset);
            if (marker >= BRANCHMAX_MV)
                fatalerror("Branch instruction too long.");
            byteout(branch_on_true*0x80 + addr/256, marker);
            byteout(addr%256, 0);
        }
        else
        {
            byteout(branch_on_true*0x80+ 0x40 + (addr&0x3f), 0);
        }
    }

    Instruction_Done:

    if (asm_trace_level > 0)
    {   int i;
        printf("%5d  +%05lx %3s %-12s ", ErrorReport.line_number,
            ((long int) offset),
            (at_seq_point)?"<*>":"   ", opco.name);

        if ((AI->internal_number == print_zc)
            || (AI->internal_number == print_ret_zc))
        {   printf("\"");
            for (i=0;(AI->text)[i]!=0 && i<MAX_TRACE_STRING_LEN; i++) {
                if ((AI->text)[i] == 1) {
                    /* This text has been overwritten with an abbreviation
                       marker. Print "<ABBR>" for the first null character
                       only.
                       (Unimportant bug: two adjacent abbreviations only
                       print one "<ABBR>" flag.) */
                    if (!(i>0 && (AI->text)[i-1] == 1))
                        printf("<ABBR>");
                    continue;
                }
                printf("%c",(AI->text)[i]);
            }
            if (i == MAX_TRACE_STRING_LEN) printf("...");
            printf("\"");
        }

        for (i=0; i<AI->operand_count; i++)
        {   if ((i==0) && (opco.op_rules == VARIAB))
            {   if ((AI->operand[0]).type == VARIABLE_OT)
                {   printf("["); print_operand_z(&AI->operand[i], TRUE); }
                else
                    printf("%s", variable_name((AI->operand[0]).value));
            }
            else
            if ((i==0) && (opco.op_rules == LABEL))
            {   printf("L%d", AI->operand[0].value);
            }
            else print_operand_z(&AI->operand[i], TRUE);
            printf(" ");
        }
        if (AI->store_variable_number != -1)
        {   assembly_operand AO;
            printf("-> ");
            AO.type = VARIABLE_OT; AO.value = AI->store_variable_number;
            print_operand_z(&AO, TRUE); printf(" ");
        }

        switch(AI->branch_label_number)
        {   case -4: printf("rtrue if %s", (AI->branch_flag)?"TRUE":"FALSE");
                break;
            case -3: printf("rfalse if %s", (AI->branch_flag)?"TRUE":"FALSE");
                break;
            case -2: printf("(no branch)"); break;
            case -1: break;
            default:
                printf("to L%d if %s", AI->branch_label_number,
                   (AI->branch_flag)?"TRUE":"FALSE"); break;
        }

        if (asm_trace_level>=2)
        {   for (j=0;start_pc<zcode_ha_size;
                 j++, start_pc++)
            {   if (j%16==0) printf("\n                               ");
                if (zcode_markers[start_pc] & 0x7f)
                    printf("{%s}", describe_mv_short(zcode_markers[start_pc] & 0x7f));
                printf("%02x ", zcode_holding_area[start_pc]);
            }
        }
        printf("\n");
    }

    return;

    OpcodeSyntaxError:

    make_opcode_syntax_z(opco);
    error_named("Assembly mistake: syntax is", opcode_syntax_string);
}

static void assembleg_macro(const assembly_instruction *AI)
{
    int ix, no_operands_given;
    opcodeg opco;
    assembly_operand AMO_0, AMO_1, AMO_2;
    
    /* validate macro syntax first */
    
    opco = internal_number_to_opmacro_g(AI->internal_number);
    no_operands_given = AI->operand_count;
    
    if (no_operands_given != opco.no)
        goto OpcodeSyntaxError;
    
    for (ix = 0; ix < no_operands_given; ix++) {
        int type = AI->operand[ix].type;
        if ((opco.flags & St) 
            && ((!(opco.flags & Br) && (ix == no_operands_given-1))
            || ((opco.flags & Br) && (ix == no_operands_given-2)))) {
            if (is_constant_ot(type)) {
                error("*** assembly macro tried to store to a constant ***");
                goto OpcodeSyntaxError; 
            }
        }
        if ((opco.flags & St2) 
            && (ix == no_operands_given-2)) {
            if (is_constant_ot(type)) {
              error("*** assembly macro tried to store to a constant ***");
              goto OpcodeSyntaxError; 
            }
        }
    }
    
    /* Expand the macro.
       The assembleg_() functions overwrite AI, so we need to copy out
       its operands before we call them. */
    
    switch (opco.code) {
        case pull_gm:   /* @pull STORE */
            AMO_0 = AI->operand[0];
            assembleg_store(AMO_0, stack_pointer);
            break;
        
        case push_gm:   /* @push LOAD */
            AMO_0 = AI->operand[0];
            assembleg_store(stack_pointer, AMO_0);
            break;

        case dload_gm:   /* @dload LOAD STORELO STOREHI */
            AMO_0 = AI->operand[0];
            AMO_1 = AI->operand[1];
            AMO_2 = AI->operand[2];
            if ((AMO_0.type == LOCALVAR_OT) && (AMO_0.value == 0)) {
                /* addr is on the stack */
                assembleg_store(temp_var3, stack_pointer);
                assembleg_3(aload_gc, temp_var3, one_operand, AMO_1);
                assembleg_3(aload_gc, temp_var3, zero_operand, AMO_2);
            }
            else {
                assembleg_3(aload_gc, AMO_0, one_operand, AMO_1);
                assembleg_3(aload_gc, AMO_0, zero_operand, AMO_2);
            }
            break;

        case dstore_gm:   /* @dload LOAD LOADHI LOADLO */
            AMO_0 = AI->operand[0];
            AMO_1 = AI->operand[1];
            AMO_2 = AI->operand[2];
            if ((AMO_0.type == LOCALVAR_OT) && (AMO_0.value == 0)) {
                /* addr is on the stack */
                assembleg_store(temp_var3, stack_pointer);
                assembleg_3(astore_gc, temp_var3, zero_operand, AMO_1);
                assembleg_3(astore_gc, temp_var3, one_operand, AMO_2);
            }
            else {
                assembleg_3(astore_gc, AMO_0, zero_operand, AMO_1);
                assembleg_3(astore_gc, AMO_0, one_operand, AMO_2);
            }
            break;
        
        default:
            compiler_error("Invalid Glulx assembly macro");
            break;
    }
    
    return;
    
    OpcodeSyntaxError:
    
    make_opcode_syntax_g(opco);
    error_named("Assembly mistake: syntax is", opcode_syntax_string);
}

extern void assembleg_instruction(const assembly_instruction *AI)
{
    int32 opmodes_pc;
    int32 start_pc;
    int32 offset, j;
    int no_operands_given, at_seq_point = FALSE;
    int ix, k;
    opcodeg opco;

    ASSERT_GLULX();

    /* Single-writer flip (I6_LLVM_PARSER_WRITER=direct): while the direct
       backend writes the parser state, the classic stream is neither
       stored (shadow retention is forced off) nor gated on reachability --
       the direct build has already advanced the state past this
       instruction's source position, so the gate would misfire. */
    if (cur_emit.capturing && !cur_emit.replaying
        && llvm_direct_is_parser_writer()) {
        if (LLVM_CODEGEN && AI->internal_number == jumpabs_gc)
            warning("LLVM optimization does not preserve generated code "
                "addresses used by @jumpabs");
        return;
    }

    if (execution_never_reaches_here) {
        if (!(execution_never_reaches_here & EXECSTATE_NOWARN)) {
            warning("This statement can never be reached");
            /* only show the warning once */
            execution_never_reaches_here |= EXECSTATE_NOWARN;
        }
        return;
    }

    if (cur_emit.capturing && !cur_emit.replaying) {
        opcodeg capture_opco = internal_number_to_opcode_g(AI->internal_number);
        if (LLVM_CODEGEN && AI->internal_number == jumpabs_gc)
            warning("LLVM optimization does not preserve generated code "
                "addresses used by @jumpabs");
        /* Storage first: the event snapshots sequence_point_follows and
           execution_never_reaches_here before bookkeeping consumes them. */
        if (cur_emit.shadow_store)
            llvm_capture_instruction(AI);
        shadow_note_instruction(AI, &capture_opco);
        return;
    }

    offset = zmachine_pc;

    no_instructions++;

    if (asm_parser_take_sequence_point())
    {   at_seq_point = TRUE;
        if (debugfile_switch)
        {
            ensure_memory_list_available(&sequence_points_memlist, next_sequence_point+1);
            sequence_points[next_sequence_point].label = next_label;
            sequence_points[next_sequence_point].location =
                statement_debug_location;
            set_label_offset(alloc_label(), zmachine_pc);
        }
        next_sequence_point++;
    }

    opco = internal_number_to_opcode_g(AI->internal_number);

    asm_parser_note_opcode((opco.flags & Rf) != 0);

    if (opco.op_rules & GOP_Unicode) {
        uses_unicode_features = TRUE;
    }
    if (opco.op_rules & GOP_MemHeap) {
        uses_memheap_features = TRUE;
    }
    if (opco.op_rules & GOP_Acceleration) {
        uses_acceleration_features = TRUE;
    }
    if (opco.op_rules & GOP_Float) {
        uses_float_features = TRUE;
    }
    if (opco.op_rules & GOP_ExtUndo) {
        uses_extundo_features = TRUE;
    }
    if (opco.op_rules & GOP_Double) {
        uses_double_features = TRUE;
    }

    no_operands_given = AI->operand_count;

    /* 1. Write the opcode byte(s) */

    start_pc = zcode_ha_size; 

    if (opco.code < 0x80) {
        byteout(opco.code, 0);
    }
    else if (opco.code < 0x4000) {
        byteout(((opco.code >> 8) & 0xFF) | 0x80, 0);
        byteout((opco.code & 0xFF), 0);
    }
    else {
        byteout(((opco.code >> 24) & 0xFF) | 0xC0, 0);
        byteout(((opco.code >> 16) & 0xFF), 0);
        byteout(((opco.code >> 8) & 0xFF), 0);
        byteout(((opco.code) & 0xFF), 0);
    }

    /* ... and the operand addressing modes. There's one byte for
       every two operands (rounded up). We write zeroes for now; 
       when the operands are written, we'll go back and fix them. */

    opmodes_pc = zcode_ha_size;

    for (ix=0; ix<opco.no; ix+=2) {
        byteout(0, 0);
    }

    /* 2. Dispose of the special rules */
    /* There aren't any in Glulx. */

    /* 3. Sort out the operands */

    if (no_operands_given != opco.no) {
        goto OpcodeSyntaxError;
    }

    for (ix=0; ix<no_operands_given; ix++) {
        int marker = AI->operand[ix].marker;
        int type = AI->operand[ix].type;
        k = AI->operand[ix].value;

        if ((opco.flags & Br) && (ix == no_operands_given-1)) {
            if (!(marker >= BRANCH_MV && marker < BRANCHMAX_MV)) {
                compiler_error("Assembling branch without BRANCH_MV marker");
                goto OpcodeSyntaxError; 
            }
            asm_parser_note_branch(k);
            if (k == -2) {
                k = 2; /* branch no-op */
                type = BYTECONSTANT_OT;
                marker = 0;
            }
            else if (k == -3) {
                k = 0; /* branch return 0 */
                type = ZEROCONSTANT_OT;
                marker = 0;
            }
            else if (k == -4) {
                k = 1; /* branch return 1 */
                type = BYTECONSTANT_OT;
                marker = 0;
            }
            else {
                /* branch to label k */
                j = (zcode_ha_size - opmodes_pc);
                j = 2*j - ix;
                marker = BRANCH_MV + j;
                if (!(marker >= BRANCH_MV && marker < BRANCHMAX_MV)) {
                    error("*** branch marker too far from opmode byte ***");
                    goto OpcodeSyntaxError; 
                }
            }
        }
        if ((opco.flags & St) 
            && ((!(opco.flags & Br) && (ix == no_operands_given-1))
                || ((opco.flags & Br) && (ix == no_operands_given-2)))) {
            if (type == BYTECONSTANT_OT || type == HALFCONSTANT_OT
                || type == CONSTANT_OT) {
                error("*** instruction tried to store to a constant ***");
                goto OpcodeSyntaxError; 
            }
        }
        if ((opco.flags & St2) 
            && (ix == no_operands_given-2)) {
            if (type == BYTECONSTANT_OT || type == HALFCONSTANT_OT
                || type == CONSTANT_OT) {
                error("*** instruction tried to store to a constant ***");
                goto OpcodeSyntaxError; 
            }
        }

        if (marker && (type == HALFCONSTANT_OT 
                       || type == BYTECONSTANT_OT
                       || type == ZEROCONSTANT_OT)) {
            compiler_error("Assembling marker in less than 32-bit constant.");
            /* Actually we should store marker|0x80 for a byte constant,
               but let's hold off on that. */
        }

        switch (type) {
        case LONG_CONSTANT_OT:
        case SHORT_CONSTANT_OT:
        case VARIABLE_OT:
            j = 0;
            compiler_error("Z-code OT in Glulx assembly operand.");
            break;
        case CONSTANT_OT:
            j = 3;
            byteout((k >> 24) & 0xFF, marker);
            byteout((k >> 16) & 0xFF, 0);
            byteout((k >> 8) & 0xFF, 0);
            byteout((k & 0xFF), 0);
            break;
        case HALFCONSTANT_OT:
            j = 2;
            byteout((k >> 8) & 0xFF, marker);
            byteout((k & 0xFF), 0);
            break;
        case BYTECONSTANT_OT:
            j = 1;
            byteout((k & 0xFF), marker);
            break;
        case ZEROCONSTANT_OT:
            j = 0;
            break;
        case DEREFERENCE_OT:
            j = 7;
            byteout((k >> 24) & 0xFF, marker);
            byteout((k >> 16) & 0xFF, 0);
            byteout((k >> 8) & 0xFF, 0);
            byteout((k & 0xFF), 0);
            break;
        case GLOBALVAR_OT:
            /* Global variable -- a constant address. */
            k -= MAX_LOCAL_VARIABLES;
            if (/* DISABLES CODE */ (0)) {
                /* We could write the value as a marker and patch it later... */
                j = 7;
                byteout(((k) >> 24) & 0xFF, VARIABLE_MV);
                byteout(((k) >> 16) & 0xFF, 0);
                byteout(((k) >> 8) & 0xFF, 0);
                byteout(((k) & 0xFF), 0);
            }
            else {
                /* ...but it's more efficient to write it as a RAM operand,
                   which can be 1, 2, or 4 bytes. Remember that global variables
                   are the very first thing in RAM. */
                k = k * 4; /* each variable is four bytes */
                if (k <= 255) {
                    j = 13;
                    byteout(((k) & 0xFF), 0);
                }
                else if (k <= 65535) {
                    j = 14;
                    byteout(((k) >> 8) & 0xFF, 0);
                    byteout(((k) & 0xFF), 0);
                }
                else {
                    j = 15;
                    byteout(((k) >> 24) & 0xFF, 0);
                    byteout(((k) >> 16) & 0xFF, 0);
                    byteout(((k) >> 8) & 0xFF, 0);
                    byteout(((k) & 0xFF), 0);       
                }
            }
            break;
        case LOCALVAR_OT:
            if (k == 0) {
                /* Stack-pointer magic variable */
                j = 8; 
            }
            else {
                /* Local variable -- a byte or short offset from the
                   frame pointer. It's an unsigned offset, so we can
                   fit up to long 63 (offset 4*63) in a byte. */
                if ((k-1) < 64) {
                    j = 9;
                    byteout((k-1)*4, 0);
                }
                else {
                    j = 10;
                    byteout((((k-1)*4) >> 8) & 0xFF, 0);
                    byteout(((k-1)*4) & 0xFF, 0);
                }
            }
            break;
        default:
            j = 0;
            break;
        }

        if (ix & 1)
            j = (j << 4);
        zcode_holding_area[opmodes_pc+ix/2] |= j;
    }

    /* Print assembly trace. */
    if (asm_trace_level > 0) {
        int i;
        printf("%5d  +%05lx %3s %-12s ", ErrorReport.line_number,
               ((long int) offset),
               (at_seq_point)?"<*>":"   ", opco.name);
        for (i=0; i<AI->operand_count; i++) {
            if ((opco.flags & Br) && (i == opco.no-1)) {
                if (AI->operand[i].value == -4)
                    printf("to rtrue");
                else if (AI->operand[i].value == -3)
                    printf("to rfalse");
                else
                    printf("to L%d", AI->operand[i].value);
            }
            else {
                print_operand_g(&AI->operand[i], TRUE);
            }
            printf(" ");
        }

        if (asm_trace_level>=2) {
            for (j=0;
                 start_pc<zcode_ha_size;
                 j++, start_pc++) {
                if (j%16==0) printf("\n                               ");
                if (/* DISABLES CODE */ (0)) {
                    printf("%02x ", zcode_holding_area[start_pc]);
                }
                else {
                    if (zcode_markers[start_pc])
                        printf("{%s}", describe_mv_short(zcode_markers[start_pc]));
                    printf("%02x", zcode_holding_area[start_pc]);
                    printf(" ");
                }
            }
        }
        printf("\n");
    }

    return;

    OpcodeSyntaxError:

    make_opcode_syntax_g(opco);
    error_named("Assembly mistake: syntax is", opcode_syntax_string);
}

/* Set up this label at zmachine_pc.
   This resets the execution_never_reaches_here flag, since every label
   is assumed to be reachable. 
   However, if STRIP_UNREACHABLE_LABELS and EXECSTATE_ENTIRE are both set,
   that's not true. The entire statement is being skipped, so we can safely
   skip all unused labels within it.
   ("Unused" meaning there are no forward jumps to the label. We can't
   do anything about *backward* jumps because we haven't seen them yet!)
   (If STRIP_UNREACHABLE_LABELS is not set, the ENTIRE flag is ignored.)
*/
extern void assemble_label_no(int n)
{
    int inuse = (n >= 0 && n < labeluse_size && labeluse[n]);
    
    if ((!inuse) && (execution_never_reaches_here & EXECSTATE_ENTIRE) && STRIP_UNREACHABLE_LABELS) {
        /* We're not going to compile this label at all. Set a negative
           offset, which will trip an error if this label is jumped to. */
        set_label_offset(n, -1);
        return;
    }

    if (cur_emit.capturing && !cur_emit.replaying) {
        if (cur_emit.shadow_store)
            llvm_capture_label(n);
    }
    else {
        if (asm_trace_level > 0)
            printf("%5d  +%05lx    .L%d\n", ErrorReport.line_number,
                ((long int) zmachine_pc), n);
        set_label_offset(n, zmachine_pc);
    }
    /* Under the single-writer flip the direct backend's label binds set
       reachability; classic's internal labels must not clobber it. */
    if (!llvm_direct_is_parser_writer())
        asm_parser_note_label();
}

/* This is the same as assemble_label_no, except we only set up the label
   if there has been a forward branch to it.
   Returns whether the label is created.
   Only use this for labels which never have backwards branches!
*/
extern int assemble_forward_label_no(int n)
{
    if (n >= 0 && n < labeluse_size && labeluse[n]) {
        assemble_label_no(n);
        return TRUE;
    }
    else {
        /* There were no forward branches to this label and we promise
           there will be no backwards branches to it. Set a negative
           offset, which will trip an error if we break our promise. */
        set_label_offset(n, -1);
        return FALSE;
    }
}

extern void define_symbol_label(int symbol)
{
    /* The symbol type should be LABEL_T. */
    int label = symbols[symbol].value;
    if (label < 0 || label >= next_label)
        fatalerror("Called define_symbol_label on unallocated label");
    labels[label].symbol = symbol;
}

/* ------------------------------------------------------------------------- */
/*   Deferred lowering (end-of-pass emission).                               */
/*                                                                           */
/*   When active, no routine is written into the code area during parsing.   */
/*   Each finished routine is stashed -- its captured stream and, for a      */
/*   direct routine, a handle to its retained IR module -- and the whole     */
/*   program's routines are lowered, addressed, and emitted in one pass      */
/*   after parsing and the veneer are complete. Routine addresses are        */
/*   therefore assigned at end of pass, which every reference already        */
/*   resolves through the routine symbol (SYMBOL_MV / ROUTINE_T), so the     */
/*   emitted story is byte-identical to eager emission.                      */
/*                                                                           */
/*   Gated off for modes whose routines cannot be deferred: Z-code, debug/   */
/*   infix builds (sequence points don't survive reordering), and dead-      */
/*   routine stripping (which records emission PCs at parse time).           */
/*   Asterisk-traced routines (and -g builds) DO defer: their runtime trace  */
/*   preamble is ordinary captured code, they just take no direct IR.        */
/*                                                                           */
/*   The decision is LATCHED once per pass, before Main__ compiles. It must  */
/*   not be re-derived from the live switches: a mid-source 'Switches'       */
/*   directive runs after Main__ has already been stashed, and flipping the  */
/*   gate then would strand the stash (Main__ never emitted) while later     */
/*   routines emit eagerly from pc 0.                                        */
/* ------------------------------------------------------------------------- */

static int deferred_lowering_latch = -1;    /* -1 until latched by the pass */

static int deferred_lowering_wanted(void)
{
    return glulx_mode && LLVM_CODEGEN && llvm_codegen_available()
        && !debugfile_switch && !define_INFIX_switch
        && !track_unused_routines;
}

extern int deferred_lowering_active(void)
{
    return (deferred_lowering_latch >= 0)
        ? deferred_lowering_latch : deferred_lowering_wanted();
}

/* TRUE if a switch change since the latch would alter the deferral
   decision -- i.e. a 'Switches' directive tried to enable a mode the
   latched pass cannot honour. The directive handler treats this as fatal. */
extern int deferred_lowering_latch_conflict(void)
{
    return deferred_lowering_latch >= 0
        && deferred_lowering_latch != deferred_lowering_wanted();
}

typedef struct deferred_routine_s {
    int    routine_symbol;      /* symbol to receive the emitted address    */
    int    also_assign_symbol;  /* "Replace X Y": Y takes this address too,
                                   or -1 (see defer_replace_original)       */
    char  *name;                /* owned copy, for diagnostics              */
    int    no_locals;
    int    embedded_flag;
    int    stackargs;
    int    shadow_store;
    int    next_label;          /* label count reached while parsing         */
    int    ir_handle;           /* retained direct function, or -1 (classic) */
    llvm_event *events;         /* owned deep copy of the captured stream   */
    int    event_count;
} deferred_routine;

static deferred_routine *deferred_routines;
static int deferred_routine_count, deferred_routine_cap;

/* Emit a Glulx routine header (type byte, locals-format list, and the
   stack-arg count copy for C0 functions) into the holding area, recording
   its span so llvm_patch_routine_locals() can rewrite the local count. */
static void emit_glulx_routine_header(int stackargs, int locals)
{
    int i, j;
    cur_emit.header_ha_start = zcode_ha_size;
    cur_emit.header_stackargs = stackargs;
    if (stackargs) byteout(0xC0, 0); else byteout(0xC1, 0);
    i = locals;
    while (i) { j = (i > 255) ? 255 : i; byteout(4, 0); byteout(j, 0); i -= j; }
    byteout(0, 0); byteout(0, 0);
    if (stackargs) { byteout(0x40, 0); byteout(0x98, 0); byteout(0x00, 0); }
    cur_emit.header_ha_end = zcode_ha_size;
}

/* Snapshot the just-parsed routine (its captured stream deep-copied, and a
   handle to any retained direct IR) for emission at end of pass. */
static void stash_deferred_routine(int embedded_flag, int ir_handle)
{
    deferred_routine *d;
    int len;
    if (deferred_routine_count >= deferred_routine_cap) {
        int nc = deferred_routine_cap ? deferred_routine_cap * 2 : 256;
        deferred_routine *n = realloc(deferred_routines, (size_t)nc * sizeof *n);
        if (!n) fatalerror("Out of memory stashing deferred routines");
        deferred_routines = n; deferred_routine_cap = nc;
    }
    d = &deferred_routines[deferred_routine_count++];
    d->routine_symbol = routine_symbol;
    d->also_assign_symbol = -1;
    len = strlen(current_routine_name.data) + 1;
    d->name = malloc(len);
    if (!d->name) fatalerror("Out of memory stashing deferred routine name");
    memcpy(d->name, current_routine_name.data, len);
    d->no_locals = no_locals;
    d->embedded_flag = embedded_flag;
    d->stackargs = cur_emit.header_stackargs;
    d->shadow_store = cur_emit.shadow_store;
    d->next_label = next_label;
    d->ir_handle = ir_handle;
    d->event_count = cur_emit.event_count;
    if (cur_emit.event_count > 0) {
        d->events = malloc((size_t)cur_emit.event_count * sizeof(llvm_event));
        if (!d->events) fatalerror("Out of memory stashing deferred routine");
        memcpy(d->events, cur_emit.events,
            (size_t)cur_emit.event_count * sizeof(llvm_event));
    } else {
        d->events = NULL;
    }
}

/* "Replace X Y": Y must receive the address of X's *first* definition,
   which under deferred lowering does not exist until end of pass (copying
   symbols[X].value at parse time, as the eager path does, would bake the
   placeholder 0 and resolve Y to the code-area start). Attach Y to the
   just-stashed record of that first definition; emission assigns Y
   alongside the routine's own symbol. The first-definition rule is kept by
   refusing a second attachment of the same Y. */
extern void defer_replace_original(int rep_symbol)
{
    int i;
    if (deferred_routine_count == 0
        || deferred_routines[deferred_routine_count-1].routine_symbol
               != routine_symbol) {
        compiler_error("Replace target routine was not the last stashed");
        return;
    }
    if (symbols[rep_symbol].value != 0) return;
    for (i = 0; i < deferred_routine_count; i++)
        if (deferred_routines[i].also_assign_symbol == rep_symbol)
            return;
    deferred_routines[deferred_routine_count-1].also_assign_symbol
        = rep_symbol;
    /* The Replace directive defined Y as a zero CONSTANT_T. Give it its
       routine identity now, with the same placeholder value every deferred
       routine symbol carries, so references between here and end of pass
       compile as SYMBOL_MV routine operands (not a literal 0). */
    assign_symbol(rep_symbol, 0, ROUTINE_T);
}

/* End of pass: lower, address, and emit every stashed routine in the order
   it was parsed, so the code-area layout matches eager emission. */
extern void emit_deferred_routines(void)
{
    int idx;
    for (idx = 0; idx < deferred_routine_count; idx++) {
        deferred_routine *d = &deferred_routines[idx];
        int len = strlen(d->name) + 1;

        /* Restore the per-routine context the emission path reads. */
        no_locals = d->no_locals;
        ensure_memory_list_available(&current_routine_name, len);
        memcpy(current_routine_name.data, d->name, len);
        routine_symbol = d->routine_symbol;
        cur_emit.shadow_store = d->shadow_store;

        /* Load the captured stream into the working buffer. */
        cur_emit.event_count = d->event_count;
        if (d->event_count > 0) {
            ensure_memory_list_available(&cur_emit.events_memlist, d->event_count);
            memcpy(cur_emit.events, d->events,
                (size_t)d->event_count * sizeof(llvm_event));
        }

        /* Restore per-routine label state. next_label must reach the count
           parsed so the captured stream's label numbers are allocated (a
           direct routine's lowering allocates further labels above it, as in
           eager emission); labeluse[] and the offset list are rebuilt by
           replay. Reachability starts true, as assemble_routine_header sets
           it, and is driven per-instruction by the replay thereafter. */
        next_label = d->next_label; next_sequence_point = 0;
        first_label = -1; last_label = -1; labeluse_size = 0;
        execution_never_reaches_here = EXECSTATE_REACHABLE;

        /* Assign the routine's address (every reference resolves through
           this symbol value at backpatch), then emit its header. */
        routine_start_pc = zmachine_pc;
        if (d->routine_symbol >= 0)
            symbols[d->routine_symbol].value = zmachine_pc;
        if (d->also_assign_symbol >= 0)
            assign_symbol(d->also_assign_symbol, zmachine_pc, ROUTINE_T);
        emit_glulx_routine_header(d->stackargs, d->no_locals);

        /* Lower the retained direct IR (which refills the buffer with the
           lowered stream), or fall back to the captured classic stream,
           then replay and transfer. */
        {   int lowered = (d->ir_handle >= 0)
                ? llvm_lower_retained_routine(d->ir_handle) : FALSE;
            if (!lowered && !cur_emit.shadow_store) {
                error_named("Routine fell back to classic generation but no "
                    "shadow stream was retained (set "
                    "I6_LLVM_PARSER_WRITER=classic to allow fallback):",
                    d->name);
                cur_emit.event_count = 0;
            } else {
                llvm_replay_routine();
            }
        }
        transfer_routine_g();

        free(d->events); d->events = NULL;
        free(d->name);   d->name = NULL;
    }
    deferred_routine_count = 0;
    free(deferred_routines);
    deferred_routines = NULL;
    deferred_routine_cap = 0;

    /* Leave the per-routine state as eager emission would after the last
       routine, so later compilation (e.g. property-name strings, whose
       compile_string() behaviour depends on reachability) is unaffected. */
    execution_never_reaches_here = EXECSTATE_REACHABLE;
    next_label = 0; next_sequence_point = 0;
    first_label = -1; last_label = -1; labeluse_size = 0;
}

/* Assemble one asterisk-trace preamble instruction through both code
   generators, exactly as parsed inline assembly does: the direct IR
   builder must see every instruction of the routine or it would emit a
   routine missing its preamble. Branch targets arrive as the label
   number in a BRANCH_MV constant operand, matching the parse path. */
static void assembleg_traced(int internal_number, int count,
    assembly_operand a1, assembly_operand a2, assembly_operand a3)
{
    assembly_instruction AI;
    AI.internal_number = internal_number;
    AI.operand_count = count;
    AI.operand[0] = a1;
    AI.operand[1] = a2;
    AI.operand[2] = a3;
    AI.text = NULL;
    llvm_direct_glulx_assembly(&AI);
    assembleg_instruction(&AI);
}

static assembly_operand branch_operand(int label)
{
    assembly_operand AO;
    INITAO(&AO);
    AO.type = CONSTANT_OT;
    AO.value = label;
    AO.marker = BRANCH_MV;
    return AO;
}

/* The local variables must already be set up; no_locals indicates
   how many exist. */
extern int32 assemble_routine_header(int routine_asterisked, char *name,
    int embedded_flag, int the_symbol)
{   int i, rv;
    int stackargs = FALSE;
    int name_length;

    execution_never_reaches_here = EXECSTATE_REACHABLE;

    ensure_memory_list_available(&variables_memlist, MAX_LOCAL_VARIABLES);
    for (i=0; i<MAX_LOCAL_VARIABLES; i++) variables[i].usage = FALSE;

    if (no_locals >= 1
        && strcmpcis(get_local_variable_name(0), "_vararg_count")==0) {
        stackargs = TRUE;
    }

    if (veneer_mode) routine_starts_line = blank_brief_location;
    else routine_starts_line = get_brief_location(&ErrorReport);

    if (asm_trace_level > 0)
    {   printf("\n%5d  +%05lx  [ %s ", ErrorReport.line_number,
            ((long int) zmachine_pc), name);
        for (i=1; i<=no_locals; i++) printf("%s ", variable_name(i));
        printf("\n\n");
    }

    routine_start_pc = zmachine_pc;

    if (track_unused_routines) {
        /* The name of an embedded function is in a temporary buffer,
           so we shouldn't keep a reference to it. (It is sad that we
           have to know this here.) */
        char *funcname = name;
        if (embedded_flag)
            funcname = "<embedded>";

        df_note_function_start(funcname, zmachine_pc, embedded_flag,
                               routine_starts_line);
    }

    routine_symbol = the_symbol;
    name_length = strlen(name) + 1;
    ensure_memory_list_available(&current_routine_name, name_length);
    strncpy(current_routine_name.data, name, name_length);

    /*  Update the routine counter                                           */

    no_routines++;

    /*  Actually assemble the routine header into the code area; note        */
    /*  Inform doesn't support the setting of local variables to default     */
    /*  values other than 0 in V3 and V4.  (In V5+ the Z-Machine doesn't     */
    /*  provide the possibility in any case.)                                */

    if (!glulx_mode) {
        
        if (stackargs) 
            warning("Z-code does not support stack-argument function definitions.");

        byteout(no_locals, 0);

        /*  Not the packed address, but the scaled offset from code area start:  */

        rv = zmachine_pc/scale_factor;

        if (instruction_set_number<5)
            for (i=0; i<no_locals; i++) { byteout(0,0); byteout(0,0); }

        next_label = 0; next_sequence_point = 0;
        first_label = -1; last_label = -1;
        labeluse_size = 0;

        /*  Compile code to print out text like "a=3, b=4, c=5" when the     */
        /*  function is called, if it's required.                            */

        if ((routine_asterisked) || (define_INFIX_switch))
        {   char fnt[256]; assembly_operand PV, RFA, CON, STP, SLF; int ln, ln2;
            /* TODO: fnt[256] is unsafe */
          
            ln = alloc_label();
            ln2 = alloc_label();
          
            if (define_INFIX_switch)
            {
                if (embedded_flag)
                {
                    INITAOTV(&SLF, VARIABLE_OT, globalv_z_self);
                    INITAOTV(&CON, SHORT_CONSTANT_OT, 0);
                    assemblez_2_branch(test_attr_zc, SLF, CON, ln2, FALSE);
                }
                else
                {   i = no_named_routines++;
                    ensure_memory_list_available(&named_routine_symbols_memlist, no_named_routines);
                    named_routine_symbols[i] = the_symbol;
                    INITAOTV(&CON, LONG_CONSTANT_OT, i/8);
                    INITAOTV(&RFA, LONG_CONSTANT_OT, routine_flags_array_SC);
                    RFA.marker = INCON_MV;
                    INITAOTV(&STP, VARIABLE_OT, 0);
                    assemblez_2_to(loadb_zc, RFA, CON, STP);
                    INITAOTV(&CON, SHORT_CONSTANT_OT, (1 << (i%8)));
                    assemblez_2_to(and_zc, STP, CON, STP);
                    assemblez_1_branch(jz_zc, STP, ln2, TRUE);
                }
            }
            sprintf(fnt, "[ %s(", name);
            AI.text = fnt; assemblez_0(print_zc);
            for (i=1; (i<=7)&&(i<=no_locals); i++)
            {   if (version_number >= 5)
                {
                    INITAOTV(&PV, SHORT_CONSTANT_OT, i);
                    assemblez_1_branch(check_arg_count_zc, PV, ln, FALSE);
                }
                sprintf(fnt, "%s%s = ", (i==1)?"":", ", variable_name(i));
                AI.text = fnt; assemblez_0(print_zc);
                INITAOTV(&PV, VARIABLE_OT, i);
                assemblez_1(print_num_zc, PV);
            }
            assemble_label_no(ln);
            sprintf(fnt, ") ]^"); AI.text = fnt;
            assemblez_0(print_zc);
            AI.text = NULL;
            assemble_label_no(ln2);
        }
        
    }
    else {
        rv = zmachine_pc;

        cur_emit.header_stackargs = stackargs;
        /* For a deferred routine the header is emitted at end of pass,
           when its address is assigned; rv is a placeholder the
           end-of-pass assignment overwrites. The empty header span tells
           llvm_patch_routine_locals there is nothing to rewrite yet. */
        if (!deferred_lowering_active())
            emit_glulx_routine_header(stackargs, no_locals);
        else
            cur_emit.header_ha_start = zcode_ha_size;

        next_label = 0; next_sequence_point = 0;
        first_label = -1; last_label = -1;
        labeluse_size = 0;

        /* Begin capturing this routine's code for the LLVM pipeline.
           This sits above the asterisk-trace preamble so that the
           preamble -- ordinary runtime code -- is part of the captured
           stream and of the direct IR (the preamble emitter feeds both).
           Stack-argument routines build direct IR in real-stack mode.
           Debug builds are excluded: sequence points don't survive
           reordering. */
        if (LLVM_CODEGEN && llvm_codegen_available()
            && !debugfile_switch && !define_INFIX_switch) {
            cur_emit.capturing = TRUE;
            cur_emit.shadow_store = llvm_shadow_enabled();
            /* The flip's direct-written state is synced at direct-build
               time, not classic-emission time, so shadow event snapshots
               would be skewed; a fallback replay would be unsound. */
            if (llvm_parser_writer_flipped())
                cur_emit.shadow_store = FALSE;
            cur_emit.event_count = 0;
            cur_emit.header_ha_end = zcode_ha_size;
            if (no_errors == 0 && no_compiler_errors == 0) {
                llvm_direct_routine_begin(current_routine_name.data,
                    no_locals, embedded_flag, stackargs);
                cur_emit.direct_started = TRUE;
                cur_emit.direct_errors = no_errors;
                cur_emit.direct_compiler_errors = no_compiler_errors;
            }
            else {
                /* No direct IR will be built (the source already has
                   errors): the captured stream is this routine's only
                   output -- not a fallback -- so it must be retained even
                   when the fallback shadow is disabled (I6_LLVM_SHADOW=0). */
                cur_emit.shadow_store = TRUE;
            }
        }

        if ((routine_asterisked) || (define_INFIX_switch)) {
            int ix;
            char fnt[256];
            assembly_operand AO, AO2;
            if (define_INFIX_switch) {
                /* This isn't supported */
                if (embedded_flag) {
                }
                else {
                    i = no_named_routines++;
                    ensure_memory_list_available(&named_routine_symbols_memlist, no_named_routines);
                    named_routine_symbols[i] = the_symbol;
                }
            }
            INITAO(&AO);
            INITAO(&AO2);
            sprintf(fnt, "[ %s(", name);
            AO.marker = STRING_MV;
            AO.type   = CONSTANT_OT;
            AO.value  = compile_string(fnt, STRCTX_INFIX);
            assembleg_traced(streamstr_gc, 1, AO, AO, AO);

            if (!stackargs) {
                for (ix=1; ix<=no_locals; ix++) {
                    sprintf(fnt, "%s%s = ", (ix==1)?"":", ", variable_name(ix));
                    AO.marker = STRING_MV;
                    AO.type   = CONSTANT_OT;
                    AO.value  = compile_string(fnt, STRCTX_INFIX);
                    assembleg_traced(streamstr_gc, 1, AO, AO, AO);
                    AO.marker = 0;
                    AO.type = LOCALVAR_OT;
                    AO.value = ix;
                    assembleg_traced(streamnum_gc, 1, AO, AO, AO);
                }
            }
            else {
                int lntop, lnbottom;
                sprintf(fnt, "%s = ", variable_name(1));
                AO.marker = STRING_MV;
                AO.type   = CONSTANT_OT;
                AO.value  = compile_string(fnt, STRCTX_INFIX);
                assembleg_traced(streamstr_gc, 1, AO, AO, AO);
                AO.marker = 0;
                AO.type = LOCALVAR_OT;
                AO.value = 1;
                assembleg_traced(streamnum_gc, 1, AO, AO, AO);
                AO2.type = BYTECONSTANT_OT;
                AO2.marker = 0;
                AO2.value = ':';
                assembleg_traced(streamchar_gc, 1, AO2, AO2, AO2);
                AO2.type = BYTECONSTANT_OT;
                AO2.marker = 0;
                AO2.value = ' ';
                /* for (temp_var4=0 : temp_var4<_vararg_count : temp_var4++) {
                   @streamchar ' ';
                   @stkpeek temp_var4 sp;
                   @stream_num sp;
                   }
                */
                assembleg_traced(copy_gc, 2, zero_operand, temp_var4,
                    temp_var4);
                lntop = alloc_label();
                lnbottom = alloc_label();
                assemble_label_no(lntop);
                llvm_direct_bind_label(lntop);
                /* AO is _vararg_count */
                assembleg_traced(jge_gc, 3, temp_var4, AO,
                    branch_operand(lnbottom));
                assembleg_traced(streamchar_gc, 1, AO2, AO2, AO2);
                assembleg_traced(stkpeek_gc, 2, temp_var4, stack_pointer,
                    stack_pointer);
                assembleg_traced(streamnum_gc, 1, stack_pointer,
                    stack_pointer, stack_pointer);
                assembleg_traced(add_gc, 3, temp_var4, one_operand,
                    temp_var4);
                assembleg_traced(jump_gc, 1, branch_operand(lntop),
                    temp_var4, temp_var4);
                assemble_label_no(lnbottom);
                llvm_direct_bind_label(lnbottom);
            }

            AO.marker = STRING_MV;
            AO.type   = CONSTANT_OT;
            AO.value  = compile_string(") ]^", STRCTX_INFIX);
            assembleg_traced(streamstr_gc, 1, AO, AO, AO);
        }
    }

    return rv;
}

void assemble_routine_end(int embedded_flag, debug_locations locations)
{   int32 i;
    int fallthrough_reachable = !execution_never_reaches_here;

    /* No marker is made in the Z-machine's code area to indicate the        */
    /* end of a routine.  Instead, we simply assemble a return opcode if     */
    /* need be (it won't be if the last instruction was, say, a "quit").     */
    /* The return value is true (1) for normal routines, false (0) for       */
    /* embedded routines (e.g. the library uses this for "before"            */
    /* properties).                                                          */

    if (!execution_never_reaches_here)
    {   
        if (!glulx_mode) {
            if (embedded_flag) assemblez_0(rfalse_zc);
            else assemblez_0(rtrue_zc);
        }
        else {
            assembly_operand AO;
            if (embedded_flag) 
                AO = zero_operand;
            else 
                AO = one_operand;
            assembleg_1(return_gc, AO);
        }
    }
    
    /* If this routine's encoding was suppressed for the LLVM pipeline,
       emit it now. llvm_pipeline_routine() returns TRUE when lowering
       succeeded and the event buffer holds the lowered stream; FALSE
       when the front-end shadow stream must be replayed verbatim
       through the classic encoder.                                          */

    if (cur_emit.direct_started) {
        if (no_errors != cur_emit.direct_errors
            || no_compiler_errors != cur_emit.direct_compiler_errors)
            llvm_direct_routine_abandon();
        else
            llvm_direct_routine_finish(embedded_flag, fallthrough_reachable);
        cur_emit.direct_started = FALSE;
    }

    if (deferred_lowering_active() && cur_emit.capturing) {
        /* Defer: retain the IR (if any) and stash the captured stream for
           end-of-pass emission. Nothing is written to the code area now,
           so no address is assigned here. Under an active (latched) gate
           every Glulx routine is captured, so the eager branch below runs
           only when deferral is off. */
        int handle = llvm_retain_direct_routine(routine_symbol); /* -1 classic */
        stash_deferred_routine(embedded_flag, handle);
        cur_emit.capturing = FALSE;
        cur_emit.event_count = 0;
    }
    else {
        if (cur_emit.capturing) {
            if (!llvm_pipeline_routine() && !cur_emit.shadow_store) {
                /* The shadow stream was not retained (I6_LLVM_SHADOW=0), so
                   the routine cannot be emitted classically. */
                error_named("Routine fell back to classic generation but no "
                    "shadow stream was retained (set "
                    "I6_LLVM_PARSER_WRITER=classic to allow fallback):",
                    current_routine_name.data);
                cur_emit.capturing = FALSE;
                cur_emit.event_count = 0;
            }
            else
                llvm_replay_routine();
        }

        /* Dump the contents of the current routine into longer-term Z-code
           storage                                                           */

        if (!glulx_mode)
            transfer_routine_z();
        else
            transfer_routine_g();
    }

    if (track_unused_routines)
        df_note_function_end(zmachine_pc);

    /* Tell the debugging file about the routine just ended.                 */

    if (debugfile_switch)
    {
        char *routine_name = current_routine_name.data;
        debug_file_printf("<routine>");
        if (embedded_flag)
        {   debug_file_printf
                ("<identifier artificial=\"true\">%s</identifier>",
                 routine_name);
        }
        else if (symbols[routine_symbol].flags & REPLACE_SFLAG)
        {   /* The symbol type will be set to ROUTINE_T once the replaced
               version has been given; if it is already set, we must be dealing
               with a replacement, and we can use the routine name as-is.
               Otherwise we look for a rename.  And if that doesn't work, we
               fall back to an artificial identifier. */
            if (symbols[routine_symbol].type == ROUTINE_T)
            {   /* Optional because there may be further replacements. */
                write_debug_optional_identifier(routine_symbol);
            }
            else if (find_symbol_replacement(&routine_symbol))
            {   debug_file_printf
                    ("<identifier>%s</identifier>", symbols[routine_symbol].name);
            }
            else
            {   debug_file_printf
                    ("<identifier artificial=\"true\">%s (replaced)"
                         "</identifier>",
                     routine_name);
            }
        } else
        {   debug_file_printf("<identifier>%s</identifier>", routine_name);
        }
        debug_file_printf("<value>");
        if (glulx_mode)
        {   write_debug_code_backpatch(routine_start_pc);
        } else
        {   write_debug_packed_code_backpatch(routine_start_pc);
        }
        debug_file_printf("</value>");
        debug_file_printf("<address>");
        write_debug_code_backpatch(routine_start_pc);
        debug_file_printf("</address>");
        debug_file_printf
            ("<byte-count>%d</byte-count>", zmachine_pc - routine_start_pc);
        write_debug_locations(locations);
        for (i = 1; i <= no_locals; ++i)
        {   debug_file_printf("<local-variable>");
            debug_file_printf("<identifier>%s</identifier>", variable_name(i));
            if (glulx_mode)
            {   debug_file_printf
                    ("<frame-offset>%d</frame-offset>", 4 * (i - 1));
            }
            else
            {   debug_file_printf("<index>%d</index>", i);
            }
            debug_file_printf("</local-variable>");
        }
        for (i = 0; i < next_sequence_point; ++i)
        {   debug_file_printf("<sequence-point>");
            debug_file_printf("<address>");
            write_debug_code_backpatch
                (labels[sequence_points[i].label].offset);
            debug_file_printf("</address>");
            write_debug_location(sequence_points[i].location);
            debug_file_printf("</sequence-point>");
        }
        debug_file_printf("</routine>");
    }

    /* Issue warnings about any local variables not used in the routine. */

    for (i=1; i<=no_locals; i++)
        if (!(variables[i].usage))
            dbnu_warning("Local variable", variable_name(i),
                routine_starts_line);

    for (i=0; i<next_label; i++)
    {   int j = labels[i].symbol;
        if (j != -1)
        {   if (symbols[j].flags & CHANGE_SFLAG)
                error_named_at("Routine contains no such label as",
                    symbols[j].name, symbols[j].line);
            else
                if ((symbols[j].flags & USED_SFLAG) == 0)
                    dbnu_warning("Label", symbols[j].name, symbols[j].line);
            symbols[j].type = CONSTANT_T;
            symbols[j].flags = UNKNOWN_SFLAG;
        }
    }
    no_sequence_points += next_sequence_point;
    next_label = 0; next_sequence_point = 0;
    labeluse_size = 0;
    execution_never_reaches_here = EXECSTATE_REACHABLE;
}

/* ------------------------------------------------------------------------- */
/*   Called when the holding area contains an entire routine of code:        */
/*   backpatches the labels, issues module markers, then dumps the routine   */
/*   into longer-term storage.                                               */
/*                                                                           */
/*   Note that in the code received, all branches have long form, and their  */
/*   contents are not an offset but the label numbers they branch to.        */
/*   Similarly, LABEL operands (those of "jump" instructions) are label      */
/*   numbers.  So this routine must change the label numbers to offsets,     */
/*   slimming the code down as it does so to take advantage of short-form    */
/*   branch operands where possible.                                         */
/*                                                                           */
/*   zcode_ha_size is the number of bytes added since the last transfer      */
/*   call. So we transfer starting at (zmachine_pc - zcode_ha_size). But we  */
/*   might transfer fewer bytes than that.                                   */
/* ------------------------------------------------------------------------- */

static void transfer_routine_z(void)
{   int32 i, j, pc, new_pc, label, long_form, addr,
          branch_on_true, rstart_pc;
    int32 adjusted_pc, opcode_at_label;

    adjusted_pc = zmachine_pc - zcode_ha_size; rstart_pc = adjusted_pc;

    if (asm_trace_level >= 3)
    {   printf("Backpatching routine at %05lx: initial size %d, %d labels\n",
             (long int) adjusted_pc, zcode_ha_size, next_label);
    }

    /*  (1) Scan through for branches and make short/long decisions in each
            case.  Mark omitted bytes (2nd bytes in branches converted to
            short form) with DELETED_MV.
            We also look for jumps that can be entirely eliminated (because
            they are jumping to the very next instruction). The opcode and
            its operand gets DELETED_MV.
            We also look for jumps that can be eliminated because they
            are jumping to a (one-byte) return opcode. The jump opcode is
            replaced by a copy of the destination opcode; the original
            operand gets DELETED_MV.
            Also branches to an rtrue/rfalse opcode, which can be converted
            to the rtrue/rfalse form of the branch. */
      
    for (i=0, pc=adjusted_pc; i<zcode_ha_size; i++, pc++)
    {   if (zcode_markers[i] >= BRANCH_MV && zcode_markers[i] < BRANCHMAX_MV)
        {
            int32 label_offset;
            int branch_opcode = zcode_holding_area[i - (zcode_markers[i] - BRANCH_MV)];
            if (asm_trace_level >= 4)
                printf("Branch detected at offset %04x (branch opcode %x)\n",
                    pc, branch_opcode);
            j = (256*zcode_holding_area[i] + zcode_holding_area[i+1]) & 0x7fff;
            label_offset = labels[j].offset - adjusted_pc;
            if (label_offset < 0 || label_offset >= zcode_ha_size) {
                /* Probably the label was never defined. We'll report
                   that error later. */
                continue;
            }
            opcode_at_label = zcode_holding_area[label_offset];
            if (asm_trace_level >= 4)
                printf("...To label %d (opcode %x), which is %d from here\n",
                    j, opcode_at_label, labels[j].offset-pc);
            
            /* Now we have to partially decode branch_opcode. */
            if (version_number >= 5 && branch_opcode == 0xBE)
                branch_opcode = 0x400; /* EXT, but we're not going to optimize any EXT branches */
            else if (branch_opcode < 0x80)
                branch_opcode = 0x200 + (branch_opcode & 0x1F); /* TWO-OP */
            else if (branch_opcode < 0xB0)
                branch_opcode = 0x100 + (branch_opcode & 0x0F); /* ONE-OP */
            else if (branch_opcode < 0xC0)
                branch_opcode = (branch_opcode & 0x0F); /* ZERO-OP */
            else
                branch_opcode = 0x200 + (branch_opcode & 0x3F); /* VAR-OP */
            
            /* (rtrue/rfalse have no operands so they always appear as
               B0/B1.) */
            if ((    opcode_at_label == 0xB0   /* rtrue */
                  || opcode_at_label == 0xB1)  /* rfalse */
                && (   branch_opcode == 0x100   /* jz */
                    || branch_opcode == 0x201   /* je */
                    || branch_opcode == 0x202   /* jl */
                    || branch_opcode == 0x203   /* jg */
                    || branch_opcode == 0x206   /* jin */
                    || branch_opcode == 0x207   /* test */
                    || branch_opcode == 0x20A   /* test_attr */
                    || branch_opcode == 0x101   /* get_sibling */
                    || branch_opcode == 0x102)) /* get_child */
            {
                if (asm_trace_level >= 4) printf("...Using %s form\n", ((opcode_at_label == 0xB0) ? "rtrue" : "rfalse"));
                mark_label_unused(j);
                zcode_markers[i+1] = (opcode_at_label == 0xB0) ? DELETEDT_MV : DELETEDF_MV;
            }
            else if ((labels[j].offset >= pc+2) && (labels[j].offset < pc+64))
            {
                if (asm_trace_level >= 4) printf("...Using short form\n");
                zcode_markers[i+1] = DELETED_MV;
            }
        }
        else if (zcode_markers[i] == JUMP_MV)
        {
            int32 label_offset;
            if (asm_trace_level >= 4)
                printf("Jump detected at offset %04x\n", pc);
            j = (256*zcode_holding_area[i] + zcode_holding_area[i+1]) & 0x7fff;
            label_offset = labels[j].offset - adjusted_pc;
            if (label_offset < 0 || label_offset >= zcode_ha_size) {
                /* Probably the label was never defined. We'll report
                   that error later. */
                continue;
            }
            opcode_at_label = zcode_holding_area[label_offset];
            if (asm_trace_level >= 4)
                printf("...To label %d (opcode %x), which is %d from here\n",
                    j, opcode_at_label, labels[j].offset-pc);
            if (labels[j].offset-pc == 2 && i >= 1
                && zcode_holding_area[i-1] == 0x8C) {  /* jump */
                if (asm_trace_level >= 4) printf("...Deleting jump\n");
                /* Do *not* mark the label unused, because we're going
                   to fall through to it.
                   (Pedantically we'd want to mark the label unused and then
                   clear the never_reaches flag. Doing nothing is easier,
                   same result.) */
                zcode_markers[i-1] = DELETED_MV;
                zcode_markers[i] = DELETED_MV;
                zcode_markers[i+1] = DELETED_MV;
            }
            else if (opcode_at_label == 0xB0     /* rtrue */
                ||   opcode_at_label == 0xB1     /* rfalse */
                ||   opcode_at_label == 0xB8) {  /* ret_popped */
                if (asm_trace_level >= 4) printf("...Replacing jump with return opcode\n");
                mark_label_unused(j);
                zcode_holding_area[i - 1] = opcode_at_label;
                zcode_markers[i] = DELETED_MV;
                zcode_markers[i + 1] = DELETED_MV;
            }
        }
    }

    /*  (1a) Check for any return opcodes which are no longer branched to
             at all (as a result of step 1), and which also cannot be
             reached from the previous opcode. These can be deleted.

             The tricky bit is that several labels can point to the same
             return opcode. We must check that they're *all* unused.
             (However, we only need check the never_reaches flag for the
             first one. Later labels at the same address get marked
             reachable, but that just means "from the previous label", not
             from a previous real opcode.)
    */

    if (last_label >= 0) {
        label = first_label;
        while (label >= 0) {
            int32 origlabel = label;
            int offset = labels[label].offset;
            int never_reaches = labels[label].never_reaches;
            int totaluse = 0;
            int count = 0;
            /* Advance to the next label at a different address. */
            while (label >= 0 && labels[label].offset == offset) {
                if (label < labeluse_size)
                    totaluse += labeluse[label];
                count++;
                label = labels[label].next;
            }
            if (totaluse == 0 && never_reaches) {
                int32 label_offset = offset - adjusted_pc;
                if (label_offset < 0 || label_offset >= zcode_ha_size) {
                    continue;
                }
                opcode_at_label = zcode_holding_area[label_offset];
                if (     opcode_at_label == 0xB0     /* rtrue */
                    ||   opcode_at_label == 0xB1     /* rfalse */
                    ||   opcode_at_label == 0xB8) {  /* ret_popped */
                    if (asm_trace_level >= 4) printf("Removing unreachable return opcode at %04x (label %d%s)\n", offset, origlabel, (count > 1 ? " etc" : ""));
                    zcode_markers[label_offset] = DELETED_MV;
                }
            }
        }
    }

    /*  (2) Calculate the new positions of the labels.  Note that since the
            long/short decision was taken on the basis of the old labels,
            and since the new labels are slightly closer together because
            of branch bytes deleted, there may be a few further branch
            optimisations which are possible but which have been missed
            (if two labels move inside the "short" range as a result of
            a previous optimisation).  However, this is acceptably uncommon. */

    if (last_label >= 0)
    {   if (asm_trace_level >= 4)
        {   printf("Opening label: %d\n", first_label);
            for (i=0;i<next_label;i++) {
                if (labels[i].offset < 0) {
                    printf("Label %d omitted (used=%d%s)\n",
                        i,
                        (i < labeluse_size ? labeluse[i] : 0),
                        (labels[i].never_reaches ? ", jo" : ""));
                    continue;
                }
                printf("Label %d offset %04x (used=%d%s) (next->%d, prev->%d)\n",
                    i,
                    labels[i].offset,
                    (i < labeluse_size ? labeluse[i] : 0),
                    (labels[i].never_reaches ? ", jo" : ""),
                    labels[i].next, labels[i].prev);
            }
        }

        /* label will advance through the linked list as pc increases. */
        for (i=0, pc=adjusted_pc, new_pc=adjusted_pc, label = first_label;
            i<zcode_ha_size; i++, pc++)
        {   while ((label != -1) && (labels[label].offset == pc))
            {   if (asm_trace_level >= 4)
                    printf("Position of L%d corrected from %04x to %04x\n",
                        label, labels[label].offset, new_pc);
                labels[label].offset = new_pc;
                label = labels[label].next;
            }
           if (zcode_markers[i] != DELETED_MV && zcode_markers[i] != DELETEDT_MV && zcode_markers[i] != DELETEDF_MV) new_pc++;
        }
    }

    /*  (3) As we are transferring, replace the label numbers in branch
            operands with offsets to those labels.  Also issue markers, now
            that we know where they occur in the final Z-code area.          */

    ensure_memory_list_available(&zcode_area_memlist, adjusted_pc+zcode_ha_size);
    
    for (i=0, new_pc=adjusted_pc; i<zcode_ha_size; i++)
    {
        int marker = zcode_markers[i];
        if (marker >= BRANCH_MV && marker < BRANCHMAX_MV)
            marker = BRANCH_MV;
        switch(marker)
        { case BRANCH_MV:
            long_form = 1;
            if (zcode_markers[i+1] == DELETEDT_MV) {
                long_form = 0;
                addr = 1; /* rtrue */
                branch_on_true = ((zcode_holding_area[i]) & 0x80);
            }
            else if (zcode_markers[i+1] == DELETEDF_MV) {
                long_form = 0;
                addr = 0; /* rfalse */
                branch_on_true = ((zcode_holding_area[i]) & 0x80);
            }
            else {
                int32 offset_of_next;
                if (zcode_markers[i+1] == DELETED_MV) long_form = 0;

                j = (256*zcode_holding_area[i] + zcode_holding_area[i+1]) & 0x7fff;
                branch_on_true = ((zcode_holding_area[i]) & 0x80);
                offset_of_next = new_pc + long_form + 1;

                if (labels[j].offset < 0) {
                    char *lname = "(anon)";
                    if (labels[j].symbol >= 0 && labels[j].symbol < no_symbols)
                        lname = symbols[labels[j].symbol].name;
                    error_named("Attempt to jump to an unreachable label", lname);
                    addr = 0;
                }
                else {
                    addr = labels[j].offset - offset_of_next + 2;
                }
            }
            
            if (addr<-0x2000 || addr>0x1fff) 
                error_fmt("Branch out of range: routine \"%s\" is too large", current_routine_name.data);
            if (addr<0) addr+=(int32) 0x10000L;

            addr=addr&0x3fff;
            if (long_form==1)
            {   zcode_holding_area[i] = branch_on_true + addr/256;
                zcode_holding_area[i+1] = addr%256;
            }
            else
            {   if (addr >= 64)
                {   compiler_error("Label out of range for branch");
                    printf("Addr is %04x\n", addr);
                }
                zcode_holding_area[i] = branch_on_true + 0x40 + (addr&0x3f);
            }
            zcode_area[adjusted_pc++] = zcode_holding_area[i]; new_pc++;
            break;

          case JUMP_MV:
            j = 256*zcode_holding_area[i] + zcode_holding_area[i+1];
            if (labels[j].offset < 0) {
                char *lname = "(anon)";
                if (labels[j].symbol >= 0 && labels[j].symbol < no_symbols)
                    lname = symbols[labels[j].symbol].name;
                error_named("Attempt to jump to an unreachable label", lname);
                addr = 0;
            }
            else {
                addr = labels[j].offset - new_pc;
            }
            if (addr<-0x8000 || addr>0x7fff) 
                error_fmt("Jump out of range: routine \"%s\" is too large", current_routine_name.data);
            if (addr<0) addr += (int32) 0x10000L;
            zcode_holding_area[i] = addr/256;
            zcode_holding_area[i+1] = addr%256;
            zcode_area[adjusted_pc++] = zcode_holding_area[i]; new_pc++;
            break;

          case DELETED_MV:
          case DELETEDT_MV:
          case DELETEDF_MV:
            break;

          default:
            switch(zcode_markers[i] & 0x7f)
            {   case NULL_MV: break;
                case ERROR_MV: break;
                case VARIABLE_MV:
                case OBJECT_MV:
                case IDENT_MV:
                    break;
                case ACTION_MV:
                    if (!GRAMMAR_META_FLAG) break;
                    /* Actions are backpatchable if GRAMMAR_META_FLAG; fall
                       through and create entry */
                    /* Fall through */
                default:
                    if ((zcode_markers[i] & 0x7f) > LARGEST_BPATCH_MV)
                    {   compiler_error("Illegal code backpatch value");
                        printf("Illegal value of %02x at PC = %04x\n",
                            zcode_markers[i] & 0x7f, new_pc);
                        break;
                    }

                    if (bpatch_trace_setting >= 2)
                        printf("BP added: MV %d PC %04x\n", zcode_markers[i], new_pc);

                    ensure_memory_list_available(&zcode_backpatch_table_memlist, zcode_backpatch_size+3);
                    zcode_backpatch_table[zcode_backpatch_size++] = zcode_markers[i] + 32*(new_pc/65536);
                    zcode_backpatch_table[zcode_backpatch_size++] = (new_pc/256)%256;
                    zcode_backpatch_table[zcode_backpatch_size++] = new_pc%256;
                    break;
            }
            zcode_area[adjusted_pc++] = zcode_holding_area[i]; new_pc++;
            break;
        }
    }

    /* Consistency check */
    if (new_pc - rstart_pc > zcode_ha_size || adjusted_pc != new_pc)
    {
        fatalerror("Optimisation increased routine length or failed to match; should not happen");
    }

    if (asm_trace_level >= 3)
    {   printf("After branch optimisation, routine length is %d bytes\n",
             new_pc - rstart_pc);
    }

    /*  Insert null bytes if necessary to ensure the next routine address is */
    /*  expressible as a packed address                                      */

    ensure_memory_list_available(&zcode_area_memlist, adjusted_pc+2*scale_factor);

    if (oddeven_packing_switch)
        while ((adjusted_pc%(scale_factor*2))!=0) zcode_area[adjusted_pc++] = 0;
    else
        while ((adjusted_pc%scale_factor)!=0) zcode_area[adjusted_pc++] = 0;

    zmachine_pc = adjusted_pc;
    zcode_ha_size = 0;
}

static void transfer_routine_g(void)
{   int32 i, j, pc, new_pc, label, form_len, offset_of_next, addr,
          rstart_pc;
    int32 adjusted_pc;

    adjusted_pc = zmachine_pc - zcode_ha_size; rstart_pc = adjusted_pc;

    if (asm_trace_level >= 3)
    {   printf("Backpatching routine at %05lx: initial size %d, %d labels\n",
             (long int) adjusted_pc, zcode_ha_size, next_label);
    }

    /*  (1) Scan through for branches and make short/long decisions in each
            case.  Mark omitted bytes (bytes 2-4 in branches converted to
            short form) with DELETED_MV.
            We also look for branches that can be entirely eliminated (because
            they are jumping to the very next instruction). The opcode and
            its operand gets DELETED_MV.
            (This doesn't bother with the "replace jump with return"
            optimization that Z-code does. It's harder and Glulx isn't
            generally in need of tight optimization.) */

    for (i=0, pc=adjusted_pc; i<zcode_ha_size; i++, pc++) {
        if (zcode_markers[i] >= BRANCH_MV && zcode_markers[i] < BRANCHMAX_MV) {
            int opmodeoffset = (zcode_markers[i] - BRANCH_MV);
            int32 opmodebyte;
            if (asm_trace_level >= 4)
                printf("Branch detected at offset %04x\n", pc);
            j = ((zcode_holding_area[i] << 24) 
                 | (zcode_holding_area[i+1] << 16)
                 | (zcode_holding_area[i+2] << 8)
                 | (zcode_holding_area[i+3]));
            offset_of_next = pc + 4;
            addr = (labels[j].offset - offset_of_next) + 2;
            opmodebyte = i - ((opmodeoffset+1)/2);
            if (asm_trace_level >= 4)
                printf("...To label %d, which is (%d-2) = %d from here\n",
                       j, addr, labels[j].offset - offset_of_next);
            if (addr == 2 && i >= 2 && opmodeoffset == 2 && zcode_holding_area[opmodebyte-1] == opcodes_table_g[jump_gc].code) {
                if (asm_trace_level >= 4) printf("...Deleting branch\n");
                /* Do *not* mark the label unused, because we're going
                   to fall through to it. */
                zcode_markers[i-2] = DELETED_MV;
                zcode_markers[i-1] = DELETED_MV;
                zcode_markers[i] = DELETED_MV;
                zcode_markers[i+1] = DELETED_MV;
                zcode_markers[i+2] = DELETED_MV;
                zcode_markers[i+3] = DELETED_MV;
            }
            else if (addr >= -0x80 && addr < 0x80) {
                if (asm_trace_level >= 4) printf("...Byte form\n");
                zcode_markers[i+1] = DELETED_MV;
                zcode_markers[i+2] = DELETED_MV;
                zcode_markers[i+3] = DELETED_MV;
                if ((opmodeoffset & 1) == 0)
                    zcode_holding_area[opmodebyte] = 
                        (zcode_holding_area[opmodebyte] & 0xF0) | 0x01;
                else
                    zcode_holding_area[opmodebyte] = 
                        (zcode_holding_area[opmodebyte] & 0x0F) | 0x10;
            }
            else if (addr >= -0x8000 && addr < 0x8000) {
                if (asm_trace_level >= 4) printf("...Short form\n");
                zcode_markers[i+2] = DELETED_MV;
                zcode_markers[i+3] = DELETED_MV;
                if ((opmodeoffset & 1) == 0)
                    zcode_holding_area[opmodebyte] = 
                        (zcode_holding_area[opmodebyte] & 0xF0) | 0x02;
                else
                    zcode_holding_area[opmodebyte] = 
                        (zcode_holding_area[opmodebyte] & 0x0F) | 0x20;
            }
        }
    }

    /*  (2) Calculate the new positions of the labels.  Note that since the
            long/short decision was taken on the basis of the old labels,
            and since the new labels are slightly closer together because
            of branch bytes deleted, there may be a few further branch
            optimisations which are possible but which have been missed
            (if two labels move inside the "short" range as a result of
            a previous optimisation).  However, this is acceptably uncommon. */
    if (last_label >= 0) {
        if (asm_trace_level >= 4) {
            printf("Opening label: %d\n", first_label);
            for (i=0;i<next_label;i++) {
                if (labels[i].offset < 0) {
                    printf("Label %d omitted (used=%d%s)\n",
                        i,
                        (i < labeluse_size ? labeluse[i] : 0),
                        (labels[i].never_reaches ? ", jo" : ""));
                    continue;
                }
                printf("Label %d offset %04x (used=%d%s) (next->%d, prev->%d)\n",
                    i,
                    labels[i].offset,
                    (i < labeluse_size ? labeluse[i] : 0),
                    (labels[i].never_reaches ? ", jo" : ""),
                    labels[i].next, labels[i].prev);
            }
        }

        /* label will advance through the linked list as pc increases. */
        for (i=0, pc=adjusted_pc, new_pc=adjusted_pc, label = first_label;
             i<zcode_ha_size; 
             i++, pc++) {
            while ((label != -1) && (labels[label].offset == pc)) {
                if (asm_trace_level >= 4)
                    printf("Position of L%d corrected from %04x to %04x\n",
                           label, labels[label].offset, new_pc);
                labels[label].offset = new_pc;
                label = labels[label].next;
            }
            if (zcode_markers[i] != DELETED_MV) new_pc++;
        }
    }

    /*  (3) As we are transferring, replace the label numbers in branch
            operands with offsets to those labels.  Also issue markers, now
            that we know where they occur in the final Z-code area.          */

    ensure_memory_list_available(&zcode_area_memlist, adjusted_pc+zcode_ha_size);
    
    for (i=0, new_pc=adjusted_pc; i<zcode_ha_size; i++) {

        if (zcode_markers[i] >= BRANCH_MV && zcode_markers[i] < BRANCHMAX_MV) {
            form_len = 4;
            if (zcode_markers[i+1] == DELETED_MV) {
                form_len = 1;
            }
            else {
                if (zcode_markers[i+2] == DELETED_MV)
                    form_len = 2;
            }
            j = ((zcode_holding_area[i] << 24) 
                 | (zcode_holding_area[i+1] << 16)
                 | (zcode_holding_area[i+2] << 8)
                 | (zcode_holding_area[i+3]));

            /* At the moment, we can safely assume that the branch operand
               is the end of the opcode, so the next opcode starts right
               after it. */
            offset_of_next = new_pc + form_len;

            if (labels[j].offset < 0) {
                char *lname = "(anon)";
                if (labels[j].symbol >= 0 && labels[j].symbol < no_symbols)
                    lname = symbols[labels[j].symbol].name;
                error_named("Attempt to jump to an unreachable label", lname);
                addr = 0;
            }
            else {
                addr = (labels[j].offset - offset_of_next) + 2;
            }
            if (asm_trace_level >= 4) {
                printf("Branch at offset %04x: %04x (%s)\n",
                    new_pc, addr, ((form_len == 1) ? "byte" :
                                   ((form_len == 2) ? "short" : "long")));
            }
            if (form_len == 1) {
                if (addr < -0x80 || addr >= 0x80) {
                    error("*** Label out of range for byte branch ***");
                }
                zcode_holding_area[i] = (addr) & 0xFF;
            }
            else if (form_len == 2) {
                if (addr < -0x8000 || addr >= 0x8000) {
                    error("*** Label out of range for short branch ***");
                }
                zcode_holding_area[i] = (addr >> 8) & 0xFF;
                zcode_holding_area[i+1] = (addr) & 0xFF;
            }
            else {
                zcode_holding_area[i] = (addr >> 24) & 0xFF;
                zcode_holding_area[i+1] = (addr >> 16) & 0xFF;
                zcode_holding_area[i+2] = (addr >> 8) & 0xFF;
                zcode_holding_area[i+3] = (addr) & 0xFF;
            }
            zcode_area[adjusted_pc++] = zcode_holding_area[i]; new_pc++;
        }
        else if (zcode_markers[i] == JUMP_MV) {
            error("*** No JUMP markers in Glulx ***");
        }
        else if (zcode_markers[i] == DELETED_MV) {
            /* skip it */
        }
        else {
            switch(zcode_markers[i] & 0x7f) {
            case NULL_MV: 
                break;
            case ERROR_MV:
                break;
            case IDENT_MV:
                break;
            case ACTION_MV:
                if (!GRAMMAR_META_FLAG) break;
                /* Actions are backpatchable if GRAMMAR_META_FLAG; fall
                   through and create entry */
                /* Fall through */
            case OBJECT_MV:
            case VARIABLE_MV:
            default:
                if ((zcode_markers[i] & 0x7f) > LARGEST_BPATCH_MV) {
                    error("*** Illegal code backpatch value ***");
                    printf("Illegal value of %02x at PC = %04x\n",
                           zcode_markers[i] & 0x7f, new_pc);
                    break;
                }
                /* The backpatch table format for Glulx:
                   First, the marker byte (0..LARGEST_BPATCH_MV).
                   Then a byte indicating the data size to be patched (1, 2, 4).
                   Then the four-byte address (new_pc).
                */
                if (bpatch_trace_setting >= 2)
                    printf("BP added: MV %d size %d PC %04x\n", zcode_markers[i], 4, new_pc);
                ensure_memory_list_available(&zcode_backpatch_table_memlist, zcode_backpatch_size+6);
                zcode_backpatch_table[zcode_backpatch_size++] = zcode_markers[i];
                zcode_backpatch_table[zcode_backpatch_size++] = 4;
                zcode_backpatch_table[zcode_backpatch_size++] = ((new_pc >> 24) & 0xFF);
                zcode_backpatch_table[zcode_backpatch_size++] = ((new_pc >> 16) & 0xFF);
                zcode_backpatch_table[zcode_backpatch_size++] = ((new_pc >> 8) & 0xFF);
                zcode_backpatch_table[zcode_backpatch_size++] = (new_pc & 0xFF);
                break;
            }
            zcode_area[adjusted_pc++] = zcode_holding_area[i]; new_pc++;
        }
    }

    /* Consistency check */
    if (new_pc - rstart_pc > zcode_ha_size || adjusted_pc != new_pc)
    {
        fatalerror("Optimisation increased routine length or failed to match; should not happen");
    }

    if (asm_trace_level >= 3)
    {   printf("After branch optimisation, routine length is %d bytes\n",
             new_pc - rstart_pc);
    }

    zmachine_pc = adjusted_pc;
    zcode_ha_size = 0;
}


/* ========================================================================= */
/*   Front ends for the instruction assembler: convenient shorthand forms    */
/*   used in various code generation routines all over Inform.               */
/* ------------------------------------------------------------------------- */

void assemble_jump(int n)
{
    if (!glulx_mode)
        assemblez_jump(n);
    else
        assembleg_jump(n);
}

void assemblez_0(int internal_number)
{   AI.internal_number = internal_number;
    AI.operand_count = 0;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_0_to(int internal_number, assembly_operand o)
{   AI.internal_number = internal_number;
    AI.operand_count = 0;
    AI.store_variable_number = o.value;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_0_branch(int internal_number, int label, int flag)
{   AI.internal_number = internal_number;
    AI.operand_count = 0;
    AI.store_variable_number = -1;
    AI.branch_label_number = label;
    AI.branch_flag = flag;
    assemblez_instruction(&AI);
}

void assemblez_1(int internal_number, assembly_operand o1)
{   AI.internal_number = internal_number;
    AI.operand_count = 1;
    AI.operand[0] = o1;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_1_to(int internal_number,
    assembly_operand o1, assembly_operand st)
{   AI.internal_number = internal_number;
    AI.operand_count = 1;
    AI.operand[0] = o1;
    AI.store_variable_number = st.value;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_1_branch(int internal_number,
    assembly_operand o1, int label, int flag)
{
    /* Some clever optimizations first. A constant is always or never equal
       to zero. */
    if (o1.marker == 0 && is_constant_ot(o1.type)) {
        if (internal_number == jz_zc) {
            if ((flag && o1.value == 0) || (!flag && o1.value != 0)) {
                assemblez_jump(label);
                return;
            }
            else {
                /* assemble nothing at all! */
                return;
            }
        }
    }
    AI.internal_number = internal_number;
    AI.operand_count = 1;
    AI.operand[0] = o1;
    AI.branch_label_number = label;
    AI.store_variable_number = -1;
    AI.branch_flag = flag;
    assemblez_instruction(&AI);
}

void assemblez_2(int internal_number,
    assembly_operand o1, assembly_operand o2)
{   AI.internal_number = internal_number;
    AI.operand_count = 2;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_3(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3)
{   AI.internal_number = internal_number;
    AI.operand_count = 3;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_3_to(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    assembly_operand st)
{   AI.internal_number = internal_number;
    AI.operand_count = 3;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.store_variable_number = st.value;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_3_branch(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    int label, int flag)
{   AI.internal_number = internal_number;
    AI.operand_count = 3;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.store_variable_number = -1;
    AI.branch_label_number = label;
    AI.branch_flag = flag;
    assemblez_instruction(&AI);
}

void assemblez_4(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    assembly_operand o4)
{   AI.internal_number = internal_number;
    AI.operand_count = 4;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_5(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    assembly_operand o4, assembly_operand o5)
{   AI.internal_number = internal_number;
    AI.operand_count = 5;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    AI.operand[4] = o5;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_6(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    assembly_operand o4, assembly_operand o5, assembly_operand o6)
{   AI.internal_number = internal_number;
    AI.operand_count = 6;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    AI.operand[4] = o5;
    AI.operand[5] = o6;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_4_branch(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    assembly_operand o4, int label, int flag)
{   AI.internal_number = internal_number;
    AI.operand_count = 4;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    AI.store_variable_number = -1;
    AI.branch_label_number = label;
    AI.branch_flag = flag;
    assemblez_instruction(&AI);
}

void assemblez_4_to(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    assembly_operand o4, assembly_operand st)
{   AI.internal_number = internal_number;
    AI.operand_count = 4;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    AI.store_variable_number = st.value;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_5_to(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand o3,
    assembly_operand o4, assembly_operand o5, assembly_operand st)
{   AI.internal_number = internal_number;
    AI.operand_count = 5;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    AI.operand[4] = o5;
    AI.store_variable_number = st.value;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_2_to(int internal_number,
    assembly_operand o1, assembly_operand o2, assembly_operand st)
{   AI.internal_number = internal_number;
    AI.operand_count = 2;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.store_variable_number = st.value;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_2_branch(int internal_number,
    assembly_operand o1, assembly_operand o2, int label, int flag)
{   AI.internal_number = internal_number;
    AI.operand_count = 2;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.branch_label_number = label;
    AI.store_variable_number = -1;
    AI.branch_flag = flag;
    assemblez_instruction(&AI);
}

void assemblez_objcode(int internal_number,
    assembly_operand o1, assembly_operand st, int label, int flag)
{   AI.internal_number = internal_number;
    AI.operand_count = 1;
    AI.operand[0] = o1;
    AI.branch_label_number = label;
    AI.store_variable_number = st.value;
    AI.branch_flag = flag;
    assemblez_instruction(&AI);
}

extern void assemblez_inc(assembly_operand o1)
{   int m = 0;
    if ((o1.value >= MAX_LOCAL_VARIABLES) 
        && (o1.value< zcode_highest_allowed_global))
            m = VARIABLE_MV;
    AI.internal_number = inc_zc;
    AI.operand_count = 1;
    AI.operand[0].value = o1.value;
    AI.operand[0].type = SHORT_CONSTANT_OT;
    AI.operand[0].marker = m;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

extern void assemblez_dec(assembly_operand o1)
{   int m = 0;
    if ((o1.value >= MAX_LOCAL_VARIABLES) 
        && (o1.value< zcode_highest_allowed_global))
            m = VARIABLE_MV;
    AI.internal_number = dec_zc;
    AI.operand_count = 1;
    AI.operand[0].value = o1.value;
    AI.operand[0].type = SHORT_CONSTANT_OT;
    AI.operand[0].marker = m;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

extern void assemblez_store(assembly_operand o1, assembly_operand o2)
{   int m = 0;
    if ((o1.value >= MAX_LOCAL_VARIABLES)
        && (o1.value< zcode_highest_allowed_global))
            m = VARIABLE_MV;

    if ((o2.type == VARIABLE_OT) && (o2.value == 0))
    {
        /*  Assemble "pull VAR" rather than "store VAR sp",
            saving 1 byte  */

        AI.internal_number = pull_zc;
        if (instruction_set_number == 6)
        {   AI.operand_count = 0;
            AI.store_variable_number = o1.value;
        }
        else
        {   AI.operand_count = 1;
            AI.operand[0].value = o1.value;
            AI.operand[0].type = SHORT_CONSTANT_OT;
            AI.operand[0].marker = m;
            AI.store_variable_number = -1;
        }
        AI.branch_label_number = -1;
        assemblez_instruction(&AI);
        return;
    }

    if ((o1.type == VARIABLE_OT) && (o1.value == 0))
    {   /*  Assemble "push VAR" rather than "store sp VAR",
            saving 1 byte  */

        AI.internal_number = push_zc;
        AI.operand_count = 1;
        AI.operand[0] = o2;
        AI.store_variable_number = -1;
        AI.branch_label_number = -1;
        assemblez_instruction(&AI);
        return;
    }
    AI.internal_number = store_zc;
    AI.operand_count = 2;
    AI.operand[0].value = o1.value;
    AI.operand[0].type = SHORT_CONSTANT_OT;
    AI.operand[0].marker = m;
    AI.operand[1] = o2;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    assemblez_instruction(&AI);
}

void assemblez_jump(int n)
{   assembly_operand AO;
    if (n==-4) assemblez_0(rtrue_zc);
    else if (n==-3) assemblez_0(rfalse_zc);
    else
    {   INITAOTV(&AO, LONG_CONSTANT_OT, n);
        assemblez_1(jump_zc, AO);
    }
}

void assembleg_0(int internal_number)
{   AI.internal_number = internal_number;
    AI.operand_count = 0;
    assembleg_instruction(&AI);
}

void assembleg_1(int internal_number, assembly_operand o1)
{   AI.internal_number = internal_number;
    AI.operand_count = 1;
    AI.operand[0] = o1;
    assembleg_instruction(&AI);
}

void assembleg_2(int internal_number, assembly_operand o1,
    assembly_operand o2)
{   AI.internal_number = internal_number;
    AI.operand_count = 2;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    assembleg_instruction(&AI);
}

void assembleg_3(int internal_number, assembly_operand o1,
    assembly_operand o2, assembly_operand o3)
{   AI.internal_number = internal_number;
    AI.operand_count = 3;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    assembleg_instruction(&AI);
}

void assembleg_4(int internal_number, assembly_operand o1,
    assembly_operand o2, assembly_operand o3,
    assembly_operand o4)
{   AI.internal_number = internal_number;
    AI.operand_count = 4;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    assembleg_instruction(&AI);
}

void assembleg_5(int internal_number, assembly_operand o1,
    assembly_operand o2, assembly_operand o3,
    assembly_operand o4, assembly_operand o5)
{   AI.internal_number = internal_number;
    AI.operand_count = 5;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2] = o3;
    AI.operand[3] = o4;
    AI.operand[4] = o5;
    assembleg_instruction(&AI);
}

void assembleg_0_branch(int internal_number,
    int label)
{
    AI.internal_number = internal_number;
    AI.operand_count = 1;
    AI.operand[0].type = CONSTANT_OT;
    AI.operand[0].value = label;
    AI.operand[0].marker = BRANCH_MV;
    assembleg_instruction(&AI);
}

void assembleg_1_branch(int internal_number,
    assembly_operand o1, int label)
{
    /* Some clever optimizations first. A constant is always or never equal
       to zero. */
    if (o1.marker == 0 && is_constant_ot(o1.type)) {
        if ((internal_number == jz_gc && o1.value == 0)
            || (internal_number == jnz_gc && o1.value != 0)) {
            assembleg_0_branch(jump_gc, label);
            return;
        }
        if ((internal_number == jz_gc && o1.value != 0)
            || (internal_number == jnz_gc && o1.value == 0)) {
            /* assemble nothing at all! */
            return;
        }
    }
    AI.internal_number = internal_number;
    AI.operand_count = 2;
    AI.operand[0] = o1;
    AI.operand[1].type = CONSTANT_OT;
    AI.operand[1].value = label;
    AI.operand[1].marker = BRANCH_MV;
    assembleg_instruction(&AI);
}

void assembleg_2_branch(int internal_number,
    assembly_operand o1, assembly_operand o2, int label)
{
    AI.internal_number = internal_number;
    AI.operand_count = 3;
    AI.operand[0] = o1;
    AI.operand[1] = o2;
    AI.operand[2].type = CONSTANT_OT;
    AI.operand[2].value = label;
    AI.operand[2].marker = BRANCH_MV;
    assembleg_instruction(&AI);
}

void assembleg_call_1(assembly_operand oaddr, assembly_operand o1, 
    assembly_operand odest)
{
    assembleg_3(callfi_gc, oaddr, o1, odest);
}

void assembleg_call_2(assembly_operand oaddr, assembly_operand o1, 
    assembly_operand o2, assembly_operand odest)
{
    assembleg_4(callfii_gc, oaddr, o1, o2, odest);
}

void assembleg_call_3(assembly_operand oaddr, assembly_operand o1, 
    assembly_operand o2, assembly_operand o3, assembly_operand odest)
{
    assembleg_5(callfiii_gc, oaddr, o1, o2, o3, odest);
}

void assembleg_inc(assembly_operand o1)
{
    AI.internal_number = add_gc;
    AI.operand_count = 3;
    AI.operand[0] = o1;
    AI.operand[1] = one_operand;
    AI.operand[2] = o1;
    assembleg_instruction(&AI);
}

void assembleg_dec(assembly_operand o1)
{
    AI.internal_number = sub_gc;
    AI.operand_count = 3;
    AI.operand[0] = o1;
    AI.operand[1] = one_operand;
    AI.operand[2] = o1;
    assembleg_instruction(&AI);
}

void assembleg_store(assembly_operand o1, assembly_operand o2)
{
    /* Note the order is reversed: "o1 = o2;" */
    assembleg_2(copy_gc, o2, o1);
}

void assembleg_jump(int n)
{
    if (n==-4) {
        assembleg_1(return_gc, one_operand);
    }
    else if (n==-3) {
        assembleg_1(return_gc, zero_operand); 
    }
    else {
        assembleg_0_branch(jump_gc, n);
    }
}

/* ========================================================================= */
/*   Parsing and then calling the assembler for @ (assembly language)        */
/*   statements                                                              */
/* ------------------------------------------------------------------------- */

static assembly_operand parse_operand_z(void)
{   assembly_operand AO;

    AO = parse_expression(ASSEMBLY_CONTEXT);
    if (AO.type == EXPRESSION_OT)
    {   ebf_error("variable or constant", "expression");
        AO.type = SHORT_CONSTANT_OT;
    }
    return(AO);
}

static void parse_assembly_z(void)
{   int n, min, max;
    int indirect_addressed, jumplabel_args;
    int error_flag = FALSE;
    opcodez O;

    AI.operand_count = 0;
    AI.store_variable_number = -1;
    AI.branch_label_number = -1;
    AI.text = NULL;

    opcode_names.enabled = TRUE;
    get_next_token();
    opcode_names.enabled = FALSE;

    if (token_type == DQ_TT)
    {   int i;
        AI.internal_number = -1;

        custom_opcode_z.name = (uchar *) token_text;
        custom_opcode_z.version1 = instruction_set_number;
        custom_opcode_z.version2 = instruction_set_number;
        custom_opcode_z.extension = -1;
        custom_opcode_z.flags = 0;
        custom_opcode_z.op_rules = 0;
        custom_opcode_z.flags2_set = 0;
        custom_opcode_z.no = ZERO;

        for (i=0; token_text[i]!=0; i++)
        {   if (token_text[i] == ':')
            {   token_text[i++] = 0;
                break;
            }
        }
        if (token_text[i] == 0)
            error("Opcode specification should have form \"VAR:102\"");

        n = -1;
        if (strcmp(token_text, "0OP")==0)      n=ZERO;
        if (strcmp(token_text, "1OP")==0)      n=ONE;
        if (strcmp(token_text, "2OP")==0)      n=TWO;
        if (strcmp(token_text, "VAR")==0)      n=VAR;
        if (strcmp(token_text, "EXT")==0)      n=EXT;
        if (strcmp(token_text, "VAR_LONG")==0) n=VAR_LONG;
        if (strcmp(token_text, "EXT_LONG")==0) n=EXT_LONG;

        if (i>0) token_text[i-1] = ':';

        if (n==-1)
        {   ebf_curtoken_error("Expected 0OP, 1OP, 2OP, VAR, EXT, VAR_LONG or EXT_LONG");
            n = EXT;
        }
        custom_opcode_z.no = n;

        custom_opcode_z.code = atoi(token_text+i);
        while (isdigit((uchar)token_text[i])) i++;

        {   max = 0; min = 0;
            switch(n)
            {   case ZERO: case ONE: max = 16; break;
                case VAR: case VAR_LONG: min = 32; max = 64; break;
                case EXT: case EXT_LONG: max = 256; break;
                case TWO: max = 32; break;
            }
            if ((custom_opcode_z.code < min) || (custom_opcode_z.code >= max))
            {
                error_fmt("For this operand type, opcode number must be in range %d to %d",
                          min, max-1);
                custom_opcode_z.code = min;
            }
        }

        while (token_text[i++] != 0)
        {   switch(token_text[i-1])
            {   case 'B': custom_opcode_z.flags |= Br; break;
                case 'S': custom_opcode_z.flags |= St; break;
                case 'T': custom_opcode_z.op_rules = TEXT; break;
                case 'I': custom_opcode_z.op_rules = VARIAB; break;
                case 'F': custom_opcode_z.flags2_set = atoi(token_text+i);
                          while (isdigit((uchar)token_text[i])) i++;
                          break;
                default:
                    error("Unknown flag: options are B (branch), S (store), \
T (text), I (indirect addressing), F** (set this Flags 2 bit)");
                    break;
            }
        }
        O = custom_opcode_z;
    }
    else if ((token_type == SEP_TT) && (token_value == ARROW_SEP || token_value == DARROW_SEP))
    {
        int32 start_pc = zcode_ha_size;
        int bytecount = 0;
        int isword = (token_value == DARROW_SEP);
        while (1) {
            assembly_operand AO;
            /* This isn't the start of a statement, but it's safe to
               release token texts anyway. */
            release_token_texts();
            get_next_token();
            if ((token_type == SEP_TT) && (token_value == SEMICOLON_SEP)) break;
            put_token_back();
            AO = parse_expression(ARRAY_CONTEXT);
            if (AO.marker == ERROR_MV) {
                break;
            }
            if (!isword) {
                if (AO.marker != 0)
                    error("Entries in code byte arrays must be known constants");
                if (AO.value >= 256)
                    warning("Entry in code byte array not in range 0 to 255");
            }
            if (execution_never_reaches_here) {
                continue;
            }
            if (bytecount == 0 && asm_trace_level > 0) {
                printf("%5d  +%05lx %3s %-12s", ErrorReport.line_number,
                    ((long int) zmachine_pc), "   ",
                    isword?"<words>":"<bytes>");
            }
            if (!isword) {
                byteout((AO.value & 0xFF), 0);
                bytecount++;
                if (asm_trace_level > 0) {
                    printf(" %02x", (AO.value & 0xFF));
                }
            }
            else {
                byteout(((AO.value >> 8) & 0xFF), AO.marker);
                byteout((AO.value & 0xFF), 0);
                bytecount += 2;
                if (asm_trace_level > 0) {
                    printf(" ");
                    print_operand(&AO, TRUE);
                }
            }
        }
        if (bytecount > 0 && asm_trace_level > 0) {
            printf("\n");
        }
        if (asm_trace_level>=2)
        {
            int j;
            for (j=0;start_pc<zcode_ha_size;
                 j++, start_pc++)
            {   if (j%16==0) printf("                               ");
                if (zcode_markers[start_pc] & 0x7f)
                    printf("{%s}", describe_mv_short(zcode_markers[start_pc] & 0x7f));
                printf("%02x ", zcode_holding_area[start_pc]);
            }
            if (j) printf("\n");
        }
        return;
    }
    else
    {   if (token_type != OPCODE_NAME_TT)
        {   ebf_curtoken_error("an opcode name");
            panic_mode_error_recovery();
            return;
        }
        AI.internal_number = token_value;
        O = internal_number_to_opcode_z(AI.internal_number);
    }

    indirect_addressed = (O.op_rules == VARIAB);
    jumplabel_args = (O.op_rules == LABEL);        /* only @jump */

    if (O.op_rules == TEXT)
    {   get_next_token();
        if (token_type != DQ_TT)
            ebf_curtoken_error("literal text in double-quotes");
        AI.text = token_text;
        if ((token_type == SEP_TT) && (token_value == SEMICOLON_SEP)) return;
        get_next_token();
        if ((token_type == SEP_TT) && (token_value == SEMICOLON_SEP))
        {   assemblez_instruction(&AI);
            AI.text = NULL;
            return;
        }
        ebf_curtoken_error("semicolon ';' after print string");
        AI.text = NULL;
        put_token_back();
        return;
    }

    return_sp_as_variable = TRUE;
    do
    {   get_next_token();

        if ((token_type == SEP_TT) && (token_value == SEMICOLON_SEP)) break;

        if ((token_type == SEP_TT) && (token_value == ARROW_SEP))
        {   if (AI.store_variable_number != -1)
                error("Only one '->' store destination can be given");
            get_next_token();
            if ((token_type != SYMBOL_TT)
                && (token_type != LOCAL_VARIABLE_TT))
                ebf_curtoken_error("variable name or 'sp'");
            n = globalv_z_temp_var1;
            if (token_type == LOCAL_VARIABLE_TT) n = token_value;
            else
            {   if (strcmp(token_text, "sp") == 0) n = 0;
                else
                {   if (symbols[token_value].type != GLOBAL_VARIABLE_T)
                        error_named(
                            "Store '->' destination not 'sp' or a variable:",
                            token_text);
                    else n = symbols[token_value].value;
                }
            }
            AI.store_variable_number = n;
            continue;
        }

        if ((token_type == SEP_TT) &&
            ((token_value == BRANCH_SEP) || (token_value == NBRANCH_SEP)))
        {   if (AI.branch_label_number != -1)
                error("Only one '?' branch destination can be given");

            AI.branch_flag = (token_value == BRANCH_SEP);

            opcode_names.enabled = TRUE;
            get_next_token();
            opcode_names.enabled = FALSE;

            n = -2;
            if ((token_type == OPCODE_NAME_TT)
                && (token_value == rfalse_zc)) n = -3;
            else
            if ((token_type == OPCODE_NAME_TT)
                && (token_value == rtrue_zc)) n = -4;
            else
            {   if (token_type == SYMBOL_TT)
                {   put_token_back();
                    n = parse_label();
                }
                else
                    ebf_curtoken_error("label name after '?' or '?~'");
            }
            AI.branch_label_number = n;
            continue;
        }

        if (AI.operand_count == 8)
        {   error("No assembly instruction may have more than 8 operands");
            panic_mode_error_recovery(); break;
        }

        if ((token_type == SEP_TT) && (token_value == OPEN_SQUARE_SEP))
        {   if (!indirect_addressed)
                error("This opcode does not use indirect addressing");
            if (AI.operand_count > 0)
            error("Indirect addressing can only be used on the first operand");
            AI.operand[AI.operand_count++] = parse_operand_z();
            get_next_token();
            if (!((token_type == SEP_TT) && (token_value == CLOSE_SQUARE_SEP)))
            {   ebf_curtoken_error("']'");
                put_token_back();
            }
        }
        else if (jumplabel_args)
        {   assembly_operand AO;
            put_token_back();
            INITAOTV(&AO, LONG_CONSTANT_OT, parse_label());
            AI.operand[AI.operand_count++] = AO;
        }
        else
        {   put_token_back();
            AI.operand[AI.operand_count++] = parse_operand_z();
            if ((indirect_addressed) && (AI.operand_count == 1)
                && (AI.operand[AI.operand_count-1].type == VARIABLE_OT))
            {   AI.operand[AI.operand_count-1].type = SHORT_CONSTANT_OT;
                AI.operand[AI.operand_count-1].marker = VARIABLE_MV;
            }
        }

    } while (TRUE);

    return_sp_as_variable = FALSE;


    if (O.version1 == 0)
    {   error_named("Opcode unavailable in this Z-machine version:",
            opcode_name_z(AI.internal_number));
        return;
    }

    if (((O.flags) & Br) != 0)
    {   if (AI.branch_label_number == -1)
        {   error_flag = TRUE;
            AI.branch_label_number = -2;
        }
    }
    else
    {   if (AI.branch_label_number != -1)
        {   error_flag = TRUE;
            AI.branch_label_number = -1;
        }
    }
    if (((O.flags) & St) != 0)
    {   if (AI.store_variable_number == -1)
        {   if (AI.operand_count == 0)
            {   error_flag = TRUE;
                AI.store_variable_number = globalv_z_temp_var1;
            }
            else
            {   AI.store_variable_number
                    = AI.operand[--AI.operand_count].value;
                if (AI.operand[AI.operand_count].type != VARIABLE_OT)
            error("Store destination (the last operand) is not a variable");
            }
        }
    }
    else
    {   if (AI.store_variable_number != -1)
        {   error_flag = TRUE;
            AI.store_variable_number = -1;
        }
    }

    min = 0; max = 0;
    switch(O.no)
    {   case TWO:      min = 2; max = 2;
                       /* Exception for the V6 set_colour, which can take
                          a third argument, thus forcing it into VAR form: */
                       if ((version_number == 6) && (O.code == 0x1b)) max = 3;
                       /* Also an exception for je, which can take from 1
                          argument (useless) to 4 arguments */
                       if (O.code == 0x01) { min = 1; max = 4; }
                       break;
        case VAR:      min = 0; max = 4; break;
        case VAR_LONG: min = 0; max = 8; break;
        case ONE:      min = 1; max = 1; break;
        case ZERO:     min = 0; max = 0; break;
        case EXT:      min = 0; max = 4; break;
        case EXT_LONG: min = 0; max = 8; break;
    }

    if ((AI.operand_count >= min) && (AI.operand_count <= max))
        assemblez_instruction(&AI);
    else error_flag = TRUE;

    if (error_flag)
    {   make_opcode_syntax_z(O);
        error_named("Assembly mistake: syntax is",
            opcode_syntax_string);
    }
}

static assembly_operand parse_operand_g(void)
{   assembly_operand AO;

    AO = parse_expression(ASSEMBLY_CONTEXT);
    if (AO.type == EXPRESSION_OT)
    {   ebf_error("variable or constant", "expression");
        AO.type = CONSTANT_OT;
    }
    return(AO);
}

static void parse_assembly_g(void)
{
    opcodeg O;
    assembly_operand AO;
    int error_flag = FALSE, is_macro = FALSE;

    AI.operand_count = 0;
    AI.text = NULL;

    opcode_names.enabled = TRUE;
    opcode_macros.enabled = TRUE;
    get_next_token();
    opcode_names.enabled = FALSE;
    opcode_macros.enabled = FALSE;

    if (token_type == DQ_TT) {
        char *cx;
        int badflags;

        AI.internal_number = -1;

        /* The format is @"FlagsCount:Code". Flags (which are optional)
           can include "S" for store, "SS" for two stores, "B" for branch
           format, "R" if execution never continues after the opcode. The
           Count is the number of arguments (currently limited to 0-9),
           and the Code is a decimal integer representing the opcode
           number.

           So: @"S3:123" for a three-argument opcode (load, load, store)
           whose opcode number is (decimal) 123. Or: @"2:234" for a
           two-argument opcode (load, load) whose number is 234. */

        custom_opcode_g.name = (uchar *) token_text;
        custom_opcode_g.flags = 0;
        custom_opcode_g.op_rules = 0;
        custom_opcode_g.no = 0;

        badflags = FALSE;

        for (cx = token_text; *cx && *cx != ':'; cx++) {
            if (badflags)
                continue;

            switch (*cx) {
            case 'S':
                if (custom_opcode_g.flags & St)
                    custom_opcode_g.flags |= St2;
                else
                    custom_opcode_g.flags |= St;
                break;
            case 'B':
                custom_opcode_g.flags |= Br;
                break;
            case 'R':
                custom_opcode_g.flags |= Rf;
                break;
            default:
                if (isdigit((uchar)*cx)) {
                    custom_opcode_g.no = (*cx) - '0';
                    break;
                }
                badflags = TRUE;
                error("Unknown custom opcode flag: options are B (branch), \
S (store), SS (two stores), R (execution never continues)");
                break;
            }
        }

        if (*cx != ':') {
            error("Custom opcode must have colon");
        }
        else {
            cx++;
            if (!(*cx))
                error("Custom opcode must have colon followed by opcode number");
            else
                custom_opcode_g.code = atoi(cx);
        }

        O = custom_opcode_g;
    }
    else if ((token_type == SEP_TT) && (token_value == ARROW_SEP || token_value == DARROW_SEP))
    {
        int32 start_pc = zcode_ha_size;
        int bytecount = 0;
        int isword = (token_value == DARROW_SEP);
        int32 blob_start = code_byte_entry_count;
        while (1) {
            assembly_operand AO;
            /* This isn't the start of a statement, but it's safe to
               release token texts anyway. */
            release_token_texts();
            get_next_token();
            if ((token_type == SEP_TT) && (token_value == SEMICOLON_SEP)) break;
            put_token_back();
            AO = parse_expression(ARRAY_CONTEXT);
            if (AO.marker == ERROR_MV) {
                break;
            }
            if (!isword) {
                if (AO.marker != 0)
                    error("Entries in code byte arrays must be known constants");
                if (AO.value >= 256)
                    warning("Entry in code byte array not in range 0 to 255");
            }
            if (execution_never_reaches_here) {
                continue;
            }
            code_byte_entry_add(AO.value, isword ? AO.marker : 0, isword);
        }
        if (code_byte_entry_count > blob_start) {
            int32 blob = code_byte_blob_note(blob_start,
                code_byte_entry_count - blob_start);
            if (cur_emit.capturing && !cur_emit.replaying) {
                /* The bytes ride both streams as a verbatim blob: a
                   captured event for the shadow, and an opaque
                   full-barrier anchor (i6.codebytes.<n>) in the IR that
                   the lowerer re-emits in place. */
                if (cur_emit.shadow_store)
                    llvm_capture_bytes(blob);
                llvm_direct_code_bytes(blob);
            }
            else {
                int32 i;
                if (asm_trace_level > 0)
                    printf("%5d  +%05lx %3s %-12s", ErrorReport.line_number,
                        ((long int) zmachine_pc), "   ",
                        isword?"<words>":"<bytes>");
                emit_code_byte_blob(blob);
                for (i = blob_start; i < code_byte_entry_count; i++)
                    bytecount += code_byte_entries[i].isword ? 4 : 1;
                if (asm_trace_level > 0) {
                    for (i = blob_start; i < code_byte_entry_count; i++) {
                        if (!code_byte_entries[i].isword)
                            printf(" %02x",
                                (code_byte_entries[i].value & 0xFF));
                        else
                            printf(" %08x",
                                code_byte_entries[i].value);
                    }
                }
            }
        }
        if (bytecount > 0 && asm_trace_level > 0) {
            printf("\n");
        }
        if (asm_trace_level>=2)
        {
            int j;
            for (j=0;start_pc<zcode_ha_size;
                 j++, start_pc++)
            {   if (j%16==0) printf("                               ");
                if (zcode_markers[start_pc])
                    printf("{%s}", describe_mv_short(zcode_markers[start_pc]));
                printf("%02x ", zcode_holding_area[start_pc]);
            }
            if (j) printf("\n");
        }
        return;
    }
    else {
        if (token_type != OPCODE_NAME_TT && token_type != OPCODE_MACRO_TT) {
            ebf_curtoken_error("an opcode name");
            panic_mode_error_recovery();
            return;
        }
        AI.internal_number = token_value;
        if (token_type == OPCODE_MACRO_TT) {
            O = internal_number_to_opmacro_g(AI.internal_number);
            is_macro = TRUE;
        }
        else
            O = internal_number_to_opcode_g(AI.internal_number);
    }
  
    return_sp_as_variable = TRUE;

    while (1) {
        get_next_token();
    
        if ((token_type == SEP_TT) && (token_value == SEMICOLON_SEP)) 
            break;

        if (AI.operand_count == 8) {
            error("No assembly instruction may have more than 8 operands");
            panic_mode_error_recovery(); 
            break;
        }

        if ((O.flags & Br) && (AI.operand_count == O.no-1)) {
            if (!((token_type == SEP_TT) && (token_value == BRANCH_SEP))) {
                error_flag = TRUE;
                error("Branch opcode must have '?' label");
                put_token_back();
            }
            AO.type = CONSTANT_OT;
            AO.value = parse_label();
            AO.marker = BRANCH_MV;
        }
        else {
            put_token_back();
            AO = parse_operand_g();
        }

        AI.operand[AI.operand_count] = AO;
        AI.operand_count++;
    }

    return_sp_as_variable = FALSE;

    if (O.no != AI.operand_count) {
        error_flag = TRUE;
    }

    if (!error_flag) {
        if (is_macro) {
            llvm_direct_glulx_macro(&AI, O.code);
            assembleg_macro(&AI);
        }
        else {
            llvm_direct_glulx_assembly(&AI);
            assembleg_instruction(&AI);
        }
    }

    if (error_flag) {
        make_opcode_syntax_g(O);
        error_named("Assembly mistake: syntax is",
            opcode_syntax_string);
    }
}

extern void parse_assembly(void)
{
    if (!glulx_mode)
        parse_assembly_z();
    else
        parse_assembly_g();
}

/* ========================================================================= */
/*   Data structure management routines                                      */
/* ------------------------------------------------------------------------- */

extern void init_asm_vars(void)
{   int i;

    for (i=0;i<16;i++) flags2_requirements[i]=0;

    uses_unicode_features = FALSE;
    uses_memheap_features = FALSE;
    uses_acceleration_features = FALSE;
    uses_float_features = FALSE;
    uses_extundo_features = FALSE;
    uses_double_features = FALSE;

    labels = NULL;
    sequence_points = NULL;
    sequence_point_follows = TRUE;
    label_moved_error_already_given = FALSE;

    zcode_area = NULL;

    cur_emit.events = NULL;
    cur_emit.event_count = 0;
    cur_emit.capturing = FALSE;
    cur_emit.replaying = FALSE;
    cur_emit.shadow_store = TRUE;
}

extern void asm_begin_pass(void)
{   no_instructions = 0;
    deferred_lowering_latch = deferred_lowering_wanted();
    zmachine_pc = 0;
    no_sequence_points = 0;
    next_label = 0;
    labeluse_size = 0;
    next_sequence_point = 0;
    zcode_ha_size = 0;
    execution_never_reaches_here = EXECSTATE_REACHABLE;
    cur_emit.capturing = FALSE;
    cur_emit.replaying = FALSE;
    cur_emit.shadow_store = TRUE;
    cur_emit.event_count = 0;
}

extern void asm_allocate_arrays(void)
{
    initialise_memory_list(&variables_memlist,
        sizeof(variableinfo), 200, (void**)&variables,
        "variables");

    initialise_memory_list(&labels_memlist,
        sizeof(labelinfo), 1000, (void**)&labels,
        "labels");
    initialise_memory_list(&labeluse_memlist,
        sizeof(int), 1000, (void**)&labeluse,
        "labeluse");
    if (debugfile_switch)
    {
        initialise_memory_list(&sequence_points_memlist,
            sizeof(sequencepointinfo), 1000, (void**)&sequence_points,
            "sequence points");
    }

    initialise_memory_list(&zcode_holding_area_memlist,
        sizeof(uchar), 2000, (void**)&zcode_holding_area,
        "compiled routine code area");
    initialise_memory_list(&zcode_markers_memlist,
        sizeof(uchar), 2000, (void**)&zcode_markers,
        "compiled routine markers area");

    initialise_memory_list(&named_routine_symbols_memlist,
        sizeof(int32), 1000, (void**)&named_routine_symbols,
        "named routine symbols");

    initialise_memory_list(&zcode_area_memlist,
        sizeof(uchar), 8192, (void**)&zcode_area,
        "code area");

    initialise_memory_list(&current_routine_name,
        sizeof(char), 64, NULL,
        "routine name currently being defined");

    initialise_memory_list(&cur_emit.events_memlist,
        sizeof(llvm_event), 400, (void**)&cur_emit.events,
        "llvm capture events");
}

extern void asm_free_arrays(void)
{
    free(code_byte_entries); code_byte_entries = NULL;
    code_byte_entry_count = code_byte_entry_cap = 0;
    free(code_byte_blobs); code_byte_blobs = NULL;
    code_byte_blob_count = code_byte_blob_cap = 0;

    deallocate_memory_list(&variables_memlist);

    deallocate_memory_list(&labels_memlist);
    if (debugfile_switch)
    {
        deallocate_memory_list(&sequence_points_memlist);
    }

    deallocate_memory_list(&zcode_holding_area_memlist);
    deallocate_memory_list(&zcode_markers_memlist);

    deallocate_memory_list(&named_routine_symbols_memlist);
    deallocate_memory_list(&zcode_area_memlist);
    deallocate_memory_list(&current_routine_name);
    deallocate_memory_list(&cur_emit.events_memlist);
    llvm_codegen_free();
}

/* ========================================================================= */
