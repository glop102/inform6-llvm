/* ------------------------------------------------------------------------- */
/*   "expressc" :  The expression code generator                             */
/*                                                                           */
/*   Part of Inform 6.45                                                     */
/*   copyright (c) Graham Nelson 1993 - 2025                                 */
/*                                                                           */
/* ------------------------------------------------------------------------- */

#include "header.h"

int vivc_flag;                      /*  TRUE if the last code-generated
                                        expression produced a "value in void
                                        context" error: used to help the syntax
                                        analyser recover from unknown-keyword
                                        errors, since unknown keywords are
                                        treated as yet-to-be-defined constants
                                        and thus as values in void context  */

/* These data structures are global, because they're too useful to be
   static. */
assembly_operand stack_pointer, temp_var1, temp_var2, temp_var3,
    temp_var4, zero_operand, one_operand, two_operand, three_operand,
    four_operand, valueless_operand;

static void make_operands(void)
{
    INITAOTV(&stack_pointer, LOCALVAR_OT, 0);
    INITAOTV(&temp_var1, GLOBALVAR_OT, MAX_LOCAL_VARIABLES+0);
    INITAOTV(&temp_var2, GLOBALVAR_OT, MAX_LOCAL_VARIABLES+1);
    INITAOTV(&temp_var3, GLOBALVAR_OT, MAX_LOCAL_VARIABLES+2);
    INITAOTV(&temp_var4, GLOBALVAR_OT, MAX_LOCAL_VARIABLES+3);
    INITAOTV(&zero_operand, ZEROCONSTANT_OT, 0);
    INITAOTV(&one_operand, BYTECONSTANT_OT, 1);
    INITAOTV(&two_operand, BYTECONSTANT_OT, 2);
    INITAOTV(&three_operand, BYTECONSTANT_OT, 3);
    INITAOTV(&four_operand, BYTECONSTANT_OT, 4);
    INITAOTV(&valueless_operand, OMITTED_OT, 0);
}

/* ------------------------------------------------------------------------- */
/*  The table of conditionals. (Only used in Glulx)                          */

#define ZERO_CC (500)
#define EQUAL_CC (502)
#define LT_CC (504)
#define GT_CC (506)
#define HAS_CC (508)
#define IN_CC (510)
#define OFCLASS_CC (512)
#define PROVIDES_CC (514)

#define FIRST_CC (500)
#define LAST_CC (515)

/* ------------------------------------------------------------------------- */
/*  The table of operators.

    The ordering in this table is not significant except that it must match
    the #define's in "header.h"                                              */

operator operators[NUM_OPERATORS] =
{
                         /* ------------------------ */
                         /*  Level 0:  ,             */
                         /* ------------------------ */

  { 0, SEP_TT, COMMA_SEP,       IN_U, L_A, 0, -1, 0, 0, "comma" },

                         /* ------------------------ */
                         /*  Level 1:  =             */
                         /* ------------------------ */

  { 1, SEP_TT, SETEQUALS_SEP,   IN_U, R_A, 1, -1, 1, 0,
      "assignment operator '='" },

                         /* ------------------------ */
                         /*  Level 2:  ~~  &&  ||    */
                         /* ------------------------ */

  { 2, SEP_TT, LOGAND_SEP,      IN_U, L_A, 0, -1, 0, LOGOR_OP,
      "logical conjunction '&&'" },
  { 2, SEP_TT, LOGOR_SEP,       IN_U, L_A, 0, -1, 0, LOGAND_OP,
      "logical disjunction '||'" },
  { 2, SEP_TT, LOGNOT_SEP,     PRE_U, R_A, 0, -1, 0, LOGNOT_OP,
      "logical negation '~~'" },

                         /* ------------------------ */
                         /*  Level 3:  ==  ~=        */
                         /*            >  >=  <  <=  */
                         /*            has  hasnt    */
                         /*            in  notin     */
                         /*            provides      */
                         /*            ofclass       */
                         /* ------------------------ */

  { 3,     -1, -1,                -1, 0, 0, ZERO_CC+0, 0, NONZERO_OP,
      "expression used as condition then negated" },
  { 3,     -1, -1,                -1, 0, 0, ZERO_CC+1, 0, ZERO_OP,
      "expression used as condition" },
  { 3, SEP_TT, CONDEQUALS_SEP,  IN_U, 0, 0, EQUAL_CC+0, 0, NOTEQUAL_OP,
      "'==' condition" },
  { 3, SEP_TT, NOTEQUAL_SEP,    IN_U, 0, 0, EQUAL_CC+1, 0, CONDEQUALS_OP,
      "'~=' condition" },
  { 3, SEP_TT, GE_SEP,          IN_U, 0, 0, LT_CC+1, 0, LESS_OP,
      "'>=' condition" },
  { 3, SEP_TT, GREATER_SEP,     IN_U, 0, 0, GT_CC+0, 0, LE_OP,
      "'>' condition" },
  { 3, SEP_TT, LE_SEP,          IN_U, 0, 0, GT_CC+1, 0, GREATER_OP,
      "'<=' condition" },
  { 3, SEP_TT, LESS_SEP,        IN_U, 0, 0, LT_CC+0, 0, GE_OP,
      "'<' condition" },
  { 3, CND_TT, HAS_COND,        IN_U, 0, 0, HAS_CC+0, 0, HASNT_OP,
      "'has' condition" },
  { 3, CND_TT, HASNT_COND,      IN_U, 0, 0, HAS_CC+1, 0, HAS_OP,
      "'hasnt' condition" },
  { 3, CND_TT, IN_COND,         IN_U, 0, 0, IN_CC+0, 0, NOTIN_OP,
      "'in' condition" },
  { 3, CND_TT, NOTIN_COND,      IN_U, 0, 0, IN_CC+1, 0, IN_OP,
      "'notin' condition" },
  { 3, CND_TT, OFCLASS_COND,    IN_U, 0, 0, OFCLASS_CC+0, 0, NOTOFCLASS_OP,
      "'ofclass' condition" },
  { 3, CND_TT, PROVIDES_COND,   IN_U, 0, 0, PROVIDES_CC+0, 0, NOTPROVIDES_OP,
      "'provides' condition" },
  { 3,     -1, -1,                -1, 0, 0, OFCLASS_CC+1, 0, OFCLASS_OP,
      "negated 'ofclass' condition" },
  { 3,     -1, -1,                -1, 0, 0, PROVIDES_CC+1, 0, PROVIDES_OP,
      "negated 'provides' condition" },

                         /* ------------------------ */
                         /*  Level 4:  or            */
                         /* ------------------------ */

  { 4, CND_TT, OR_COND,         IN_U, L_A, 0, -1, 0, 0, "'or'" },

                         /* ------------------------ */
                         /*  Level 5:  +  binary -   */
                         /* ------------------------ */

  { 5, SEP_TT, PLUS_SEP,        IN_U, L_A, 0, add_gc, 0, 0, "'+'" },
  { 5, SEP_TT, MINUS_SEP,       IN_U, L_A, 0, sub_gc, 0, 0, "'-'" },

                         /* ------------------------ */
                         /*  Level 6:  *  /  %       */
                         /*            &  |  ~       */
                         /* ------------------------ */

  { 6, SEP_TT, TIMES_SEP,       IN_U, L_A, 0, mul_gc, 0, 0, "'*'" },
  { 6, SEP_TT, DIVIDE_SEP,      IN_U, L_A, 0, div_gc, 0, 0, "'/'" },
  { 6, SEP_TT, REMAINDER_SEP,   IN_U, L_A, 0, mod_gc, 0, 0,
      "remainder after division '%'" },
  { 6, SEP_TT, ARTAND_SEP,      IN_U, L_A, 0, bitand_gc, 0, 0,
      "bitwise AND '&'" },
  { 6, SEP_TT, ARTOR_SEP,       IN_U, L_A, 0, bitor_gc, 0, 0,
      "bitwise OR '|'" },
  { 6, SEP_TT, ARTNOT_SEP,     PRE_U, R_A, 0, bitnot_gc, 0, 0,
      "bitwise NOT '~'" },

                         /* ------------------------ */
                         /*  Level 7:  ->  -->       */
                         /* ------------------------ */

  { 7, SEP_TT, ARROW_SEP,       IN_U, L_A, 0, -1, 0, 0,
      "byte array operator '->'" },
  { 7, SEP_TT, DARROW_SEP,      IN_U, L_A, 0, -1, 0, 0,
      "word array operator '-->'" },

                         /* ------------------------ */
                         /*  Level 8:  unary -       */
                         /* ------------------------ */

  { 8, SEP_TT, UNARY_MINUS_SEP, PRE_U, R_A, 0, neg_gc, 0, 0,
      "unary minus" },

                         /* ------------------------ */
                         /*  Level 9:  ++  --        */
                         /*  (prefix or postfix)     */
                         /* ------------------------ */

  { 9, SEP_TT, INC_SEP,         PRE_U, R_A, 2, -1, 1, 0,
      "pre-increment operator '++'" },
  { 9, SEP_TT, POST_INC_SEP,   POST_U, R_A, 3, -1, 1, 0,
      "post-increment operator '++'" },
  { 9, SEP_TT, DEC_SEP,         PRE_U, R_A, 4, -1, 1, 0,
      "pre-decrement operator '--'" },
  { 9, SEP_TT, POST_DEC_SEP,   POST_U, R_A, 5, -1, 1, 0,
      "post-decrement operator '--'" },

                         /* ------------------------ */
                         /*  Level 10: .&  .#        */
                         /*            ..&  ..#      */
                         /* ------------------------ */

  {10, SEP_TT, PROPADD_SEP,     IN_U, L_A, 0, -1, 0, 0,
      "property address operator '.&'" },
  {10, SEP_TT, PROPNUM_SEP,     IN_U, L_A, 0, -1, 0, 0,
      "property length operator '.#'" },
  {10, SEP_TT, MPROPADD_SEP,    IN_U, L_A, 0, -1, 0, 0,
      "individual property address operator '..&'" },
  {10, SEP_TT, MPROPNUM_SEP,    IN_U, L_A, 0, -1, 0, 0,
      "individual property length operator '..#'" },

                         /* ------------------------ */
                         /*  Level 11:  function (   */
                         /* ------------------------ */

  {11, SEP_TT, OPENB_SEP,       IN_U, L_A, 0, -1, 1, 0,
      "function call" },

                         /* ------------------------ */
                         /*  Level 12:  .  ..        */
                         /* ------------------------ */

  {12, SEP_TT, MESSAGE_SEP,     IN_U, L_A, 0, -1, 0, 0,
      "individual property selector '..'" },
  {12, SEP_TT, PROPERTY_SEP,    IN_U, L_A, 0, -1, 0, 0,
      "property selector '.'" },

                         /* ------------------------ */
                         /*  Level 13:  ::           */
                         /* ------------------------ */

  {13, SEP_TT, SUPERCLASS_SEP,  IN_U, L_A, 0, -1, 0, 0,
      "superclass operator '::'" },

                         /* ------------------------ */
                         /*  Miscellaneous operators */
                         /*  generated at lvalue     */
                         /*  checking time           */
                         /* ------------------------ */

  { 1,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      ->   =   */
      "byte array entry assignment" },
  { 1,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      -->  =   */
      "word array entry assignment" },
  { 1,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      ..   =   */
      "individual property assignment" },
  { 1,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      .    =   */
      "common property assignment" },

  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   ++ ->       */
      "byte array entry preincrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   ++ -->      */
      "word array entry preincrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   ++ ..       */
      "individual property preincrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   ++ .        */
      "common property preincrement" },

  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   -- ->       */
      "byte array entry predecrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   -- -->      */
      "word array entry predecrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   -- ..       */
      "individual property predecrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   -- .        */
      "common property predecrement" },

  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      ->  ++   */
      "byte array entry postincrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      --> ++   */
      "word array entry postincrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      ..  ++   */
      "individual property postincrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      .   ++   */
      "common property postincrement" },

  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      ->  --   */
      "byte array entry postdecrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      --> --   */
      "word array entry postdecrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      ..  --   */
      "individual property postdecrement" },
  { 9,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*      .   --   */
      "common property postdecrement" },

  {11,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   x.y(args)   */
      "call to common property" },
  {11,     -1, -1,              -1,   -1,  0, -1, 1, 0, /*   x..y(args)  */
      "call to individual property" },

                         /* ------------------------ */
                         /*  And one Glulx-only op   */
                         /*  which just pushes its   */
                         /*  argument on the stack,  */
                         /*  unchanged.              */
                         /* ------------------------ */

  {14,     -1, -1,              -1,   -1,  0, -1, 1, 0,     
      "push on stack" }
};

static void value_in_void_context(assembly_operand AO)
{   char *t;


    switch(AO.type)
    {   case CONSTANT_OT:
        case HALFCONSTANT_OT:
        case BYTECONSTANT_OT:
        case ZEROCONSTANT_OT:
            t = "<constant>";
            if (AO.marker == SYMBOL_MV)
                t = (symbols[AO.value].name);
            break;
        case GLOBALVAR_OT:
        case LOCALVAR_OT:
            t = variable_name(AO.value);
            break;
        default:
            compiler_error("Unable to print value in void context");
            t = "<expression>";
            break;
    }
    vivc_flag = TRUE;

    ebf_error("expression with side-effects", t);
}

/* ------------------------------------------------------------------------- */
/*   Expression diagnostics                                                   */
/*                                                                            */
/*   Code generation proper (below) says nothing to the user about the        */
/*   expression. This separate walk issues the errors and warnings which      */
/*   upstream's code generator would, in the same order: operands right to    */
/*   left, then the operator itself.                                          */
/* ------------------------------------------------------------------------- */

/* The operand a generated child would present to its parent's
   diagnostics: leaves keep their parse operand; anything computed lands
   on the stack or in a temporary, which the symbol checks ignore. */
static assembly_operand diagnose_child_value(int n)
{
    if (ET[n].down == -1) return ET[n].value;
    return stack_pointer;
}

/* The diagnostics of an array access: static-array writes, '->' width
   warnings, and the strict-mode compile-time bounds check. */
static void diagnose_memory_access(int data_len, int read_flag,
    assembly_operand AO1, assembly_operand AO2)
{
    int x, y = 0;
    int32 size, low, max, arr_type;

    if (AO1.marker != ARRAY_MV && AO1.marker != STATIC_ARRAY_MV)
        return;

    size = -1;
    for (x=0; x<no_arrays; x++)
    {   if (((AO1.marker == ARRAY_MV) == (!arrays[x].loc))
            && (AO1.value == symbols[arrays[x].symbol].value))
        {   size = arrays[x].size; y=x;
        }
    }
    if (size == -1)
    {   compiler_error("Array size can't be found");
        return;
    }
    arr_type = arrays[y].type;

    if (arrays[y].loc && !read_flag)
        error("Cannot write to a static array");

    if (!is_systemfile())
    {   if (data_len == 1)
        {   if ((arr_type == WORD_ARRAY) || (arr_type == TABLE_ARRAY))
                warning("Using '->' to access a --> or table array");
        }
        else
        {   if ((arr_type == BYTE_ARRAY) || (arr_type == STRING_ARRAY))
                warning("Using '-->' to access a -> or string array");
        }
    }

    if ((!runtime_error_checking_switch) || (veneer_mode))
        return;
    if (!(is_constant_ot(AO2.type) && AO2.marker == 0))
        return;

    max = size;
    if (data_len == 1
        && ((arr_type == WORD_ARRAY) || (arr_type == TABLE_ARRAY)))
        max = size*4 + 3;
    if (data_len == 4
        && ((arr_type == BYTE_ARRAY) || (arr_type == STRING_ARRAY)
            || (arr_type == BUFFER_ARRAY)))
        max = (size-3)/4;
    max++;
    low = 0;
    if (((arr_type == STRING_ARRAY) || (arr_type == TABLE_ARRAY))
        && (!read_flag))
    {   if ((arr_type == TABLE_ARRAY) && data_len == 1)
            low = 4;
        else low = 1;
    }
    if (AO2.value < low || AO2.value >= max)
        error("Array reference is out-of-bounds");
}

/* The diagnostics of a condition. The simple comparisons have none. */
static void diagnose_conditional(int opnum,
    assembly_operand AO1, assembly_operand AO2)
{
    /* Each pair of numbers is a condition and its negation. */
    switch (operators[opnum].opcode_number_g & ~1) {

    case HAS_CC:
        check_warn_symbol_type(&AO1, OBJECT_T, 0, "\"has/hasnt\" expression");
        check_warn_symbol_type(&AO2, ATTRIBUTE_T, 0, "\"has/hasnt\" expression");
        if (runtime_error_checking_switch
            && is_constant_ot(AO2.type) && AO2.marker == 0
            && ((AO2.value < 0) || (AO2.value >= NUM_ATTR_BYTES*8)))
            error("'has'/'hasnt' applied to illegal attribute number");
        break;

    case IN_CC:
        check_warn_symbol_type(&AO1, OBJECT_T, 0, "\"in/notin\" expression");
        check_warn_symbol_type(&AO2, OBJECT_T, CLASS_T, "\"in/notin\" expression");
        break;

    case OFCLASS_CC:
        check_warn_symbol_type(&AO2, CLASS_T, 0, "\"ofclass\" expression");
        break;

    case PROVIDES_CC:
        check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\"provides\" expression");
        break;
    }
}

static void diagnose_code_from(int n, int void_flag)
{
    int i, j, below, opnum, arity;
    assembly_operand AO1, AO2;

    below = ET[n].down;
    if (below == -1)
    {   if ((void_flag) && (ET[n].value.type != OMITTED_OT))
            value_in_void_context(ET[n].value);
        return;
    }

    opnum = ET[n].operator_number;

    if (opnum == COMMA_OP)
    {   diagnose_code_from(below, TRUE);
        diagnose_code_from(ET[below].right, void_flag);
        goto OperatorDiagnosed;
    }

    if ((opnum == LOGAND_OP) || (opnum == LOGOR_OP))
    {   diagnose_code_from(below, FALSE);
        diagnose_code_from(ET[below].right, FALSE);
        goto OperatorDiagnosed;
    }

    if (opnum == -1) return;

    i=below; arity = 0;
    while (i != -1)
    {   i = ET[i].right; arity++;
    }
    for (j=arity;j>0;j--)
    {   int k = 1;
        i = below;
        while (k<j)
        {   k++; i = ET[i].right;
        }
        diagnose_code_from(i, FALSE);
    }

    if (operators[opnum].opcode_number_g >= FIRST_CC
        && operators[opnum].opcode_number_g <= LAST_CC)
    {   /* Conditional terms: these are checked once per right-hand
           operand of an "or" chain. */
        AO1 = diagnose_child_value(below);
        for (i = ET[below].right; i != -1; i = ET[i].right)
            diagnose_conditional(opnum, AO1, diagnose_child_value(i));
        goto OperatorDiagnosed;
    }

    if (void_flag && (!(operators[opnum].side_effect)))
        error_named("Evaluating this has no effect:",
            operators[opnum].description);

    if (operators[opnum].opcode_number_g == -1)
    switch(opnum)
    {
        case ARROW_OP:
             diagnose_memory_access(1, TRUE,
                 diagnose_child_value(below),
                 diagnose_child_value(ET[below].right));
             break;
        case DARROW_OP:
             diagnose_memory_access(4, TRUE,
                 diagnose_child_value(below),
                 diagnose_child_value(ET[below].right));
             break;
        case ARROW_SETEQUALS_OP:
             diagnose_memory_access(1, FALSE,
                 diagnose_child_value(below),
                 diagnose_child_value(ET[below].right));
             break;
        case DARROW_SETEQUALS_OP:
             diagnose_memory_access(4, FALSE,
                 diagnose_child_value(below),
                 diagnose_child_value(ET[below].right));
             break;
        /* The ->++/-->-- families have no such checks in upstream. */

        case PROPERTY_OP:
        case MESSAGE_OP:
        case PROPERTY_SETEQUALS_OP:
        case MESSAGE_SETEQUALS_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_type(&AO1, OBJECT_T, CLASS_T, "\".\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\".\" expression");
             break;
        case MPROP_ADD_OP:
        case PROP_ADD_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_type(&AO1, OBJECT_T, CLASS_T, "\".&\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\".&\" expression");
             break;
        case MPROP_NUM_OP:
        case PROP_NUM_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_type(&AO1, OBJECT_T, CLASS_T, "\".#\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\".#\" expression");
             break;
        case PROP_CALL_OP:
        case MESSAGE_CALL_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_has_metaclass(&AO1, "\".()\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\".()\" expression");
             break;
        case MESSAGE_INC_OP:
        case PROPERTY_INC_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_type(&AO1, OBJECT_T, CLASS_T, "\"++.\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\"++.\" expression");
             break;
        case MESSAGE_DEC_OP:
        case PROPERTY_DEC_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_type(&AO1, OBJECT_T, CLASS_T, "\"--.\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\"--.\" expression");
             break;
        case MESSAGE_POST_INC_OP:
        case PROPERTY_POST_INC_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_type(&AO1, OBJECT_T, CLASS_T, "\".++\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\".++\" expression");
             break;
        case MESSAGE_POST_DEC_OP:
        case PROPERTY_POST_DEC_OP:
             AO1 = diagnose_child_value(below);
             AO2 = diagnose_child_value(ET[below].right);
             check_warn_symbol_type(&AO1, OBJECT_T, CLASS_T, "\".--\" expression");
             check_warn_symbol_type(&AO2, PROPERTY_T, INDIVIDUAL_PROPERTY_T, "\".--\" expression");
             break;

        case FCALL_OP:
             AO1 = diagnose_child_value(below);
             if (AO1.type == SYSFUN_OT)
             {   int sf_number = AO1.value;
                 i = ET[below].right;
                 j = 0;
                 if (i == -1)
                     error("Argument to system function missing");
                 else
                 {   while (i != -1) { j++; i = ET[i].right; }
                     if (((sf_number != INDIRECT_SYSF) &&
                         (sf_number != GLK_SYSF) &&
                         (sf_number != RANDOM_SYSF) && (j > 1)))
                         error("System function given with too many arguments");
                 }
                 if (sf_number == RANDOM_SYSF && j > 1)
                 {   int arg_c, arg_et;
                     for (arg_c=0, arg_et=ET[below].right; arg_c<j;
                          arg_c++, arg_et = ET[arg_et].right)
                     {   AO2 = diagnose_child_value(arg_et);
                         if (AO2.type == LOCALVAR_OT
                             || AO2.type == GLOBALVAR_OT)
                  error("Only constants can be used as possible 'random' results");
                     }
                 }
                 if (sf_number == INDIRECT_SYSF && ET[below].right != -1)
                 {   AO2 = diagnose_child_value(ET[below].right);
                     check_warn_symbol_type(&AO2, ROUTINE_T, 0, "indirect function call");
                 }
             }
             else
                 check_warn_symbol_type(&AO1, ROUTINE_T, 0, "function call");
             break;

        default:
             break;
    }

    OperatorDiagnosed:

    if (void_flag && (operators[opnum].precedence == 2
        || operators[opnum].precedence == 3))
        warning("Logical expression has no side-effects");
}

static int direct_constant_operand(assembly_operand AO)
{
    return AO.type == ZEROCONSTANT_OT || AO.type == BYTECONSTANT_OT
        || AO.type == HALFCONSTANT_OT || AO.type == CONSTANT_OT;
}

static int direct_local_operand(assembly_operand AO)
{
    return AO.type == LOCALVAR_OT && AO.value >= 1
        && AO.value <= no_locals;
}

static llvm_direct_value direct_operand_value(assembly_operand AO)
{
    if (direct_constant_operand(AO))
        return llvm_direct_constant(AO.value, AO.marker, AO.symindex);
    if (direct_local_operand(AO))
        return llvm_direct_load_local(AO.value);
    if (AO.type == GLOBALVAR_OT)
        return llvm_direct_load_global(AO.value);
    llvm_direct_reject("unsupported expression operand");
    return NULL;
}

static llvm_direct_value direct_store_operand(assembly_operand AO,
    llvm_direct_value value)
{
    if (direct_local_operand(AO))
        return llvm_direct_store_local_value(AO.value, value);
    if (AO.type == GLOBALVAR_OT)
        return llvm_direct_store_global_value(AO.value, value);
    llvm_direct_reject("unsupported assignment destination");
    return NULL;
}

static void direct_expression_condition(int node,
    llvm_direct_block true_block, llvm_direct_block false_block,
    int branch_on_true);
static llvm_direct_value direct_expression_value(int node);
static llvm_direct_value direct_checked_object_value(llvm_direct_value obj,
    const assembly_operand *leaf, int rte_number, int allow_classes);
static int direct_attribute_needs_branches(int node);
static llvm_direct_value direct_attribute_test(int node,
    llvm_direct_block true_block, llvm_direct_block false_block);

/* Collect an operator node's children into a freshly allocated list;
   the caller frees *nodes_out (always allocated, even when empty). */
static int direct_collect_children(int first, int **nodes_out)
{
    int child, count = 0;
    int *nodes;
    for (child = first; child != -1; child = ET[child].right)
        count++;
    nodes = malloc((size_t)(count ? count : 1) * sizeof(*nodes));
    if (!nodes)
        fatalerror("Out of memory collecting direct call children");
    count = 0;
    for (child = first; child != -1; child = ET[child].right)
        nodes[count++] = child;
    *nodes_out = nodes;
    return count;
}

/* Collect exactly n children into the caller's buffer; FALSE if the
   node has any other number. */
static int direct_collect_exactly(int first, int *nodes, int n)
{
    int child, count = 0;
    for (child = first; child != -1; child = ET[child].right) {
        if (count >= n) return FALSE;
        nodes[count++] = child;
    }
    return count == n;
}

/* Evaluate an operand list the way upstream does:
   subtree code runs right to left, but leaf variable operands are read
   by the consuming instruction itself, after all subtree code, so leaf
   loads come last (in decode order). FALSE on rejection. */
static int direct_evaluate_children(const int *nodes,
    llvm_direct_value *values, int count)
{
    int i;
    for (i = count - 1; i >= 0; i--)
        if (ET[nodes[i]].down != -1) {
            values[i] = direct_expression_value(nodes[i]);
            if (!values[i]) return FALSE;
        }
    for (i = 0; i < count; i++)
        if (ET[nodes[i]].down == -1) {
            values[i] = direct_operand_value(ET[nodes[i]].value);
            if (!values[i]) return FALSE;
        }
    return TRUE;
}

static llvm_direct_value direct_veneer_value(int vr)
{
    assembly_operand op = veneer_routine(vr);
    return llvm_direct_constant(op.value, op.marker, op.symindex);
}

static llvm_direct_value direct_veneer_call(int vr,
    llvm_direct_value *args, int count)
{
    llvm_direct_value function = direct_veneer_value(vr);
    if (!function) return NULL;
    return llvm_direct_call(function, args, count);
}

/* random(x) for a single argument: positive ranges become @random plus
   one; zero or negative arguments seed the generator and yield zero.
   Upstream decides constant arguments at compile time and branches for
   variables; mirror both shapes. */
static llvm_direct_value direct_random_call(int argument_node,
    llvm_direct_value argument)
{
    llvm_direct_value one, result, seed;
    if (ET[argument_node].down == -1
        && direct_constant_operand(ET[argument_node].value)
        && ET[argument_node].value.marker == 0) {
        int32 range = ET[argument_node].value.value;
        if (range > 0) {
            result = llvm_direct_glulx_op("random", &argument, 1);
            one = llvm_direct_constant(1, 0, 0);
            return llvm_direct_binary(PLUS_OP, result, one);
        }
        seed = llvm_direct_constant(-range, 0, 0);
        if (!llvm_direct_glulx_op("setrandom", &seed, 1)) return NULL;
        return llvm_direct_constant(0, 0, 0);
    }
    {   llvm_direct_block seed_block = llvm_direct_new_block();
        llvm_direct_block range_block = llvm_direct_new_block();
        llvm_direct_block join_block = llvm_direct_new_block();
        llvm_direct_block seed_from, range_from;
        llvm_direct_value zero, seeded, ranged, comparison;

        zero = llvm_direct_constant(0, 0, 0);
        comparison = llvm_direct_compare(LE_OP, argument, zero);
        llvm_direct_branch(comparison, seed_block, range_block);

        llvm_direct_bind_block(range_block);
        ranged = llvm_direct_glulx_op("random", &argument, 1);
        one = llvm_direct_constant(1, 0, 0);
        ranged = llvm_direct_binary(PLUS_OP, ranged, one);
        range_from = llvm_direct_current_block();
        llvm_direct_jump_block(join_block);

        llvm_direct_bind_block(seed_block);
        seed = llvm_direct_unary(UNARY_MINUS_OP, argument);
        if (!llvm_direct_glulx_op("setrandom", &seed, 1)) return NULL;
        seeded = llvm_direct_constant(0, 0, 0);
        seed_from = llvm_direct_current_block();
        llvm_direct_jump_block(join_block);

        llvm_direct_bind_block(join_block);
        return llvm_direct_phi(ranged, range_from, seeded, seed_from);
    }
}

static llvm_direct_value direct_tree_field(llvm_direct_value object,
    int field)
{
    llvm_direct_value args[2];
    args[0] = object;
    args[1] = llvm_direct_constant(field, 0, 0);
    return llvm_direct_glulx_op("aload", args, 2);
}

/* youngest(object): the last in its chain of children. elder(object): the
   sibling just before it. Either is 0 if there is none. Both walk a sibling
   chain, stopping before 0 or before the object itself. */
static llvm_direct_value direct_walk_siblings(llvm_direct_value object,
    int elder)
{
    /* Every (value, block) pair that leads to the result. */
    llvm_direct_value values[4], parent = object, first, cursor, sibling;
    llvm_direct_block from[4], next, loop, done;
    int count = 0;

    loop = llvm_direct_new_block();
    done = llvm_direct_new_block();

    if (elder) {
        parent = direct_tree_field(object, GOBJFIELD_PARENT());
        next = llvm_direct_new_block();
        values[count] = parent;
        from[count++] = llvm_direct_current_block();
        llvm_direct_branch(parent, next, done);
        llvm_direct_bind_block(next);
    }

    first = direct_tree_field(parent, GOBJFIELD_CHILD());
    next = llvm_direct_new_block();
    values[count] = first;
    from[count++] = llvm_direct_current_block();
    llvm_direct_branch(first, next, done);
    llvm_direct_bind_block(next);

    if (elder) {
        /* The eldest child has no elder. */
        values[count] = llvm_direct_constant(0, 0, 0);
        from[count++] = llvm_direct_current_block();
        llvm_direct_branch(
            llvm_direct_compare(CONDEQUALS_OP, first, object), done, loop);
    }
    else
        llvm_direct_jump_block(loop);

    llvm_direct_bind_block(loop);
    cursor = llvm_direct_phi_empty();
    llvm_direct_phi_add(cursor, first, next);
    sibling = direct_tree_field(cursor, GOBJFIELD_SIBLING());
    llvm_direct_phi_add(cursor, sibling, llvm_direct_current_block());
    values[count] = cursor;
    from[count++] = llvm_direct_current_block();
    if (elder)
        llvm_direct_branch(
            llvm_direct_compare(CONDEQUALS_OP, sibling, object), done, loop);
    else
        llvm_direct_branch(sibling, loop, done);

    llvm_direct_bind_block(done);
    return llvm_direct_phi_list(values, from, count);
}

/* A function-call node: the first child is the function (or a system
   function selector), the rest are arguments. Upstream
   evaluates every child right to left, with the function address last;
   mirror that order so side effects in arguments match upstream. */
static llvm_direct_value direct_function_call_1(int sysfun,
    const int *nodes, llvm_direct_value *values, int count)
{
    llvm_direct_value function;
    int field = -1;
    int address_index = 0, argument_start = 1, veneer = -1;

    switch (sysfun) {
    case -1:
        break;
    case INDIRECT_SYSF:
        if (count < 1) {
            llvm_direct_reject("invalid indirect call");
            return NULL;
        }
        break;
    case GLK_SYSF:
        veneer = Glk__Wrap_VR;
        address_index = -1;
        argument_start = 0;
        break;
    case METACLASS_SYSF:
        if (count != 1) {
            llvm_direct_reject("invalid metaclass call");
            return NULL;
        }
        veneer = Metaclass_VR;
        address_index = -1;
        argument_start = 0;
        break;
    case RANDOM_SYSF:
        if (count != 1) {
            /* Multi-argument random: a word array of the constant
               alternatives, indexed by @random count. */
            llvm_direct_value args[2], index;
            int32 addr;
            int arg_c;
            if (count < 1) {
                llvm_direct_reject("unsupported random arity");
                return NULL;
            }
            for (arg_c = 0; arg_c < count; arg_c++)
                if (ET[nodes[arg_c]].down != -1
                    || ET[nodes[arg_c]].value.type == LOCALVAR_OT
                    || ET[nodes[arg_c]].value.type == GLOBALVAR_OT) {
                    llvm_direct_reject("non-constant random alternative");
                    return NULL;
                }
            addr = begin_word_array();
            for (arg_c = 0; arg_c < count; arg_c++)
                array_entry(arg_c, FALSE, ET[nodes[arg_c]].value);
            finish_array(count, FALSE);
            args[0] = llvm_direct_constant(count, 0, 0);
            index = llvm_direct_glulx_op("random", args, 1);
            if (!index) return NULL;
            args[0] = llvm_direct_constant(addr, ARRAY_MV, -1);
            args[1] = index;
            return llvm_direct_glulx_op("aload", args, 2);
        }
        if (!direct_evaluate_children(nodes, values, 1)) return NULL;
        return direct_random_call(nodes[0], values[0]);
    case PARENT_SYSF:
    case CHILD_SYSF:
    case ELDEST_SYSF:
    case SIBLING_SYSF:
    case YOUNGER_SYSF:
        if (count != 1) {
            llvm_direct_reject("invalid object-tree call");
            return NULL;
        }
        field = (sysfun == PARENT_SYSF) ? GOBJFIELD_PARENT()
            : (sysfun == SIBLING_SYSF || sysfun == YOUNGER_SYSF)
            ? GOBJFIELD_SIBLING() : GOBJFIELD_CHILD();
        {   llvm_direct_value args[2];
            if (!direct_evaluate_children(nodes, values, 1)) return NULL;
            if (runtime_error_checking_switch && !veneer_mode) {
                int rte = (sysfun == PARENT_SYSF) ? PARENT_RTE
                    : (sysfun == CHILD_SYSF) ? CHILD_RTE
                    : (sysfun == ELDEST_SYSF) ? ELDEST_RTE
                    : (sysfun == SIBLING_SYSF) ? SIBLING_RTE : YOUNGER_RTE;
                values[0] = direct_checked_object_value(values[0],
                    ET[nodes[0]].down == -1 ? &ET[nodes[0]].value : NULL,
                    rte, FALSE);
            }
            args[0] = values[0];
            args[1] = llvm_direct_constant(field, 0, 0);
            return llvm_direct_glulx_op("aload", args, 2);
        }
    case CHILDREN_SYSF:
        if (count != 1) {
            llvm_direct_reject("invalid object-tree call");
            return NULL;
        }
        /* Count the children by walking the sibling chain, as upstream's
           inline loop does. */
        {   llvm_direct_value args[2], entry_child, counter, cursor;
            llvm_direct_value bumped, sibling;
            llvm_direct_block entry_from, head, body, body_from, done;
            if (!direct_evaluate_children(nodes, values, 1)) return NULL;
            if (runtime_error_checking_switch && !veneer_mode)
                values[0] = direct_checked_object_value(values[0],
                    ET[nodes[0]].down == -1 ? &ET[nodes[0]].value : NULL,
                    CHILDREN_RTE, FALSE);
            args[0] = values[0];
            args[1] = llvm_direct_constant(GOBJFIELD_CHILD(), 0, 0);
            entry_child = llvm_direct_glulx_op("aload", args, 2);
            entry_from = llvm_direct_current_block();
            head = llvm_direct_new_block();
            body = llvm_direct_new_block();
            done = llvm_direct_new_block();
            llvm_direct_jump_block(head);
            llvm_direct_bind_block(head);
            counter = llvm_direct_phi_empty();
            cursor = llvm_direct_phi_empty();
            llvm_direct_phi_add(counter, llvm_direct_constant(0, 0, 0),
                entry_from);
            llvm_direct_phi_add(cursor, entry_child, entry_from);
            llvm_direct_branch(cursor, body, done);
            llvm_direct_bind_block(body);
            bumped = llvm_direct_binary(PLUS_OP, counter,
                llvm_direct_constant(1, 0, 0));
            args[0] = cursor;
            args[1] = llvm_direct_constant(GOBJFIELD_SIBLING(), 0, 0);
            sibling = llvm_direct_glulx_op("aload", args, 2);
            body_from = llvm_direct_current_block();
            llvm_direct_jump_block(head);
            llvm_direct_phi_add(counter, bumped, body_from);
            llvm_direct_phi_add(cursor, sibling, body_from);
            llvm_direct_bind_block(done);
            return counter;
        }
    case YOUNGEST_SYSF:
    case ELDER_SYSF:
        if (count != 1) {
            llvm_direct_reject("invalid object-tree call");
            return NULL;
        }
        if (!direct_evaluate_children(nodes, values, 1)) return NULL;
        /* Upstream reports YOUNGEST_RTE for both. */
        if (runtime_error_checking_switch && !veneer_mode)
            values[0] = direct_checked_object_value(values[0],
                ET[nodes[0]].down == -1 ? &ET[nodes[0]].value : NULL,
                YOUNGEST_RTE, FALSE);
        return direct_walk_siblings(values[0], sysfun == ELDER_SYSF);
    default:
        llvm_direct_reject("unsupported system function");
        return NULL;
    }

    if (!direct_evaluate_children(nodes, values, count)) return NULL;
    if (address_index >= 0)
        function = values[address_index];
    else
        function = direct_veneer_value(veneer);
    return llvm_direct_call(function, values + argument_start,
        count - argument_start);
}

static llvm_direct_value direct_function_call(int node)
{
    int first = ET[node].down;
    int *nodes;
    llvm_direct_value *values, result;
    int count, sysfun = -1;

    if (first == -1) {
        llvm_direct_reject("invalid call tree");
        return NULL;
    }
    if (ET[first].down == -1 && ET[first].value.type == SYSFUN_OT)
        sysfun = ET[first].value.value;

    count = direct_collect_children(
        sysfun == -1 ? first : ET[first].right, &nodes);
    values = malloc((size_t)(count ? count : 1) * sizeof(*values));
    if (!values)
        fatalerror("Out of memory evaluating direct call children");
    result = direct_function_call_1(sysfun, nodes, values, count);
    free(nodes);
    free(values);
    return result;
}

/* Mirror of access_memory's bounds table for an array recognized from
   its backpatch marker: the permitted index range, the encoded type and
   size the error veneer reports, and the array number. Warnings and
   errors come from diagnose_memory_access. FALSE if the array cannot be
   found. */
static int direct_array_bounds(int oc, assembly_operand AO1, int32 *low_out,
    int32 *max_out, int32 *type_out, int32 *size_out, int32 *number_out)
{
    int x, y = -1, data_len, read_flag;
    int32 size = -1, type, low = 0, max;

    data_len = (oc == aloadb_gc || oc == astoreb_gc) ? 1 : 4;
    read_flag = (oc == aloadb_gc || oc == aload_gc);
    for (x = 0; x < no_arrays; x++) {
        if (((AO1.marker == ARRAY_MV) == (!arrays[x].loc))
            && (AO1.value == symbols[arrays[x].symbol].value)) {
            size = arrays[x].size;
            y = x;
        }
    }
    if (y < 0) return FALSE;

    type = arrays[y].type;
    max = size;
    if (data_len == 1
        && (arrays[y].type == WORD_ARRAY || arrays[y].type == TABLE_ARRAY)) {
        max = size * 4 + 3;
        type += 8;
    }
    if (data_len == 4
        && (arrays[y].type == BYTE_ARRAY || arrays[y].type == STRING_ARRAY
            || arrays[y].type == BUFFER_ARRAY)) {
        max = (size - 3) / 4;
        type += 16;
    }
    max++;
    if ((arrays[y].type == STRING_ARRAY || arrays[y].type == TABLE_ARRAY)
        && !read_flag)
        low = (arrays[y].type == TABLE_ARRAY && data_len == 1) ? 4 : 1;

    *low_out = low;
    *max_out = max;
    *type_out = type;
    *size_out = size;
    *number_out = y;
    return TRUE;
}

/* A byte or word array access. AO1 describes the array child when it is
   a leaf (so declared arrays are recognized by marker); index_op is the
   index child's operand when that is a leaf. Reads return the loaded
   value; writes take the value to store and return it. Upstream shapes:
   a plain opcode without checking, a compile-time-checked plain opcode
   for recognized arrays with constant indices, an inline bounds check
   branching to the RT__Err veneer for recognized arrays, and an RT__Ch*
   veneer call for unrecognized addresses. */
static llvm_direct_value direct_access_memory(int oc, assembly_operand AO1,
    llvm_direct_value array, llvm_direct_value index,
    const assembly_operand *index_op, llvm_direct_value value)
{
    const char *opname = (oc == aloadb_gc) ? "aloadb"
        : (oc == aload_gc) ? "aload"
        : (oc == astoreb_gc) ? "astoreb" : "astore";
    int read_flag = (oc == aloadb_gc || oc == aload_gc);
    llvm_direct_value args[3], result;
    int32 low, max, type, size, number;

    if (!array || !index || (!read_flag && !value)) return NULL;
    args[0] = array;
    args[1] = index;
    args[2] = value;

    if (!runtime_error_checking_switch || veneer_mode) {
        result = llvm_direct_glulx_op(opname, args, read_flag ? 2 : 3);
        return read_flag ? result : (result ? value : NULL);
    }

    if (AO1.marker == ARRAY_MV || AO1.marker == STATIC_ARRAY_MV) {
        int32 en = (oc == aloadb_gc) ? ABOUNDS_RTE
            : (oc == aload_gc) ? ABOUNDS_RTE + 1
            : (oc == astoreb_gc) ? ABOUNDS_RTE + 2 : ABOUNDS_RTE + 3;
        if (!direct_array_bounds(oc, AO1, &low, &max, &type, &size,
            &number)) {
            llvm_direct_reject("unknown checked array");
            return NULL;
        }
        if (index_op && is_constant_ot(index_op->type)
            && index_op->marker == 0) {
            /* Out-of-bounds constants are a compile error (upstream
               reports it); the emitted opcode is unchecked. */
            result = llvm_direct_glulx_op(opname, args, read_flag ? 2 : 3);
            return read_flag ? result : (result ? value : NULL);
        }
        {   llvm_direct_block failed = llvm_direct_new_block();
            llvm_direct_block second = llvm_direct_new_block();
            llvm_direct_block passed = llvm_direct_new_block();
            llvm_direct_block final = llvm_direct_new_block();
            llvm_direct_block failed_from, passed_from;
            llvm_direct_value comparison, err_args[5], zero;

            comparison = llvm_direct_compare(LESS_OP, index,
                llvm_direct_constant(low, 0, 0));
            llvm_direct_branch(comparison, failed, second);
            llvm_direct_bind_block(second);
            comparison = llvm_direct_compare(LESS_OP, index,
                llvm_direct_constant(max, 0, 0));
            llvm_direct_branch(comparison, passed, failed);

            llvm_direct_bind_block(failed);
            err_args[0] = llvm_direct_constant(en, 0, 0);
            err_args[1] = index;
            err_args[2] = llvm_direct_constant(size, 0, 0);
            err_args[3] = llvm_direct_constant(type, 0, 0);
            err_args[4] = llvm_direct_constant(number, 0, 0);
            if (!direct_veneer_call(RT__Err_VR, err_args, 5)) return NULL;
            zero = llvm_direct_constant(0, 0, 0);
            failed_from = llvm_direct_current_block();
            llvm_direct_jump_block(final);

            llvm_direct_bind_block(passed);
            result = llvm_direct_glulx_op(opname, args, read_flag ? 2 : 3);
            if (!result) return NULL;
            passed_from = llvm_direct_current_block();
            llvm_direct_jump_block(final);

            llvm_direct_bind_block(final);
            if (!read_flag) return value;
            return llvm_direct_phi(result, passed_from, zero, failed_from);
        }
    }

    {   int vr = (oc == aloadb_gc) ? RT__ChLDB_VR
            : (oc == aload_gc) ? RT__ChLDW_VR
            : (oc == astoreb_gc) ? RT__ChSTB_VR : RT__ChSTW_VR;
        result = direct_veneer_call(vr, args, read_flag ? 2 : 3);
        return read_flag ? result : (result ? value : NULL);
    }
}

/* The array child's operand when it is a leaf (recognizable declared
   arrays carry their backpatch marker there); an unmarked placeholder
   otherwise. */
static assembly_operand direct_array_operand(int node)
{
    assembly_operand AO;
    if (ET[node].down == -1)
        return ET[node].value;
    INITAOTV(&AO, ZEROCONSTANT_OT, 0);
    return AO;
}

/* The class-object constant for a named system object ("Class",
   "Object"), as upstream builds it for substitution and comparison. */
static llvm_direct_value direct_system_object(char *name)
{
    int ln = get_symbol_index(name);
    if (ln < 0)
        return llvm_direct_constant(0, 0, 0);
    return llvm_direct_constant(symbols[ln].value, OBJECT_MV, -1);
}

/* Does this operand need the strict object guard? Provably valid
   object constants and veneer mode skip it, as upstream does. */
static int direct_object_check_needed(const assembly_operand *leaf)
{
    if (veneer_mode) return FALSE;
    if (leaf && leaf->marker == OBJECT_MV
        && leaf->value >= 1 && leaf->value <= no_objects)
        return FALSE;
    return TRUE;
}

/* Strict-mode guard: verify the
   value is a real object (or, for the allow_classes operations, any
   object-typed value). On failure the RT__Err veneer is called and
   control jumps to failure_exit. The builder is left in the passed
   block and the object value is returned; *failed_out receives the
   failure block that jumped to failure_exit. Callers must test
   direct_object_check_needed first. */
static llvm_direct_value direct_check_object(llvm_direct_value object,
    int rte_number, int allow_classes,
    llvm_direct_block failure_exit, llvm_direct_block *failed_out)
{
    llvm_direct_block failed, passed, next;
    llvm_direct_value byte0, comparison, args[2], eargs[2];

    failed = llvm_direct_new_block();
    passed = llvm_direct_new_block();
    next = llvm_direct_new_block();
    llvm_direct_branch(object, next, failed);
    llvm_direct_bind_block(next);
    args[0] = object;
    args[1] = llvm_direct_constant(0, 0, 0);
    byte0 = llvm_direct_glulx_op("aloadb", args, 2);
    if (allow_classes) {
        comparison = llvm_direct_compare(CONDEQUALS_OP, byte0,
            llvm_direct_constant(0x70, 0, 0));
        llvm_direct_branch(comparison, passed, failed);
    }
    else {
        llvm_direct_block not_class = llvm_direct_new_block();
        llvm_direct_value parent;
        comparison = llvm_direct_compare(NOTEQUAL_OP, byte0,
            llvm_direct_constant(0x70, 0, 0));
        llvm_direct_branch(comparison, failed, not_class);
        llvm_direct_bind_block(not_class);
        args[0] = object;
        args[1] = llvm_direct_constant(GOBJFIELD_PARENT(), 0, 0);
        parent = llvm_direct_glulx_op("aload", args, 2);
        comparison = llvm_direct_compare(NOTEQUAL_OP, parent,
            direct_system_object("Class"));
        llvm_direct_branch(comparison, passed, failed);
    }
    llvm_direct_bind_block(failed);
    eargs[0] = llvm_direct_constant(rte_number, 0, 0);
    eargs[1] = object;
    (void)direct_veneer_call(RT__Err_VR, eargs, 2);
    *failed_out = llvm_direct_current_block();
    llvm_direct_jump_block(failure_exit);
    llvm_direct_bind_block(passed);
    return object;
}

/* Quantity-context form: a failed check substitutes the "Object"
   class-object, which has no parent, child or sibling. */
static llvm_direct_value direct_checked_object_value(llvm_direct_value obj,
    const assembly_operand *leaf, int rte_number, int allow_classes)
{
    llvm_direct_block join, passed_from, failed_from;
    llvm_direct_value checked, substitute;

    if (!obj) return NULL;
    if (!direct_object_check_needed(leaf)) return obj;
    /* Materialize the substitute before the check so it dominates the
       failure edge (a phi block must start with its phis). */
    substitute = direct_system_object("Object");
    join = llvm_direct_new_block();
    checked = direct_check_object(obj, rte_number, allow_classes,
        join, &failed_from);
    passed_from = llvm_direct_current_block();
    llvm_direct_jump_block(join);
    llvm_direct_bind_block(join);
    return llvm_direct_phi(checked, passed_from, substitute, failed_from);
}

/* Statement-level strict guards (objectloop).  In the quantity
   form, a failed check substitutes the childless "Object" class-object.
   AO is the parse-tree operand the value came from, so provably valid
   constants skip the guard. */
extern llvm_direct_value llvm_direct_check_object_operand(
    llvm_direct_value obj, assembly_operand AO, int rte_number)
{
    if (!llvm_direct_can_generate()) return obj;
    return direct_checked_object_value(obj,
        AO.type == EXPRESSION_OT ? NULL : &AO, rte_number, FALSE);
}

/* The branch form: report the error, then jump to the label. */
extern void llvm_direct_check_object_branch(llvm_direct_value obj,
    int rte_number, int label)
{
    llvm_direct_block fail_block, failed_from;
    if (!llvm_direct_can_generate() || !obj) return;
    fail_block = llvm_direct_source_block(label);
    if (!fail_block) return;
    (void)direct_check_object(obj, rte_number, FALSE, fail_block,
        &failed_from);
}

/* Is this HAS/HASNT child a compile-time attribute constant? */
static int direct_attr_constant(int node)
{
    return ET[node].down == -1
        && direct_constant_operand(ET[node].value)
        && ET[node].value.marker == 0;
}

/* Does this HAS/HASNT node need the branchy strict form?  Without the
   strict guards every alternative is a pure aloadbit, so the flat
   combined form in direct_expression_value is exact. */
static int direct_attribute_needs_branches(int node)
{
    int first = ET[node].down, child;
    if (!runtime_error_checking_switch || veneer_mode) return FALSE;
    if (first == -1) return TRUE;
    if (direct_object_check_needed(
        ET[first].down == -1 ? &ET[first].value : NULL)) return TRUE;
    for (child = ET[first].right; child != -1; child = ET[child].right)
        if (!direct_attr_constant(child)) return TRUE;
    return FALSE;
}

/* The branchy strict form of "x has a or b ..." / "x hasnt ...".  In
   condition form (true_block given) branches are emitted and NULL is
   returned; in value form (both blocks NULL) the 0/1 result is returned.

   Upstream tests each alternative in turn and re-runs the strict guards
   every time, so a bad operand prints one error per alternative; a
   failed guard abandons only the current alternative.  When the LAST
   alternative's guard fails, upstream's branch shape decides the whole
   condition: an invalid object yields the chain's default outcome
   (false for has, true for hasnt), while an invalid attribute number
   falls through the final branch - into the true continuation in
   condition context, but reading as false in value context. */
static llvm_direct_value direct_attribute_test_1(int node,
    llvm_direct_block true_block, llvm_direct_block false_block,
    const int *nodes, llvm_direct_value *values,
    llvm_direct_value *phi_values, llvm_direct_block *phi_blocks, int count)
{
    int is_hasnt = ET[node].operator_number == HASNT_OP;
    int cond_form = (true_block != NULL);
    int i, n_phi = 0, need_check;
    llvm_direct_block join = NULL;

    if (!direct_evaluate_children(nodes, values, count)) return NULL;
    need_check = direct_object_check_needed(
        ET[nodes[0]].down == -1 ? &ET[nodes[0]].value : NULL);
    if (!cond_form)
        join = llvm_direct_new_block();

    for (i = 1; i < count; i++) {
        int last = (i == count - 1);
        int attr_const = direct_attr_constant(nodes[i]);
        llvm_direct_value attribute, bit, r, args[2];
        llvm_direct_block next = last ? NULL : llvm_direct_new_block();
        llvm_direct_block test_from;

        if (need_check) {
            llvm_direct_block fail_to, failed_from;
            if (!last)
                fail_to = next;
            else if (cond_form)
                fail_to = is_hasnt ? true_block : false_block;
            else
                fail_to = join;
            (void)direct_check_object(values[0], HAS_RTE, TRUE,
                fail_to, &failed_from);
            if (last && !cond_form) {
                phi_values[n_phi] = llvm_direct_constant(
                    is_hasnt ? 1 : 0, 0, 0);
                phi_blocks[n_phi++] = failed_from;
            }
        }
        if (!attr_const) {
            /* A failed range check reports INVALIDATTR, then abandons
               this alternative just as the object guard does - except
               after the last alternative, where upstream falls through
               the final branch instead. */
            llvm_direct_block attr_fail = llvm_direct_new_block();
            llvm_direct_block attr_next = llvm_direct_new_block();
            llvm_direct_block attr_ok = llvm_direct_new_block();
            llvm_direct_block fail_to, failed_from;
            llvm_direct_value eargs[3], comparison;
            if (!last)
                fail_to = next;
            else if (cond_form)
                fail_to = true_block;
            else
                fail_to = join;
            comparison = llvm_direct_compare(LESS_OP, values[i],
                llvm_direct_constant(0, 0, 0));
            llvm_direct_branch(comparison, attr_fail, attr_next);
            llvm_direct_bind_block(attr_next);
            comparison = llvm_direct_compare(LESS_OP, values[i],
                llvm_direct_constant(NUM_ATTR_BYTES * 8, 0, 0));
            llvm_direct_branch(comparison, attr_ok, attr_fail);
            llvm_direct_bind_block(attr_fail);
            eargs[0] = llvm_direct_constant(19, 0, 0); /* INVALIDATTR */
            eargs[1] = values[0];
            eargs[2] = values[i];
            (void)direct_veneer_call(RT__Err_VR, eargs, 3);
            failed_from = llvm_direct_current_block();
            if (last && !cond_form) {
                phi_values[n_phi] = llvm_direct_constant(0, 0, 0);
                phi_blocks[n_phi++] = failed_from;
            }
            llvm_direct_jump_block(fail_to);
            llvm_direct_bind_block(attr_ok);
        }
        if (attr_const)
            attribute = llvm_direct_constant(
                ET[nodes[i]].value.value + 8, 0, 0);
        else
            attribute = llvm_direct_binary(PLUS_OP, values[i],
                llvm_direct_constant(8, 0, 0));
        args[0] = values[0];
        args[1] = attribute;
        bit = llvm_direct_glulx_op("aloadbit", args, 2);
        r = llvm_direct_compare(is_hasnt ? CONDEQUALS_OP : NOTEQUAL_OP,
            bit, llvm_direct_constant(0, 0, 0));
        test_from = llvm_direct_current_block();
        if (last) {
            if (cond_form)
                llvm_direct_branch(r, true_block, false_block);
            else {
                llvm_direct_jump_block(join);
                phi_values[n_phi] = r;
                phi_blocks[n_phi++] = test_from;
            }
        }
        else {
            /* A decided alternative short-circuits: set attributes end
               a has-chain true, clear ones end a hasnt-chain false. */
            if (cond_form)
                llvm_direct_branch(r, is_hasnt ? next : true_block,
                    is_hasnt ? false_block : next);
            else {
                llvm_direct_branch(r, is_hasnt ? next : join,
                    is_hasnt ? join : next);
                phi_values[n_phi] = r;
                phi_blocks[n_phi++] = test_from;
            }
            llvm_direct_bind_block(next);
        }
    }
    if (cond_form)
        return NULL;
    llvm_direct_bind_block(join);
    return llvm_direct_phi_list(phi_values, phi_blocks, n_phi);
}

static llvm_direct_value direct_attribute_test(int node,
    llvm_direct_block true_block, llvm_direct_block false_block)
{
    int *nodes;
    llvm_direct_value *values, *phi_values, result;
    llvm_direct_block *phi_blocks;
    int count;

    count = direct_collect_children(ET[node].down, &nodes);
    if (count < 2) {
        llvm_direct_reject("invalid attribute test");
        free(nodes);
        return NULL;
    }
    /* Each alternative contributes at most three phi edges in value
       form (object-check failure, attribute-range failure, the test
       itself). */
    values = malloc((size_t)count * sizeof(*values));
    phi_values = malloc((size_t)(3 * count) * sizeof(*phi_values));
    phi_blocks = malloc((size_t)(3 * count) * sizeof(*phi_blocks));
    if (!values || !phi_values || !phi_blocks)
        fatalerror("Out of memory evaluating direct attribute test");
    result = direct_attribute_test_1(node, true_block, false_block,
        nodes, values, phi_values, phi_blocks, count);
    free(nodes);
    free(values);
    free(phi_values);
    free(phi_blocks);
    return result;
}

static llvm_direct_value *direct_switch_values;
static int direct_switch_depth, direct_switch_cap;

extern void llvm_direct_expression_reset(void)
{
    direct_switch_depth = 0;
}

static llvm_direct_value direct_expression_value(int node)
{
    int first, second;
    llvm_direct_value left, right, value;

    if (node < 0) {
        llvm_direct_reject("invalid expression tree");
        return NULL;
    }
    first = ET[node].down;
    if (first == -1)
        return direct_operand_value(ET[node].value);

    if (ET[node].operator_number == SETEQUALS_OP) {
        second = ET[first].right;
        if (ET[first].down != -1 || second < 0 || ET[second].right != -1) {
            llvm_direct_reject("unsupported assignment expression");
            return NULL;
        }
        value = direct_expression_value(second);
        if (!value) return NULL;
        return direct_store_operand(ET[first].value, value);
    }

    second = ET[first].right;
    switch (ET[node].operator_number) {
    case LOGAND_OP:
    case LOGOR_OP:
        if (second < 0 || ET[second].right != -1) {
            llvm_direct_reject("invalid logical expression");
            return NULL;
        }
        {   llvm_direct_block true_block = llvm_direct_new_block();
            llvm_direct_block false_block = llvm_direct_new_block();
            llvm_direct_block join_block = llvm_direct_new_block();
            llvm_direct_block true_from, false_from;
            llvm_direct_value true_value, false_value;

            direct_expression_condition(node, true_block, false_block,
                FALSE);
            llvm_direct_bind_block(true_block);
            true_value = llvm_direct_constant(1, 0, 0);
            true_from = llvm_direct_current_block();
            llvm_direct_jump_block(join_block);
            llvm_direct_bind_block(false_block);
            false_value = llvm_direct_constant(0, 0, 0);
            false_from = llvm_direct_current_block();
            llvm_direct_jump_block(join_block);
            llvm_direct_bind_block(join_block);
            return llvm_direct_phi(true_value, true_from,
                false_value, false_from);
        }

    case COMMA_OP:
        if (second < 0 || ET[second].right != -1) {
            llvm_direct_reject("invalid comma expression");
            return NULL;
        }
        (void)direct_expression_value(first);
        return direct_expression_value(second);

    case PUSH_OP:
        /* The parser wraps stack-passed call arguments in an explicit
           push; the value itself is all direct IR needs. */
        if (second != -1) {
            llvm_direct_reject("invalid push expression");
            return NULL;
        }
        return direct_expression_value(first);

    case UNARY_MINUS_OP:
    case ARTNOT_OP:
        if (second != -1) {
            llvm_direct_reject("invalid unary expression");
            return NULL;
        }
        return llvm_direct_unary(ET[node].operator_number,
            direct_expression_value(first));

    case INC_OP:
    case POST_INC_OP:
    case DEC_OP:
    case POST_DEC_OP:
        if (second != -1 || ET[first].down != -1) {
            llvm_direct_reject("unsupported increment destination");
            return NULL;
        }
        left = direct_operand_value(ET[first].value);
        right = llvm_direct_constant(1, 0, 0);
        value = llvm_direct_binary(
            ET[node].operator_number == INC_OP
                || ET[node].operator_number == POST_INC_OP
                ? PLUS_OP : MINUS_OP,
            left, right);
        if (!direct_store_operand(ET[first].value, value))
            return NULL;
        return ET[node].operator_number == POST_INC_OP
            || ET[node].operator_number == POST_DEC_OP ? left : value;

    case ZERO_OP:
    case NONZERO_OP:
        if (second != -1) {
            llvm_direct_reject("invalid zero comparison");
            return NULL;
        }
        left = direct_expression_value(first);
        right = llvm_direct_constant(0, 0, 0);
        return llvm_direct_compare(ET[node].operator_number == ZERO_OP
            ? CONDEQUALS_OP : NOTEQUAL_OP, left, right);

    case CONDEQUALS_OP:
    case NOTEQUAL_OP:
    case GE_OP:
    case GREATER_OP:
    case LE_OP:
    case LESS_OP:
        if (second < 0) {
            llvm_direct_reject("invalid comparison arity");
            return NULL;
        }
        {   int count = 0, child, i, pass;
            llvm_direct_value *values;
            for (child = first; child != -1; child = ET[child].right)
                count++;
            values = malloc((size_t)count * sizeof(*values));
            if (!values)
                fatalerror("Out of memory creating direct comparison");
            /* Subtree code right to left, then leaf variable reads,
               which upstream makes at the comparison instruction. */
            for (pass = 0; pass < 2; pass++)
                for (i = pass ? 0 : count - 1;
                     pass ? i < count : i >= 0;
                     pass ? i++ : i--) {
                    int position = 0;
                    child = first;
                    while (position++ < i)
                        child = ET[child].right;
                    if ((ET[child].down == -1) == pass)
                        values[i] = pass
                            ? direct_operand_value(ET[child].value)
                            : direct_expression_value(child);
                }
            value = llvm_direct_compare(ET[node].operator_number,
                values[0], values[1]);
            for (i = 2; i < count; i++) {
                right = llvm_direct_compare(ET[node].operator_number,
                    values[0], values[i]);
                value = llvm_direct_binary(
                    ET[node].operator_number == NOTEQUAL_OP
                        || ET[node].operator_number == GE_OP
                        || ET[node].operator_number == LE_OP
                        ? ARTAND_OP : ARTOR_OP,
                    value, right);
            }
            free(values);
            return value;
        }

    case PLUS_OP:
    case MINUS_OP:
    case TIMES_OP:
    case ARTAND_OP:
    case ARTOR_OP:
    case DIVIDE_OP:
    case REMAINDER_OP:
        if (second < 0 || ET[second].right != -1) {
            llvm_direct_reject("invalid binary expression");
            return NULL;
        }
        /* Match upstream's evaluation order: subtree code runs right to
           left, but leaf variable operands are read by the emitted
           instruction itself, after all subtree code. */
        right = NULL;
        left = NULL;
        if (ET[second].down != -1) right = direct_expression_value(second);
        if (ET[first].down != -1) left = direct_expression_value(first);
        if (ET[first].down == -1)
            left = direct_operand_value(ET[first].value);
        if (ET[second].down == -1)
            right = direct_operand_value(ET[second].value);
        if (ET[node].operator_number == DIVIDE_OP
            || ET[node].operator_number == REMAINDER_OP) {
            int check_zero = runtime_error_checking_switch && !veneer_mode
                && !(ET[second].down == -1
                    && direct_constant_operand(ET[second].value)
                    && ET[second].value.marker == 0
                    && ET[second].value.value != 0);
            return llvm_direct_division(ET[node].operator_number,
                left, right, check_zero);
        }
        return llvm_direct_binary(ET[node].operator_number, left, right);

    case ARROW_OP:
    case DARROW_OP:
        {   int nodes[2];
            llvm_direct_value values[2];
            int oc = (ET[node].operator_number == ARROW_OP)
                ? aloadb_gc : aload_gc;
            if (!direct_collect_exactly(first, nodes, 2)) {
                llvm_direct_reject("invalid array read");
                return NULL;
            }
            if (!direct_evaluate_children(nodes, values, 2)) return NULL;
            return direct_access_memory(oc, direct_array_operand(nodes[0]),
                values[0], values[1],
                ET[nodes[1]].down == -1 ? &ET[nodes[1]].value : NULL, NULL);
        }

    case ARROW_SETEQUALS_OP:
    case DARROW_SETEQUALS_OP:
        {   int nodes[3];
            llvm_direct_value values[3];
            int oc = (ET[node].operator_number == ARROW_SETEQUALS_OP)
                ? astoreb_gc : astore_gc;
            if (!direct_collect_exactly(first, nodes, 3)) {
                llvm_direct_reject("invalid array assignment");
                return NULL;
            }
            if (!direct_evaluate_children(nodes, values, 3)) return NULL;
            return direct_access_memory(oc, direct_array_operand(nodes[0]),
                values[0], values[1],
                ET[nodes[1]].down == -1 ? &ET[nodes[1]].value : NULL,
                values[2]);
        }

    case ARROW_INC_OP:
    case ARROW_DEC_OP:
    case ARROW_POST_INC_OP:
    case ARROW_POST_DEC_OP:
    case DARROW_INC_OP:
    case DARROW_DEC_OP:
    case DARROW_POST_INC_OP:
    case DARROW_POST_DEC_OP:
        {   int nodes[2];
            llvm_direct_value values[2], old, adjusted;
            int opnum = ET[node].operator_number;
            int is_byte = (opnum == ARROW_INC_OP || opnum == ARROW_DEC_OP
                || opnum == ARROW_POST_INC_OP || opnum == ARROW_POST_DEC_OP);
            int is_inc = (opnum == ARROW_INC_OP || opnum == ARROW_POST_INC_OP
                || opnum == DARROW_INC_OP || opnum == DARROW_POST_INC_OP);
            int is_post = (opnum == ARROW_POST_INC_OP
                || opnum == ARROW_POST_DEC_OP || opnum == DARROW_POST_INC_OP
                || opnum == DARROW_POST_DEC_OP);
            assembly_operand unmarked;
            if (!direct_collect_exactly(first, nodes, 2)) {
                llvm_direct_reject("invalid array update");
                return NULL;
            }
            if (!direct_evaluate_children(nodes, values, 2)) return NULL;
            /* Upstream funnels these through temporaries, so the array is
               never recognized and strict mode uses the RT__Ch veneers. */
            INITAOTV(&unmarked, ZEROCONSTANT_OT, 0);
            old = direct_access_memory(is_byte ? aloadb_gc : aload_gc,
                unmarked, values[0], values[1], NULL, NULL);
            if (!old) return NULL;
            adjusted = llvm_direct_binary(is_inc ? PLUS_OP : MINUS_OP,
                old, llvm_direct_constant(1, 0, 0));
            if (!direct_access_memory(is_byte ? astoreb_gc : astore_gc,
                unmarked, values[0], values[1], NULL, adjusted))
                return NULL;
            return is_post ? old : adjusted;
        }

    case HAS_OP:
    case HASNT_OP:
        {   int *nodes;
            llvm_direct_value *values;
            llvm_direct_value attribute, bit, r, result, args[2];
            int is_hasnt = ET[node].operator_number == HASNT_OP;
            int count, i;

            if (direct_attribute_needs_branches(node))
                return direct_attribute_test(node, NULL, NULL);

            /* No strict guards are needed, so every alternative is a
               pure aloadbit: evaluate them all and combine, like the
               comparison or-lists above. */
            count = direct_collect_children(first, &nodes);
            if (count < 2) {
                llvm_direct_reject("invalid attribute test");
                free(nodes);
                return NULL;
            }
            values = malloc((size_t)count * sizeof(*values));
            if (!values)
                fatalerror("Out of memory evaluating direct attribute test");
            if (!direct_evaluate_children(nodes, values, count)) {
                free(nodes);
                free(values);
                return NULL;
            }
            result = NULL;
            for (i = 1; i < count; i++) {
                if (direct_attr_constant(nodes[i]))
                    attribute = llvm_direct_constant(
                        ET[nodes[i]].value.value + 8, 0, 0);
                else
                    attribute = llvm_direct_binary(PLUS_OP, values[i],
                        llvm_direct_constant(8, 0, 0));
                args[0] = values[0];
                args[1] = attribute;
                bit = llvm_direct_glulx_op("aloadbit", args, 2);
                r = llvm_direct_compare(
                    is_hasnt ? CONDEQUALS_OP : NOTEQUAL_OP,
                    bit, llvm_direct_constant(0, 0, 0));
                result = result == NULL ? r : llvm_direct_binary(
                    is_hasnt ? ARTAND_OP : ARTOR_OP, result, r);
            }
            free(nodes);
            free(values);
            return result;
        }

    case IN_OP:
    case NOTIN_OP:
        {   int *nodes;
            llvm_direct_value *values;
            llvm_direct_value parent, args[2], result, r;
            int is_notin = ET[node].operator_number == NOTIN_OP;
            int strict = runtime_error_checking_switch && !veneer_mode;
            llvm_direct_block false_block, join, result_from;
            int need_check, count, i;

            count = direct_collect_children(first, &nodes);
            if (count < 2) {
                llvm_direct_reject("invalid containment test");
                free(nodes);
                return NULL;
            }
            values = malloc((size_t)count * sizeof(*values));
            if (!values)
                fatalerror("Out of memory evaluating direct containment");
            if (!direct_evaluate_children(nodes, values, count)) {
                free(nodes);
                free(values);
                return NULL;
            }
            need_check = strict && direct_object_check_needed(
                ET[nodes[0]].down == -1 ? &ET[nodes[0]].value : NULL);
            free(nodes);
            if (need_check) {
                llvm_direct_block failed_from;
                false_block = llvm_direct_new_block();
                join = llvm_direct_new_block();
                values[0] = direct_check_object(values[0], IN_RTE,
                    TRUE, false_block, &failed_from);
            }
            args[0] = values[0];
            args[1] = llvm_direct_constant(GOBJFIELD_PARENT(), 0, 0);
            parent = llvm_direct_glulx_op("aload", args, 2);
            /* An or-list matches any alternative for "in" and none of
               them for "notin", combined flat like the comparison
               or-lists: the parent read is pure, so one load serves
               every alternative. */
            result = NULL;
            for (i = 1; i < count; i++) {
                r = llvm_direct_compare(
                    is_notin ? NOTEQUAL_OP : CONDEQUALS_OP,
                    parent, values[i]);
                result = result == NULL ? r : llvm_direct_binary(
                    is_notin ? ARTAND_OP : ARTOR_OP, result, r);
            }
            free(values);
            if (!need_check) return result;
            result_from = llvm_direct_current_block();
            llvm_direct_jump_block(join);
            llvm_direct_bind_block(false_block);
            llvm_direct_jump_block(join);
            llvm_direct_bind_block(join);
            return llvm_direct_phi(result, result_from,
                llvm_direct_constant(0, 0, 0), false_block);
        }

    case OFCLASS_OP:
    case NOTOFCLASS_OP:
    case PROVIDES_OP:
    case NOTPROVIDES_OP:
        {   int *nodes;
            llvm_direct_value *values, *results, args[2], result;
            llvm_direct_block *from, next, join = NULL;
            int opnum = ET[node].operator_number;
            int positive = (opnum == OFCLASS_OP || opnum == PROVIDES_OP);
            int vr = (opnum == OFCLASS_OP || opnum == NOTOFCLASS_OP)
                ? OC__Cl_VR : OP__Pr_VR;
            int count = direct_collect_children(first, &nodes), i;
            if (count < 2) {
                llvm_direct_reject("invalid class test");
                free(nodes);
                return NULL;
            }
            values = malloc((size_t)count * sizeof(*values));
            results = malloc((size_t)count * sizeof(*results));
            from = malloc((size_t)count * sizeof(*from));
            if (!values || !results || !from)
                fatalerror("Out of memory evaluating direct class test");
            result = NULL;
            if (direct_evaluate_children(nodes, values, count)) {
                /* Try the alternatives of an or-list in turn, stopping at
                   the first that matches. */
                if (count > 2) join = llvm_direct_new_block();
                args[0] = values[0];
                for (i = 1; i < count; i++) {
                    args[1] = values[i];
                    result = direct_veneer_call(vr, args, 2);
                    if (!join) break;
                    results[i-1] = result;
                    from[i-1] = llvm_direct_current_block();
                    if (i == count - 1) {
                        llvm_direct_jump_block(join);
                        break;
                    }
                    next = llvm_direct_new_block();
                    llvm_direct_branch(result, join, next);
                    llvm_direct_bind_block(next);
                }
                if (join) {
                    llvm_direct_bind_block(join);
                    result = llvm_direct_phi_list(results, from, count - 1);
                }
            }
            free(nodes); free(values); free(results); free(from);
            if (!result) return NULL;
            return llvm_direct_compare(
                positive ? NOTEQUAL_OP : CONDEQUALS_OP,
                result, llvm_direct_constant(0, 0, 0));
        }

    case PROPERTY_OP:
    case MESSAGE_OP:
    case MPROP_ADD_OP:
    case PROP_ADD_OP:
    case MPROP_NUM_OP:
    case PROP_NUM_OP:
    case SUPERCLASS_OP:
    case MESSAGE_INC_OP:
    case PROPERTY_INC_OP:
    case MESSAGE_DEC_OP:
    case PROPERTY_DEC_OP:
    case MESSAGE_POST_INC_OP:
    case PROPERTY_POST_INC_OP:
    case MESSAGE_POST_DEC_OP:
    case PROPERTY_POST_DEC_OP:
        {   int nodes[2];
            llvm_direct_value values[2];
            int vr;
            switch (ET[node].operator_number) {
            case PROPERTY_OP: case MESSAGE_OP: vr = RV__Pr_VR; break;
            case MPROP_ADD_OP: case PROP_ADD_OP: vr = RA__Pr_VR; break;
            case MPROP_NUM_OP: case PROP_NUM_OP: vr = RL__Pr_VR; break;
            case SUPERCLASS_OP: vr = RA__Sc_VR; break;
            case MESSAGE_INC_OP: case PROPERTY_INC_OP:
                vr = IB__Pr_VR; break;
            case MESSAGE_DEC_OP: case PROPERTY_DEC_OP:
                vr = DB__Pr_VR; break;
            case MESSAGE_POST_INC_OP: case PROPERTY_POST_INC_OP:
                vr = IA__Pr_VR; break;
            default:
                vr = DA__Pr_VR; break;
            }
            if (!direct_collect_exactly(first, nodes, 2)) {
                llvm_direct_reject("invalid property expression");
                return NULL;
            }
            if (!direct_evaluate_children(nodes, values, 2)) return NULL;
            return direct_veneer_call(vr, values, 2);
        }

    case PROPERTY_SETEQUALS_OP:
    case MESSAGE_SETEQUALS_OP:
        {   int nodes[3];
            llvm_direct_value values[3];
            int vr = (runtime_error_checking_switch && !veneer_mode)
                ? RT__ChPS_VR : WV__Pr_VR;
            if (!direct_collect_exactly(first, nodes, 3)) {
                llvm_direct_reject("invalid property assignment");
                return NULL;
            }
            if (!direct_evaluate_children(nodes, values, 3)) return NULL;
            return direct_veneer_call(vr, values, 3);
        }

    case PROP_CALL_OP:
    case MESSAGE_CALL_OP:
        {   int *nodes;
            llvm_direct_value *values, result;
            int count = direct_collect_children(first, &nodes);
            if (count < 2) {
                llvm_direct_reject("invalid property call");
                free(nodes);
                return NULL;
            }
            values = malloc((size_t)count * sizeof(*values));
            if (!values)
                fatalerror("Out of memory evaluating direct property call");
            if (!direct_evaluate_children(nodes, values, count)) {
                free(nodes);
                free(values);
                return NULL;
            }
            result = direct_veneer_call(CA__Pr_VR, values, count);
            free(nodes);
            free(values);
            return result;
        }

    case FCALL_OP:
        return direct_function_call(node);

    default:
        llvm_direct_reject("unsupported expression operator");
        return NULL;
    }
}

/* branch_on_true names the side upstream's generation branches to at
   this position in the tree (the other side is its fallthrough); it
   decides how the parser-state model mirrors upstream's constant folds.
   The left child of && branches on false, of || on true; the right
   child inherits the parent's polarity. */
static void direct_expression_condition(int node, llvm_direct_block true_block,
    llvm_direct_block false_block, int branch_on_true)
{
    int first, second;
    llvm_direct_block next;
    llvm_direct_value value;

    if (node < 0) {
        llvm_direct_reject("invalid condition tree");
        return;
    }
    first = ET[node].down;
    if (first != -1 && (ET[node].operator_number == LOGAND_OP
        || ET[node].operator_number == LOGOR_OP)) {
        second = ET[first].right;
        if (second < 0 || ET[second].right != -1) {
            llvm_direct_reject("invalid logical condition");
            return;
        }
        next = llvm_direct_new_block();
        if (ET[node].operator_number == LOGAND_OP)
            direct_expression_condition(first, next, false_block, FALSE);
        else
            direct_expression_condition(first, true_block, next, TRUE);
        /* "... && 0 && ...": by convention, not worth a warning. */
        if (execution_never_reaches_here)
            execution_never_reaches_here |= EXECSTATE_NOWARN;
        llvm_direct_bind_block(next);
        direct_expression_condition(second, true_block, false_block,
            branch_on_true);
        return;
    }
    if ((ET[node].operator_number == HAS_OP
        || ET[node].operator_number == HASNT_OP)
        && direct_attribute_needs_branches(node)) {
        (void)direct_attribute_test(node, true_block, false_block);
        return;
    }
    /* A bare value in condition context arrives wrapped in
       NONZERO_OP ("expression used as condition"; ZERO_OP when
       negated). Upstream emits jz/jnz of the child, which
       upstream folds for a plain constant -- look through
       the wrapper so the parser-state model can mirror the fold. */
    {   const assembly_operand *leaf = NULL;
        int negated = FALSE;
        if (ET[node].down == -1)
            leaf = &ET[node].value;
        else if ((ET[node].operator_number == ZERO_OP
                || ET[node].operator_number == NONZERO_OP)
            && ET[ET[node].down].down == -1
            && ET[ET[node].down].right == -1) {
            leaf = &ET[ET[node].down].value;
            negated = (ET[node].operator_number == ZERO_OP);
        }
        value = direct_expression_value(node);
        if (value)
            llvm_direct_branch_leaf(leaf, value, true_block, false_block,
                branch_on_true, negated);
    }
}

extern void llvm_direct_return_expression(assembly_operand AO)
{
    llvm_direct_value value;
    if (!llvm_direct_can_generate()) return;
    if (AO.type == EXPRESSION_OT)
        value = direct_expression_value(AO.value);
    else
        value = direct_operand_value(AO);
    if (value)
        llvm_direct_return_value(value);
}

/* A quantity-context expression evaluated for a statement (print items,
   give/move/remove operands...). Must run before code_generate consumes
   the tree. NULL when direct generation is inactive or has rejected. */
extern llvm_direct_value llvm_direct_quantity(assembly_operand AO)
{
    if (!llvm_direct_can_generate()) return NULL;
    if (AO.type == EXPRESSION_OT)
        return direct_expression_value(AO.value);
    return direct_operand_value(AO);
}

extern void llvm_direct_expression_statement(assembly_operand AO)
{
    if (!llvm_direct_can_generate()) return;
    if (AO.type != EXPRESSION_OT) {
        llvm_direct_reject("unsupported expression statement");
        return;
    }
    (void)direct_expression_value(AO.value);
}

extern void llvm_direct_condition_expression(assembly_operand AO, int label)
{
    llvm_direct_block branch_block, fallthrough_block;
    llvm_direct_block true_block, false_block;

    if (!llvm_direct_can_generate()) return;
    llvm_direct_note_control_flow();
    fallthrough_block = llvm_direct_new_block();
    if (label == -3 || label == -4) {
        branch_block = llvm_direct_new_block();
        true_block = branch_block;
        false_block = fallthrough_block;
    }
    else {
        branch_block = llvm_direct_source_block(label);
        true_block = fallthrough_block;
        false_block = branch_block;
    }
    if (AO.type == EXPRESSION_OT)
        direct_expression_condition(AO.value, true_block, false_block,
            label == -3 || label == -4);
    else {
        llvm_direct_value value = direct_operand_value(AO);
        if (value)
            llvm_direct_branch_leaf(&AO, value, true_block, false_block,
                label == -3 || label == -4, FALSE);
    }
    if (label == -3 || label == -4) {
        llvm_direct_bind_block(branch_block);
        llvm_direct_return_constant(label == -4 ? 1 : 0);
    }
    llvm_direct_bind_block(fallthrough_block);
}

extern void llvm_direct_switch_begin(assembly_operand AO)
{
    llvm_direct_value value;
    llvm_direct_note_control_flow();
    if (direct_switch_depth >= direct_switch_cap) {
        int nc = direct_switch_cap ? direct_switch_cap * 2 : 32;
        llvm_direct_value *n = realloc(direct_switch_values,
            (size_t)nc * sizeof(*n));
        if (!n)
            fatalerror("Out of memory growing direct switch stack");
        direct_switch_values = n;
        direct_switch_cap = nc;
    }
    value = NULL;
    if (llvm_direct_can_generate())
        value = AO.type == EXPRESSION_OT
            ? direct_expression_value(AO.value) : direct_operand_value(AO);
    direct_switch_values[direct_switch_depth++] = value;
}

extern void llvm_direct_switch_case(int label,
    const assembly_operand *values, const int *types, int count)
{
    llvm_direct_value selector;
    llvm_direct_block match, mismatch, next, low_match;
    int i;

    if (direct_switch_depth <= 0) {
        return;
    }
    selector = direct_switch_values[direct_switch_depth - 1];
    if (!selector) return;
    match = llvm_direct_new_block();
    mismatch = llvm_direct_source_block(label);
    for (i = 0; i < count; i++) {
        llvm_direct_value constant, comparison;
        int is_range = types[i] == 3 && i + 1 < count;
        next = (i + (is_range ? 2 : 1) == count)
            ? mismatch : llvm_direct_new_block();
        constant = direct_operand_value(values[i]);
        if (is_range) {
            comparison = llvm_direct_compare(GE_OP, selector, constant);
            low_match = llvm_direct_new_block();
            llvm_direct_branch(comparison, low_match, next);
            llvm_direct_bind_block(low_match);
            constant = direct_operand_value(values[++i]);
            comparison = llvm_direct_compare(LE_OP, selector, constant);
            llvm_direct_branch(comparison, match, next);
        }
        else {
            comparison = llvm_direct_compare(CONDEQUALS_OP,
                selector, constant);
            llvm_direct_branch(comparison, match, next);
        }
        if (next != mismatch)
            llvm_direct_bind_block(next);
    }
    llvm_direct_bind_block(match);
}

extern void llvm_direct_switch_end(void)
{
    if (direct_switch_depth > 0)
        direct_switch_values[--direct_switch_depth] = NULL;
}

/* Finish with an expression the parser has read: issue its diagnostics, and
   in CONDITION_CONTEXT also generate code for it. (In the other contexts the
   caller has already had the code generated, by llvm_direct_quantity() or
   similar.)

   If CONDITION_CONTEXT, the code branches to label number "label" if the
   condition is false. (Except that if label is -3 or -4 (internal codes for
   rfalse and rtrue rather than branch) then this is for branching when the
   condition is true.  This is used for optimising code generation for "if"
   statements.)

   The return value is AO itself if it is a constant or variable, or otherwise
   stack_pointer, standing for any computed value. */
assembly_operand code_generate(assembly_operand AO, int context, int label)
{
    vivc_flag = FALSE;

    if (expr_trace_level >= 2 && AO.type == EXPRESSION_OT)
    {   printf("Raw parse tree:\n"); show_tree(&AO, FALSE);
    }

    if (context == CONDITION_CONTEXT)
        llvm_direct_condition_expression(AO, label);

    if (AO.type != EXPRESSION_OT)
    {   if (context == VOID_CONTEXT)
            value_in_void_context(AO);
        else if (context == CONDITION_CONTEXT)
        {   /* No warning about a constant which means never branching. */
            int branch_if_true = (label < -2);
            if (!(is_constant_ot(AO.type) && AO.marker == 0
                    && (AO.value != 0) != branch_if_true))
                asm_parser_warn_unreachable();
        }
        return AO;
    }

    if (expr_trace_level >= 1)
    {   printf("Code generation for expression in ");
        switch(context)
        {   case VOID_CONTEXT: printf("void"); break;
            case CONDITION_CONTEXT: printf("condition"); break;
            case QUANTITY_CONTEXT: printf("quantity"); break;
            default: printf("* ILLEGAL *"); break;
        }
        printf(" context with annotated tree:\n");
        show_tree(&AO, TRUE);
    }

    asm_parser_warn_unreachable();
    diagnose_code_from(AO.value, (context==VOID_CONTEXT));
    return stack_pointer;
}

/* ========================================================================= */
/*   Data structure management routines                                      */
/* ------------------------------------------------------------------------- */

extern void init_expressc_vars(void)
{   make_operands();
}

extern void expressc_begin_pass(void)
{
}

extern void expressc_allocate_arrays(void)
{
}

extern void expressc_free_arrays(void)
{
}

/* ========================================================================= */
