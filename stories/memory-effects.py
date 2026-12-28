"""Write an Inform program which reads memory, changes it and reads it again,
for every way of reading and changing it.

The optimizer keeps a value it has read until something might change it. If it
believes that an operation leaves memory alone when it does not, the second read
gives the old value. A new operation which touches memory should be added here.

Each routine takes the address p of a word. It is called for three words: a
global variable, an array entry and a property value, so the operations which
name one of these directly sometimes refer to the same word, and sometimes not.
"""

# Ways to read into {r}.
READS = {
    "global": "{r} = g1;",
    "array": "{r} = arr-->2;",
    "property": "{r} = ob.prop;",
    "aload": "@aload p 0 {r};",
    "aloads": "@aloads p 1 {r};",
    "aloadb": "@aloadb p 3 {r};",
    "aloadbit": "@aloadbit p 27 {r};",
    "linearsearch": "@linearsearch 77 4 p 4 1 0 4 {r};",
    "binarysearch": "@binarysearch 77 4 p 4 1 0 4 {r};",
    "linkedsearch": "@linkedsearch 77 4 p 0 4 0 {r}; {r} = ({r} ~= 0);",
    "call": "{r} = ReadAt(p);",
}

# Ways to change the word at p, or one of the three by name.
WRITES = {
    "global": "g1 = 77;",
    "global++": "g1++;",
    "array": "arr-->2 = 77;",
    "property": "ob.prop = 77;",
    "astore": "@astore p 0 77;",
    "astores": "@astores p 1 77;",
    "astoreb": "@astoreb p 3 77;",
    "astorebit": "@astorebit p 27 1;",
    "mzero": "@mzero 4 p;",
    "mcopy": "@mcopy 4 source p;",
    "glk": "@push 0; @push p; @push window; @glk $25 3 0;",
    "call": "WriteAt(p, 77);",
    "indirect call": "f(p, 77);",
    "@call": "@push 77; @push p; @call WriteAt 2 0;",
    "@call without arguments": "@call WriteThere 0 0;",
    "@callf": "@callf WriteThere 0;",
    "@callfi": "@callfi WriteAt77 p 0;",
    "@callfii": "@callfii WriteAt p 77 0;",
    "@callfiii": "@callfiii WriteAt p 77 0 0;",
    # These change it through the routine Filter: see FILTERED.
    "streamchar": "@streamchar 65;",
    "streamunichar": "@streamunichar 65;",
    "streamnum": "@streamnum 7;",
    "streamstr": "@streamstr \"x\";",
    # And these must not change it.
    "random": "@random 5 t;",
    "gestalt": "@gestalt 0 0 t;",
}

FILTERED = ["streamchar", "streamunichar", "streamnum", "streamstr"]

SHAPES = {
    "line": "{R1} {W} {R2}",
    "branch": "{R1} if (c) {{ {W} }} {R2}",
    "loop": "for (i=0 : i<3 : i++) {{ {R1} y = y*3 + x; if (i == c) {{ {W} }} }}",
    # Stores which look as if they were overwritten before they are read.
    "stores": "g1 = 6; @astore p 0 7; {W} {R1} g1 = 8; {W} @astore p 0 9; {R2}",
    # A value computed early and stored in a global late.
    "late": "y = c + 76; {W} {R1} g1 = y;",
    # A global which might be kept in a local during the loop.
    "count": "for (i=0 : i<3 : i++) {{ g1 = g1 + 1; {R1} y = y*3 + x; {W} }}",
}

PRELUDE = """\
!% -~S
Global g1;
Global g2;              ! stays 0: linkedsearch takes it as the end of the list
Global where;
Global window;
Global r1;
Global r2;
Array arr --> 8;
Array source --> 77;
Object ob with prop 5 0;

[ ReadAt p; return p-->0; ];
[ WriteAt p v; p-->0 = v; ];
[ WriteAt77 p; p-->0 = 77; ];
[ WriteThere; where-->0 = 77; ];
[ Filter ch; where-->0 = where-->0 + ch; ];

! Globals can be reached by address too.
[ AddressOfG1 i;
    g1 = $12345678;
    while (#globals_array-->i ~= $12345678) i++;
    return #globals_array + 4*i;
];

[ Run routine filtered   which c;
    for (which=0 : which<3 : which++)
        for (c=0 : c<2 : c++) {
            switch (which) {
                0: where = AddressOfG1();
                1: where = arr + 8;
                2: where = ob.&prop;
            }
            g1 = 5; arr-->2 = 5; ob.prop = 5;
            if (filtered) @setiosys 1 Filter;
            routine(where, c, WriteAt);
            @setiosys 2 0;
            print " ", r1, ",", r2, ",", where-->0, ",", g1;
        }
    new_line;
];
"""

OPEN_WINDOW = """\
[ Main;
    @setiosys 2 0;
    @push 0; @push 3; @push 0; @push 0; @push 0;
    @glk $23 5 window;
    @push window;
    @glk $2F 1 0;
"""


def main():
    print(PRELUDE)
    calls = []
    for shape, body in SHAPES.items():
        for write, w in WRITES.items():
            for read, r in READS.items():
                name = f"t{len(calls)}"
                code = body.format(W=w, R1=r.format(r="x"), R2=r.format(r="y"))
                print(f"[ {name} p c f   x y i t;\n    {code}\n"
                      f"    r1 = x; r2 = y; t = i + f;\n];")
                calls.append(f'    print "{shape}: {read}, {write.replace("@", "@@64")}, {read}:"; '
                             f"Run({name}, {int(write in FILTERED)});")
    # Too long for one routine to be pleasant.
    for k in range(0, len(calls), 50):
        print(f"[ Part{k // 50};\n" + "\n".join(calls[k:k + 50]) + "\n];")
    print(OPEN_WINDOW + "".join(f"    Part{k // 50}();\n"
                                for k in range(0, len(calls), 50)) + "];")


main()
