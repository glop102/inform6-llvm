/* ------------------------------------------------------------------------- */
/*   "options" : Compiler options and memory settings                        */
/*                                                                           */
/*   Part of Inform 6.45                                                     */
/*   copyright (c) Graham Nelson 1993 - 2025                                 */
/*                                                                           */
/* ------------------------------------------------------------------------- */

#include "header.h"

/* Is this option live? */
enum optionuse {
    OPTUSE_LIVE        = 0,
    OPTUSE_ZCODE       = 1,  /* Z-machine option, accepted but ignored */
    OPTUSE_OBSOLETE_I5 = 5,  /* obsolete Inform 5 option */
    OPTUSE_OBSOLETE_I6 = 6,  /* obsolete Inform 6 option */
};

/* What are the requirements for this option's value?
   (Note that, at present, no option can have a negative value.)
*/
enum optionlimit {
    OPTLIM_ANY         = 0,  /* any non-negative value */
    OPTLIM_TOMAX       = 1,  /* zero to N inclusive */
    OPTLIM_MUL256      = 2,  /* any, round up to a multiple of 256 */
};

/* A limit is one of the OPTLIM_* constants combined with a value N.
   (The value is only needed for TOMAX).
*/
typedef struct optionlimit_s {
    enum optionlimit limittype;
    int32 maxval;
} optionlimitt;

/* An option's current value. */
#define OPTVAL(i) (alloptions[i].val)

/* The main option structure. The alloptions[] array is a list of these,
   one per option that the compiler uses.
*/
typedef struct optiont_s {
    char *name;
    char *desc;
    enum optionuse use;
    optionlimitt limit;
    int32 val;
    int precedence;
} optiont;

/* Our catalog of options. */
static optiont alloptions[] = {
    {
        "MAX_ABBREVS",
        "\
  MAX_ABBREVS is the maximum number of abbreviations which the -u switch \n\
  will suggest.  There is no limit on declared abbreviations.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 96 },
        64,
    },
    {
        "NUM_ATTR_BYTES",
        "\
  NUM_ATTR_BYTES is the space used to store attribute flags. Each byte \n\
  stores eight attributes. It can be any number which is a multiple of \n\
  four, plus three.\n",
        OPTUSE_LIVE,
        /* We could have a special OPTLIM_3MOD4 here, but we don't.
           We'll fix up the value at set_compile_variables() time. */
        { OPTLIM_ANY },
        7,
    },
    {
        "DICT_WORD_SIZE",
        "\
  DICT_WORD_SIZE is the number of characters in a dictionary word. It \n\
  can be any number.\n",
        OPTUSE_LIVE,
        { OPTLIM_ANY },
        9,
    },
    {
        "DICT_CHAR_SIZE",
        "\
  DICT_CHAR_SIZE is the byte size of one character in the dictionary. \n\
  It can be either 1 (the default) or 4 (to enable full Unicode \n\
  input.)\n",
        OPTUSE_LIVE,
        /* We could have a special OPTLIM_1OR4 here, but we don't. If the
           user selects 0/2/3, we'll fix it at set_compile_variables()
           time. */
        { OPTLIM_TOMAX, 4 },
        1,
    },
    {
        "GRAMMAR_VERSION",
        "\
  GRAMMAR_VERSION defines the table format for the verb grammar. 2 is \n\
  the Inform standard. 1 is an older version based on Infocom's format. \n\
  Only version 2 is supported.\n",
        OPTUSE_LIVE,
        { OPTLIM_ANY }, /* limited in set_grammar_version() */
        2,
    },
    {
        "GRAMMAR_META_FLAG",
        "\
  GRAMMAR_META_FLAG indicates actions which have the 'meta' flag by \n\
  ensure that their values are <= #largest_meta_action. This allows \n\
  individual actions to be marked 'meta', rather than relying on dict \n\
  word flags.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        0,
    },
    {
        "MAX_DYNAMIC_STRINGS",
        "\
  MAX_DYNAMIC_STRINGS is the maximum number of string substitution variables \n\
  (\"@00\" or \"@(0)\").\n",
        OPTUSE_LIVE,
        { OPTLIM_ANY },
        100,
    },
    {
        "HASH_TAB_SIZE",
        "\
  HASH_TAB_SIZE is the size of the hash tables used for the heaviest \n\
  symbols banks.\n",
        OPTUSE_LIVE,
        { OPTLIM_ANY },
        512,
    },
    {
        "INDIV_PROP_START",
        "\
  Properties 1 to INDIV_PROP_START-1 are common properties; individual \n\
  properties are numbered INDIV_PROP_START and up.\n",
        OPTUSE_LIVE,
        { OPTLIM_ANY },
        256,
    },
    {
        "MEMORY_MAP_EXTENSION",
        "\
  MEMORY_MAP_EXTENSION is the number of bytes (all zeroes) to map into \n\
  memory after the game file. (Glulx only)\n",
        OPTUSE_LIVE,
        { OPTLIM_MUL256 },
        0,
    },
    {
        "GLULX_OBJECT_EXT_BYTES",
        "\
  GLULX_OBJECT_EXT_BYTES is an amount of additional space to add to each \n\
  object record. It is initialized to zero bytes, and the game is free to \n\
  use it as desired.\n",
        OPTUSE_LIVE,
        { OPTLIM_ANY },
        0,
    },
    {
        "MAX_STACK_SIZE",
        "\
  MAX_STACK_SIZE is the maximum size (in bytes) of the interpreter stack \n\
  during gameplay. (Glulx only)\n",
        OPTUSE_LIVE,
        { OPTLIM_MUL256 },
        /* We estimate the default Glulx stack size at 4096. That's about
           enough for 90 nested function calls with 8 locals each -- the
           same capacity as the Z-Spec's suggestion for Z-machine stack
           size. Note that Inform 7 wants more stack; I7-generated code
           sets MAX_STACK_SIZE to 65536 by default. */
        4096,
    },
    {
        "TRANSCRIPT_FORMAT",
        "\
  TRANSCRIPT_FORMAT, if set to 1, adjusts the gametext.txt transcript for \n\
  easier machine processing; each line will be prefixed by its context.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        0,
    },
    {
        "WARN_UNUSED_ROUTINES",
        "\
  WARN_UNUSED_ROUTINES, if set to 2, will display a warning for each \n\
  routine in the game file which is never called. (This includes \n\
  routines called only from uncalled routines, etc.) If set to 1, will warn \n\
  only about functions in game code, not in the system library.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 2 },
        0,
    },
    {
        "OMIT_UNUSED_ROUTINES",
        "\
  OMIT_UNUSED_ROUTINES, if set to 1, will avoid compiling unused routines \n\
  into the game file.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        0,
    },
    {
        "STRIP_UNREACHABLE_LABELS",
        "\
  STRIP_UNREACHABLE_LABELS, if set to 1, will skip labels in unreachable \n\
  statements. Jumping to a skipped label is an error. If 0, all labels \n\
  will be compiled, at the cost of less optimized code. The default is 1.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        1,
    },
    {
        "OMIT_SYMBOL_TABLE",
        "\
  OMIT_SYMBOL_TABLE, if set to 1, will skip compiling debug symbol names \n\
  into the game file.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        0,
    },
    {
        "DICT_IMPLICIT_SINGULAR",
        "\
  DICT_IMPLICIT_SINGULAR, if set to 1, will cause dict words in noun \n\
  context to have the '//s' flag if the '//p' flag is not set.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        0,
    },
    {
        "DICT_TRUNCATE_FLAG",
        "\
  DICT_TRUNCATE_FLAG, if set to 1, will set bit 6 of a dict word if the \n\
  word is truncated (extends beyond DICT_WORD_SIZE). If 0, bit 6 will be \n\
  set for verbs (legacy behavior). \n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        0,
    },
    {
        "LONG_DICT_FLAG_BUG",
        "\
  LONG_DICT_FLAG_BUG, if set to 0, will fix the old bug which ignores \n\
  the '//p' flag in long dictionary words. If 1, the buggy behavior is \n\
  retained.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        1,
    },
    {
        "SERIAL",
        "\
  SERIAL, if set, will be used as the six digit serial number written into \n\
  the header of the output file.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 999999 },
        0,
    },
    {
        "LLVM",
        "\
  LLVM routes routine code generation through LLVM IR so that LLVM's \n\
  optimization passes can be applied before bytecode is emitted (Glulx \n\
  only). Zero compiles classically; one (the default) generates LLVM IR \n\
  directly from expression and statement parsing, optimizes it, and \n\
  lowers it to Glulx bytecode. Higher historical values clamp to one. \n\
  Ignored when a debug file is being generated. Set \n\
  I6_LLVM_DIAGNOSTICS=1 for IR dumps and per-routine machine-readable \n\
  backend records.\n",
        OPTUSE_LIVE,
        { OPTLIM_TOMAX, 1 },
        1,
    },

    /* Options past OPT_OPTIONS_COUNT are recognized but have no effect. */
    {
        "ZCODE_HEADER_EXT_WORDS",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_HEADER_FLAGS_1",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_HEADER_FLAGS_1_CLR",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_HEADER_FLAGS_2",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_HEADER_FLAGS_2_CLR",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_HEADER_FLAGS_3",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_FILE_END_PADDING",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_LESS_DICT_DATA",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_MAX_INLINE_STRING",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCODE_COMPACT_GLOBALS",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZCHAR_TABLE",
        NULL, OPTUSE_ZCODE,
    },
    {
        "ZALPHABET",
        NULL, OPTUSE_ZCODE,
    },
    {
        "BUFFER_LENGTH",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "MAX_BANK_SIZE",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "BANK_CHUNK_SIZE",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "MAX_OLDEPTH",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "MAX_ROUTINES",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "MAX_GCONSTANTS",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "MAX_FORWARD_REFS",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "STACK_SIZE",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "STACK_LONG_SLOTS",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "STACK_SHORT_LENGTH",
        NULL, OPTUSE_OBSOLETE_I5,
    },
    {
        "MAX_QTEXT_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_SYMBOLS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "SYMBOLS_CHUNK_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_OBJECTS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_ACTIONS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_ADJECTIVES",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_DICT_ENTRIES",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_STATIC_DATA",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_PROP_TABLE_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_ARRAYS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_EXPRESSION_NODES",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_VERBS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_VERBSPACE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_LABELS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_LINESPACE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_NUM_STATIC_STRINGS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_STATIC_STRINGS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_ZCODE_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_LINK_DATA_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_LOW_STRINGS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_TRANSCRIPT_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_CLASSES",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_INCLUSION_DEPTH",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_SOURCE_FILES",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_INDIV_PROP_TABLE_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_OBJ_PROP_TABLE_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_OBJ_PROP_COUNT",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_LOCAL_VARIABLES",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_GLOBAL_VARIABLES",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "ALLOC_CHUNK_SIZE",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        "MAX_UNICODE_CHARS",
        NULL, OPTUSE_OBSOLETE_I6,
    },
    {
        NULL, /* terminator */
    },
};

/* Find an option entry by name (including obsolete options).
*/
static optiont *find_option(char *str)
{
    int ix;
    for (ix=0; alloptions[ix].name; ix++) {
        if (strcmp(str, alloptions[ix].name) == 0)
            return &alloptions[ix];
    }
    return NULL;
}

/* Parse a decimal number as an int32. Return true if a valid number
   was found; otherwise print a warning and return false.

   Anything over nine digits is considered an overflow; we report a
   warning but return +/- 999999999 (and true). This is not entirely
   clever about leading zeroes ("0000000001" is treated as an
   overflow) but this is better than trying to detect genuine
   overflows in a long.

   (The max value is a bit under $3BFFFFFF. Some Glulx settings might
   conceivably want to go up to $7FFFFFFF, but we currently fall short
   of that.)

   Whitespace is allowed (and ignored) before and after the numeric
   value. This used to rely on atoi(), which allowed any garbage after
   the number, but we've gotten stricter.
 */
int parse_numeric_setting(char *str, char *label, int32 *result)
{
    char *cx = str;
    char *ex;
    int gotlen;
    long val;

    *result = 0;

    while (*cx && isspace(*cx)) cx++;
    val = strtol(cx, &ex, 10);
    gotlen = (ex - cx);
    while (*ex && isspace(*ex)) ex++;

    if (*ex) {
        printf("Bad numerical setting in $ command \"%s=%s\"\n",
            label, str);
        return FALSE;
    }

    if (*cx == '-') {
        if (gotlen > 10) {
            val = -999999999;
            printf("Numerical setting underflowed in $ command \"%s=%s\" (limiting to %ld)\n",
                label, str, val);
        }
    }
    else {
        if (gotlen > 9) {
            val = 999999999;
            printf("Numerical setting overflowed in $ command \"%s=%s\" (limiting to %ld)\n",
                label, str, val);
        }
    }

    *result = (int32)val;
    return TRUE;
}

/* Prepare the options module for use.
   This is called from main(), not once per compile.
*/
extern void prepare_compiler_options(void)
{
    int ix;

    /* Set fields in the alloptions[] table that weren't statically
       initialized above. */
    for (ix=0; alloptions[ix].name; ix++) {
        alloptions[ix].precedence = DEFAULT_OPTPREC;
    }

    /* Start from the default values, in case some stray bit of code refers
       to a compiler variable early. */
    apply_compiler_options();
}

/* Set an option to a given value.

   We will enforce option limits (minima, maxima, multiple-of-N) before
   setting the value.
   
   The precedence value indicates where the option came from. Higher
   precedence sources (command line) override lower precedence (header
   comments).

*/
extern void set_compiler_option(char *str, char *rawval, int prec)
{
    int32 val = 0;
    
    optiont *opt = find_option(str);
    if (!opt) {
        printf("No such compiler setting as \"%s\"\n", str);
        return;
    }
    if (opt->use == OPTUSE_OBSOLETE_I5) {
        if (!nowarnings_switch)
            printf("The Inform 5 memory setting \"%s\" has been withdrawn.\n", str);
        return;
    }
    if (opt->use == OPTUSE_OBSOLETE_I6) {
        if (!nowarnings_switch)
            printf("The Inform 6 memory setting \"%s\" is no longer needed and has been withdrawn.\n", str);
        return;
    }

    if (opt->use == OPTUSE_ZCODE)
        return;

    if (!parse_numeric_setting(rawval, str, &val)) {
        /* Doesn't look like an integer. A warning has already been
           printed. */
        return;
    }

    if (prec < opt->precedence) {
        /* Already set at a higher level. */
        return;
    }
    opt->precedence = prec;

    switch (opt->limit.limittype) {
    case OPTLIM_TOMAX:
        if (val < 0)
            val = 0;
        if (val > opt->limit.maxval)
            val = opt->limit.maxval;
        break;
    case OPTLIM_MUL256:
        if (val < 0)
            val = 0;
        val = (val + 0xFF) & (~0xFF);
        break;
    case OPTLIM_ANY:
    default:
        break;
    }

    opt->val = val;
}

/* Display all the options (for $LIST). */
extern void list_compiler_options(void)
{
    int ix;
    
    printf("+--------------------------------------+\n");
    printf("|  %25s = %-7s |\n", "Compiler option", "Value");
    printf("+--------------------------------------+\n");

    for (ix=0; alloptions[ix].name; ix++) {
        int32 val = OPTVAL(ix);
        /* Skip the options which have no effect. */
        if (alloptions[ix].use != OPTUSE_LIVE)
            continue;
        /* Don't display the serial number; it's not really a setting. */
        if (ix == OPT_SERIAL)
            continue;
        
        printf("|  %25s = %-7d |\n", alloptions[ix].name, val);
    }

    printf("+--------------------------------------+\n");
}

/* Display help for a compiler option.
*/
extern void explain_compiler_option(char *str)
{
    optiont *opt = find_option(str);
    if (!opt) {
        printf("No such compiler setting as \"%s\"\n", str);
        return;
    }
    if (opt->use == OPTUSE_OBSOLETE_I5) {
        printf("The Inform 5 memory setting \"%s\" has been withdrawn.\n", str);
        return;
    }
    if (opt->use == OPTUSE_OBSOLETE_I6) {
        printf("The Inform 6 memory setting \"%s\" is no longer needed and has been withdrawn.\n", str);
        return;
    }
    if (opt->use == OPTUSE_ZCODE) {
        printf("The setting \"%s\" applies only to the Z-machine and has no effect.\n", str);
        return;
    }
    
    printf("\n%s", opt->desc);
    printf("\n  (currently: %d)\n", opt->val);
}

/* Apply the options to our compiler variables. */
extern void apply_compiler_options(void)
{
    MAX_ABBREVS = OPTVAL(OPT_MAX_ABBREVS);
    NUM_ATTR_BYTES = OPTVAL(OPT_NUM_ATTR_BYTES);
    DICT_WORD_SIZE = OPTVAL(OPT_DICT_WORD_SIZE);
    DICT_CHAR_SIZE = OPTVAL(OPT_DICT_CHAR_SIZE);
    GRAMMAR_META_FLAG = OPTVAL(OPT_GRAMMAR_META_FLAG);
    MAX_DYNAMIC_STRINGS = OPTVAL(OPT_MAX_DYNAMIC_STRINGS);
    HASH_TAB_SIZE = OPTVAL(OPT_HASH_TAB_SIZE);
    INDIV_PROP_START = OPTVAL(OPT_INDIV_PROP_START);
    MEMORY_MAP_EXTENSION = OPTVAL(OPT_MEMORY_MAP_EXTENSION);
    GLULX_OBJECT_EXT_BYTES = OPTVAL(OPT_GLULX_OBJECT_EXT_BYTES);
    MAX_STACK_SIZE = OPTVAL(OPT_MAX_STACK_SIZE);
    TRANSCRIPT_FORMAT = OPTVAL(OPT_TRANSCRIPT_FORMAT);
    WARN_UNUSED_ROUTINES = OPTVAL(OPT_WARN_UNUSED_ROUTINES);
    OMIT_UNUSED_ROUTINES = OPTVAL(OPT_OMIT_UNUSED_ROUTINES);
    STRIP_UNREACHABLE_LABELS = OPTVAL(OPT_STRIP_UNREACHABLE_LABELS);
    OMIT_SYMBOL_TABLE = OPTVAL(OPT_OMIT_SYMBOL_TABLE);
    DICT_IMPLICIT_SINGULAR = OPTVAL(OPT_DICT_IMPLICIT_SINGULAR);
    DICT_TRUNCATE_FLAG = OPTVAL(OPT_DICT_TRUNCATE_FLAG);
    LONG_DICT_FLAG_BUG = OPTVAL(OPT_LONG_DICT_FLAG_BUG);
    LLVM_CODEGEN = OPTVAL(OPT_LLVM);

    /* Grammar version: this will be handled later, in verbs_begin_pass(). */

    /* Serial number: only set it if a non-default value has been given. */
    if (alloptions[OPT_SERIAL].precedence > DEFAULT_OPTPREC) {
        int32 val = OPTVAL(OPT_SERIAL);
        sprintf(serial_code_buffer,"%06d", val);
        serial_code_given_in_program = TRUE;
    }
}

/* Fetch an option value. This is only needed for a couple of options
   which are not fixed until late in compilation.
*/
extern int32 get_current_option_value(optionindex_e optnum)
{
    return OPTVAL(optnum);
}

/* Set an option late in compilation.
   If this returns false, the option has already been set with higher
   precedence and should not change.
*/
extern int set_current_option_precedence(optionindex_e optnum, int32 val)
{
    if (alloptions[optnum].precedence > SRCCODE_OPTPREC)
        return FALSE;

    alloptions[optnum].precedence = SRCCODE_OPTPREC;
    alloptions[optnum].val = val;
    
    return TRUE;
}
