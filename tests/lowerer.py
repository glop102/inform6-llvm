"""Give hand-written LLVM IR directly to the lowerer, without the parser or the
optimizer, and check that the resulting code does what it should.

Each shape is a routine written twice: in Inform, and as IR of the shape to be
tested. The program is compiled by upstream as it is, and by a build of this
compiler which takes the IR instead of those routines. Both must print the same.
This only looks at the result, never at which instructions were chosen.

Besides the shapes below there are generated ones: every way to write a condition
in every place which tests one, and random routines without branches. The
last part is IR which has to be refused, with the reason that should be given.

A routine whose name starts with "Legalized" is given to the legalization which
comes after the optimizer, and only then to the lowerer. One whose name starts
with "Built" is first checked like the IR which the parser makes.

usage: lowerer.py UPSTREAM LOWERER_TEST_BUILD GLULXE [first seed] [count]
"""
import os
import random
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

# The rest of the program. Note() and the others show in which order things
# happen, and with which values.
PROGRAM = """!%% -~S
!%% $MAX_STACK_SIZE=8192
Global g; Global h; Global address_of_g;
[ Note x; print "<", x, ">"; return x+1; ];
[ Twice x; return x*2; ];
[ Bump x; g = g+x; print "(g=", g, ")"; return g; ];
[ Many a b c d e; print "{", a, " ", b, " ", c, " ", d, " ", e, "}"; return a*7-b*5+c*3-d+e; ];
[ Count _vararg_count x s; print "{", _vararg_count;
    while (_vararg_count > 0) { @copy sp x; _vararg_count--; s = s*3+x; print " ", x; }
    print "}"; return s; ];
[ ThrowToH value   token; print "!"; token = h; @throw value token; ];
[ Same x; return x; ];
[ Clobber a b c d e f; a = 91; b = 92; c = 93; d = 94; e = 95; f = 96;
    return a+b+c+d+e+f; ];
%s
[ Main   i;
    @setiosys 2 0;
    @push 0; @push 3; @push 0; @push 0; @push 0; @glk $23 5 i;
    @push i; @glk $2F 1 0;
    g = $5a5a1234; i = 0;
    while (#globals_array-->i ~= g) i++;
    address_of_g = #globals_array + 4*i;
%s];
"""

SHAPES = []


def shape(name, locals_, inform, ir, *inputs):
    """The parameters of the IR are all the locals of the Inform routine."""
    SHAPES.append((name, locals_, inform, ir, inputs))


# ---- phis ----

shape("Swap", "n a b t", """
    while (n > 0) { t = a; a = b; b = t; n--; } return a*1000+b;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %body ]
  %x = phi i32 [ %a, %entry ], [ %y, %body ]
  %y = phi i32 [ %b, %entry ], [ %x, %body ]
  %more = icmp sgt i32 %i, 0
  br i1 %more, label %body, label %done
body:
  %i1 = sub i32 %i, 1
  br label %loop
done:
  %p = mul i32 %x, 1000
  %r = add i32 %p, %y
  ret i32 %r""", "0,1,2", "1,1,2", "2,1,2", "7,3,4")

shape("Rotate", "n a b c d t", """
    d = a; while (n > 0) { t = a; a = b; b = c; c = t; d = d*3+a; n--; }
    return a*10000+b*100+c+d;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %loop2 ]
  %s = phi i32 [ %a, %entry ], [ %s2, %loop2 ]
  %x = phi i32 [ %a, %entry ], [ %y, %loop2 ]
  %y = phi i32 [ %b, %entry ], [ %z, %loop2 ]
  %z = phi i32 [ %c, %entry ], [ %x, %loop2 ]
  %more = icmp sgt i32 %i, 0
  br i1 %more, label %loop2, label %done
loop2:
  %i1 = add i32 %i, -1
  %s1 = mul i32 %s, 3
  %s2 = add i32 %s1, %y
  br label %loop
done:
  %p = mul i32 %x, 10000
  %q = mul i32 %y, 100
  %r1 = add i32 %p, %q
  %r2 = add i32 %r1, %z
  %r3 = add i32 %r2, %s
  ret i32 %r3""", "0,1,2,3", "1,1,2,3", "2,1,2,3", "3,1,2,3", "4,5,6,7")

shape("TwoCycles", "n a b c d t", """
    while (n > 0) { t = a; a = b; b = t; t = c; c = d; d = t+a; n--; }
    return a*1000000+b*10000+c*100+d;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %body ]
  %w = phi i32 [ %a, %entry ], [ %x, %body ]
  %x = phi i32 [ %b, %entry ], [ %w, %body ]
  %y = phi i32 [ %c, %entry ], [ %z, %body ]
  %z = phi i32 [ %d, %entry ], [ %y1, %body ]
  %more = icmp ne i32 %i, 0
  br i1 %more, label %body, label %done
body:
  %y1 = add i32 %y, %x
  %i1 = sub i32 %i, 1
  br label %loop
done:
  %p = mul i32 %w, 1000000
  %q = mul i32 %x, 10000
  %r = mul i32 %y, 100
  %r1 = add i32 %p, %q
  %r2 = add i32 %r1, %r
  %r3 = add i32 %r2, %z
  ret i32 %r3""", "0,1,2,3,4", "1,1,2,3,4", "2,1,2,3,4", "5,1,2,3,4")

shape("FanOut", "a b x y z", """
    if (a > 0) { x = b; y = b; z = b; } else { x = b*3; y = 7; z = x; }
    return x*10000+y*100+z;""", """
entry:
  %c = icmp sgt i32 %a, 0
  %m = mul i32 %b, 3
  br i1 %c, label %join, label %else
else:
  br label %join
join:
  %p = phi i32 [ %b, %entry ], [ %m, %else ]
  %q = phi i32 [ %b, %entry ], [ 7, %else ]
  %r = phi i32 [ %b, %entry ], [ %m, %else ]
  %p1 = mul i32 %p, 10000
  %q1 = mul i32 %q, 100
  %s = add i32 %p1, %q1
  %t = add i32 %s, %r
  ret i32 %t""", "1,2", "0,2", "-5,9")

shape("CriticalEdges", "a b x", """
    x = b; if (a > 3) x = a; if (b > 5) x = x*2+b; return x*100+a;""", """
entry:
  %c = icmp sgt i32 %a, 3
  br i1 %c, label %one, label %one1
one1:
  br label %one
one:
  %p = phi i32 [ %a, %entry ], [ %b, %one1 ]
  %t = mul i32 %p, 2
  %u = add i32 %t, %b
  %d = icmp sgt i32 %b, 5
  br i1 %d, label %two, label %two1
two1:
  br label %two
two:
  %q = phi i32 [ %u, %one ], [ %p, %two1 ]
  %v = mul i32 %q, 100
  %w = add i32 %v, %a
  ret i32 %w""", "1,2", "9,2", "1,8", "9,8")

shape("SwitchShared", "a b x y", """
    switch (a) { 1, 3, 7: x = b; y = 1; 4: x = 40; y = b; default: x = a; y = 9; }
    return x*100+y;""", """
entry:
  switch i32 %a, label %other [ i32 1, label %join
                                i32 3, label %join
                                i32 4, label %four
                                i32 7, label %join ]
other:
  br label %join
four:
  br label %join
join:
  %p = phi i32 [ %b, %entry ], [ %b, %entry ], [ %b, %entry ], [ %a, %other ], [ 40, %four ]
  %q = phi i32 [ 1, %entry ], [ 1, %entry ], [ 1, %entry ], [ 9, %other ], [ %b, %four ]
  %t = mul i32 %p, 100
  %r = add i32 %t, %q
  ret i32 %r""", *(f"{a},{b}" for a in (0, 1, 3, 4, 7, 8) for b in (2, 5)))

shape("OneCase", "f a b", """
    a = f(a); if (a == 3) return b; return a*2;""", """
entry:
  %x = call i32 @i6.callfi(i32 %f, i32 %a)
  switch i32 %x, label %other [ i32 3, label %three ]
other:
  %y = mul i32 %a, 2
  %z = add i32 %y, 2
  ret i32 %z
three:
  ret i32 %b""", "Note,2,50", "Note,3,50")

shape("FarApart", "f a b x y", """
    x = a*b; y = a-b; if (a > b) { f(a); if (a > 10) { f(b); return x; } f(1); return y; }
    f(2); return x+y;""", """
entry:
  %x = mul i32 %a, %b
  %c = icmp sgt i32 %a, %b
  %y = sub i32 %a, %b
  br i1 %c, label %one, label %two
two:
  %r2 = call i32 @i6.callfi(i32 %f, i32 2)
  %s = add i32 %x, %y
  ret i32 %s
three:
  %r3 = call i32 @i6.callfi(i32 %f, i32 1)
  ret i32 %y
one:
  %r1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %d = icmp sgt i32 %a, 10
  br i1 %d, label %four, label %three
four:
  %r4 = call i32 @i6.callfi(i32 %f, i32 %b)
  ret i32 %x""", "Note,1,2", "Note,5,2", "Note,12,2")

shape("ReturnPhi", "f a b", """
    a = f(a); if (b > 3) return a; b = f(b); if (b == 2) return 1; return b*a;""", """
entry:
  %x = call i32 @i6.callfi(i32 %f, i32 %a)
  %c = icmp sgt i32 %b, 3
  br i1 %c, label %out, label %more
more:
  %y = call i32 @i6.callfi(i32 %f, i32 %b)
  %d = icmp eq i32 %y, 2
  br i1 %d, label %out, label %last
last:
  %z = mul i32 %y, %x
  br label %out
out:
  %r = phi i32 [ %x, %entry ], [ 1, %more ], [ %z, %last ]
  ret i32 %r""", "Note,5,9", "Note,5,1", "Note,5,2")

# ---- globals used in place ----

shape("LegalizedSnapshot", "a b f x", """
    x = g;
    if (a == 0) return b;
    if (b) f(a);
    return x;""", """
entry:
  %x = load i32, ptr @g
  %c = icmp eq i32 %a, 0
  br i1 %c, label %skip, label %check
skip:
  ret i32 %b
check:
  %test = icmp ne i32 %b, 0
  br i1 %test, label %change, label %done
change:
  %v = call i32 @i6.callfi(i32 %f, i32 %a)
  ret i32 %x
done:
  ret i32 %x""", "0,9,Bump", "2,0,Bump", "3,1,Bump")

shape("LegalizedRepeatedTest", "a b f", """
    if (a == 0) f(b);
    f(a);
    if (a == 0) return 7;
    return 9;""", """
entry:
  %test = icmp eq i32 %a, 0
  br i1 %test, label %first, label %both
first:
  %x = call i32 @i6.callfi(i32 %f, i32 %b)
  br label %both
both:
  %y = call i32 @i6.callfi(i32 %f, i32 %a)
  br i1 %test, label %yes, label %no
yes:
  ret i32 7
no:
  ret i32 9""", "0,3,Note", "4,5,Note")

shape("LoadThenCall", "f x", """
    x = g; f(5); return x*1000+g;""", """
  %x = load i32, ptr @g
  %r = call i32 @i6.callfi(i32 %f, i32 5)
  %y = load i32, ptr @g
  %p = mul i32 %x, 1000
  %s = add i32 %p, %y
  ret i32 %s""", "Bump", "Note")

shape("LoadThenStore", "a x", """
    x = g; g = a; return x*1000+g;""", """
  %x = load i32, ptr @g
  store i32 %a, ptr @g
  %p = mul i32 %x, 1000
  %s = add i32 %p, %a
  ret i32 %s""", "4", "-4")

shape("LoadOnePath", "a f x", """
    x = g; if (a > 1) { if (a > 2) f(a); else h = 8; } return x*100+h;""", """
entry:
  %x = load i32, ptr @g
  %c = icmp sgt i32 %a, 1
  br i1 %c, label %one, label %join
one:
  %d = icmp sgt i32 %a, 2
  br i1 %d, label %two, label %three
two:
  %r = call i32 @i6.callfi(i32 %f, i32 %a)
  br label %join
three:
  store i32 8, ptr @h
  br label %join
join:
  %p = mul i32 %x, 100
  %y = load i32, ptr @h
  %s = add i32 %p, %y
  ret i32 %s""", "1,Bump", "2,Bump", "3,Bump")

shape("LoadBeforeLoop", "n x s", """
    x = g; while (n > 0) { s = s+x; g = g+1; n--; } return s;""", """
entry:
  %x = load i32, ptr @g
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %body ]
  %t = phi i32 [ 0, %entry ], [ %t1, %body ]
  %c = icmp sgt i32 %i, 0
  br i1 %c, label %body, label %done
body:
  %t1 = add i32 %t, %x
  %y = load i32, ptr @g
  %y1 = add i32 %y, 1
  store i32 %y1, ptr @g
  %i1 = sub i32 %i, 1
  br label %loop
done:
  ret i32 %t""", "0", "1", "4")

shape("LoadInLoop", "n x s", """
    while (n > 0) { x = g; g = n; s = s*3+x; n--; } return s;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %loop ]
  %t = phi i32 [ 0, %entry ], [ %t2, %loop ]
  %x = load i32, ptr @g
  store i32 %i, ptr @g
  %t1 = mul i32 %t, 3
  %t2 = add i32 %t1, %x
  %i1 = sub i32 %i, 1
  %c = icmp sgt i32 %i1, 0
  br i1 %c, label %loop, label %done
done:
  ret i32 %t2""", "1", "2", "5")

shape("LoadUsedNextTime", "n x s", """
    while (n > 0) { s = s*3+x; x = g; g = n; n--; } return s*3+x;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %loop ]
  %t = phi i32 [ 0, %entry ], [ %t2, %loop ]
  %last = phi i32 [ 0, %entry ], [ %x, %loop ]
  %t1 = mul i32 %t, 3
  %t2 = add i32 %t1, %last
  %x = load i32, ptr @g
  store i32 %i, ptr @g
  %i1 = sub i32 %i, 1
  %c = icmp sgt i32 %i1, 0
  br i1 %c, label %loop, label %done
done:
  %u1 = mul i32 %t2, 3
  %u2 = add i32 %u1, %x
  ret i32 %u2""", "1", "2", "5")

# Both bases remain live past the join. Only the chosen one is safe to read.
shape("AddressPhi", "a p q x", """
    if (a) x = p; else x = q;
    if (x-->0 == 17) return p == -1;
    return q == -1;""", """
entry:
  %c = icmp ne i32 %a, 0
  br i1 %c, label %join, label %other
other:
  br label %join
join:
  %base = phi i32 [ %p, %entry ], [ %q, %other ]
  %word = call i32 @i6.aload(i32 %base, i32 0)
  %test = icmp eq i32 %word, 17
  br i1 %test, label %yes, label %no
yes:
  %left = icmp eq i32 %p, -1
  %v = zext i1 %left to i32
  ret i32 %v
no:
  %right = icmp eq i32 %q, -1
  %w = zext i1 %right to i32
  ret i32 %w""", "1,address_of_g,-1", "0,-1,address_of_g",
      "1,address_of_g+4,-1", "0,-1,address_of_g+4")

shape("LegalizedByteBase", "p row a b c x y", """
    x = p->(row+a);
    p->(b+row) = 53;
    y = p->(row+c);
    return x*100+y;""", """
  %i = add i32 %row, %a
  %x = call i32 @i6.aloadb(i32 %p, i32 %i)
  %j = add i32 %b, %row
  call void @i6.astoreb(i32 %p, i32 %j, i32 53)
  %k = add i32 %row, %c
  %y = call i32 @i6.aloadb(i32 %p, i32 %k)
  %t = mul i32 %x, 100
  %r = add i32 %t, %y
  ret i32 %r""", "address_of_g,2,1,1,1", "address_of_g,4,-1,3,3",
      "address_of_g,-1,8,4,8")

shape("StoreByAddress", "p a x y", """
    x = g; p-->0 = a; y = g; return x*1000+y;""", """
  %x = load i32, ptr @g
  call void @i6.astore(i32 %p, i32 0, i32 %a)
  %y = load i32, ptr @g
  %q = mul i32 %x, 1000
  %s = add i32 %q, %y
  ret i32 %s""", "address_of_g,7")

shape("StoreAfterRead", "p a x y", """
    x = a*3; y = p-->0; g = x; return x*1000+y;""", """
  %x = mul i32 %a, 3
  %y = call i32 @i6.aload(i32 %p, i32 0)
  store i32 %x, ptr @g
  %q = mul i32 %x, 1000
  %s = add i32 %q, %y
  ret i32 %s""", "address_of_g,7")

shape("StoreAfterUse", "a x y z", """
    x = g; y = a*3; z = x-a; g = y; return y*z;""", """
  %x = load i32, ptr @g
  %y = mul i32 %a, 3
  %z = sub i32 %x, %a
  store i32 %y, ptr @g
  %s = mul i32 %y, %z
  ret i32 %s""", "7", "-3")

shape("StoreAfterCall", "f a x", """
    x = a*3; f(a); g = x; f(1); return x;""", """
  %x = mul i32 %a, 3
  %r = call i32 @i6.callfi(i32 %f, i32 %a)
  store i32 %x, ptr @g
  %s = call i32 @i6.callfi(i32 %f, i32 1)
  ret i32 %x""", "Bump,7", "Note,7")

shape("StoreTwice", "a b x y", """
    x = a+b; y = a-b; g = x; h = g; g = y; return x*100+y;""", """
  %x = add i32 %a, %b
  %y = sub i32 %a, %b
  store i32 %x, ptr @g
  store i32 %x, ptr @h
  store i32 %y, ptr @g
  %p = mul i32 %x, 100
  %s = add i32 %p, %y
  ret i32 %s""", "7,2")

shape("SwapGlobals", "x y", """
    x = g; y = h; g = y; h = x; return x-y;""", """
  %x = load i32, ptr @g
  %y = load i32, ptr @h
  store i32 %y, ptr @g
  store i32 %x, ptr @h
  %s = sub i32 %x, %y
  ret i32 %s""", "")

# ---- results which go where an operand is ----

shape("ConditionOverOperand", "n x c", """
    while (n > 0) { c = 0; if (x == 0) c = 1; x = c; n--; } return x;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %loop ]
  %y = phi i32 [ %x, %entry ], [ %z, %loop ]
  %t = icmp eq i32 %y, 0
  %z = zext i1 %t to i32
  %i1 = sub i32 %i, 1
  %more = icmp sgt i32 %i1, 0
  br i1 %more, label %loop, label %done
done:
  ret i32 %z""", "1,0", "2,0", "1,5", "2,5", "3,5")

shape("SelectOverOperand", "n x y", """
    while (n > 0) { if (x > y) x = x-y; else x = y+3; n--; } return x;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %loop ]
  %p = phi i32 [ %x, %entry ], [ %q, %loop ]
  %t = icmp sgt i32 %p, %y
  %v = sub i32 %p, %y
  %w = add i32 %y, 3
  %q = select i1 %t, i32 %v, i32 %w
  %i1 = sub i32 %i, 1
  %more = icmp sgt i32 %i1, 0
  br i1 %more, label %loop, label %done
done:
  ret i32 %q""", "1,9,2", "2,9,2", "6,9,2", "3,1,2")

shape("SelectSwap", "a b x y", """
    x = a; y = b; if (a > b) { x = b; y = a; } return x*100+y;""", """
  %t = icmp sgt i32 %a, %b
  %p = select i1 %t, i32 %b, i32 %a
  %u = icmp sgt i32 %a, %b
  %q = select i1 %u, i32 %a, i32 %b
  %m = mul i32 %p, 100
  %s = add i32 %m, %q
  ret i32 %s""", "1,2", "2,1", "3,3")

shape("Unsigned", "a b", """
    return a/10 + a%10;""", """
  %q = udiv i32 %a, 10
  %r = urem i32 %a, 10
  %s = add i32 %q, %r
  ret i32 %s""", "0", "9", "10", "99", "$7fffffff", "123456789")

# ---- @catch ----

shape("CatchKeeps", "f a b t v w x", """
    v = a*b; w = a-b; @catch t ?go; return v*1000+w*10+t;
    .go; x = a+b; f(x); f(x*3); @throw 5 t; return 0;""", """
entry:
  %v = mul i32 %a, %b
  %w = sub i32 %a, %b
  %tok = call i32 @i6.catchtok()
  %flag = call i32 @i6.catchflag(i32 %tok)
  %c = icmp ne i32 %flag, 0
  br i1 %c, label %go, label %caught
caught:
  %v1 = mul i32 %v, 1000
  %w1 = mul i32 %w, 10
  %r1 = add i32 %v1, %w1
  %r2 = add i32 %r1, %tok
  ret i32 %r2
go:
  %p = add i32 %a, %b
  %q = mul i32 %p, 3
  %z = xor i32 %q, 85
  %y1 = call i32 @i6.callfi(i32 %f, i32 %p)
  %y2 = call i32 @i6.callfi(i32 %f, i32 %q)
  %y3 = mul i32 %y2, %y1
  %y4 = add i32 %y3, %z
  call void @i6.throw(i32 5, i32 %tok)
  ret i32 %y4""", "Note,7,3", "Clobber,1,9")

# After the catch, many values want a slot at once.
shape("CatchCrowded", "f a b t v w x", """
    v = a*b; w = a-b; @catch t ?go; f(v); f(w); return v*w+t;
    .go; x = a+b; f(x*2); f(x*3); f(x*4); f(x*5); f(x*6); f(x*7); @throw 5 t; return x;""", """
entry:
  %v = mul i32 %a, %b
  %w = sub i32 %a, %b
  %tok = call i32 @i6.catchtok()
  %flag = call i32 @i6.catchflag(i32 %tok)
  %c = icmp ne i32 %flag, 0
  br i1 %c, label %go, label %caught
caught:
  %n1 = call i32 @i6.callfi(i32 %f, i32 %v)
  %n2 = call i32 @i6.callfi(i32 %f, i32 %w)
  %r1 = mul i32 %v, %w
  %r2 = add i32 %r1, %tok
  ret i32 %r2
go:
  %x = add i32 %a, %b
  %x2 = mul i32 %x, 2
  %x3 = mul i32 %x, 3
  %x4 = mul i32 %x, 4
  %x5 = mul i32 %x, 5
  %x6 = mul i32 %x, 6
  %x7 = mul i32 %x, 7
  %y2 = call i32 @i6.callfi(i32 %f, i32 %x2)
  %y3 = call i32 @i6.callfi(i32 %f, i32 %x3)
  %y4 = call i32 @i6.callfi(i32 %f, i32 %x4)
  %y5 = call i32 @i6.callfi(i32 %f, i32 %x5)
  %y6 = call i32 @i6.callfi(i32 %f, i32 %x6)
  %y7 = call i32 @i6.callfi(i32 %f, i32 %x7)
  call void @i6.throw(i32 5, i32 %tok)
  ret i32 %x""", "Note,7,3")

shape("CatchOnce", "f a t n", """
    n = a*3; g = 0; @catch t ?go; g = g+1; f(t); return n*100+t;
    .go; f(a+1); @throw a t; return 0;""", """
entry:
  %n1 = mul i32 %a, 3
  store i32 0, ptr @g
  %tok = call i32 @i6.catchtok()
  %flag = call i32 @i6.catchflag(i32 %tok)
  %c = icmp ne i32 %flag, 0
  br i1 %c, label %go, label %caught
caught:
  %k = load i32, ptr @g
  %k1 = add i32 %k, 1
  store i32 %k1, ptr @g
  %r = call i32 @i6.callfi(i32 %f, i32 %tok)
  %p = mul i32 %n1, 100
  %q = add i32 %p, %tok
  ret i32 %q
go:
  %x = add i32 %a, 1
  %y = call i32 @i6.callfi(i32 %f, i32 %x)
  %z = sub i32 %x, 1
  call void @i6.throw(i32 %z, i32 %tok)
  unreachable""", "Note,3")

# The token's slot has the thrown value in it. The second throw goes to the same
# place, so the code there runs again and still needs what was live there.
shape("CatchTwice", "k f a t n", """
    n = a*3; g = 0; @catch t ?go; g = g+1; f(g+t); if (g < 3) k(g*2); h = 0; return n*100+t+g;
    .go; h = t; k(a+1); return 0;""", """
entry:
  %n1 = mul i32 %a, 3
  store i32 0, ptr @g
  %tok = call i32 @i6.catchtok()
  %flag = call i32 @i6.catchflag(i32 %tok)
  %c = icmp ne i32 %flag, 0
  br i1 %c, label %go, label %caught
caught:
  %k1 = load i32, ptr @g
  %k2 = add i32 %k1, 1
  store i32 %k2, ptr @g
  %u = add i32 %k2, %tok
  %r = call i32 @i6.callfi(i32 %f, i32 %u)
  %d = icmp slt i32 %k2, 3
  br i1 %d, label %again, label %out
again:
  %e = mul i32 %k2, 2
  %r1 = call i32 @i6.callfi(i32 %k, i32 %e)
  br label %out
out:
  store i32 0, ptr @h
  %p = mul i32 %n1, 100
  %q = add i32 %p, %tok
  %q1 = load i32, ptr @g
  %q2 = add i32 %q, %q1
  ret i32 %q2
go:
  store i32 %tok, ptr @h
  %x = add i32 %a, 1
  %y = call i32 @i6.callfi(i32 %k, i32 %x)
  ret i32 0""", "ThrowToH,Note,3")

shape("CatchReturns", "f a b t", """
    b = a*7; @catch t ?go; return b+t; .go; a = f(a); a = a*2+f(a); return a+b;""", """
entry:
  %v = mul i32 %a, 7
  %tok = call i32 @i6.catchtok()
  %flag = call i32 @i6.catchflag(i32 %tok)
  %c = icmp ne i32 %flag, 0
  br i1 %c, label %go, label %caught
caught:
  %r = add i32 %v, %tok
  ret i32 %r
go:
  %x = call i32 @i6.callfi(i32 %f, i32 %a)
  %x2 = mul i32 %x, 2
  %y = call i32 @i6.callfi(i32 %f, i32 %x)
  %z = add i32 %x2, %y
  %s = add i32 %z, %v
  ret i32 %s""", "Note,4")

shape("CatchInCondition", "f a b t v", """
    v = f(a); @catch t ?go; return v-t; .go; if (b == 2) @throw b t; return v+b;""", """
entry:
  %v1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %tok = call i32 @i6.catchtok()
  %flag = call i32 @i6.catchflag(i32 %tok)
  %c = icmp ne i32 %flag, 0
  br i1 %c, label %go, label %caught
caught:
  %r = sub i32 %v1, %tok
  ret i32 %r
go:
  %d = icmp eq i32 %b, 2
  br i1 %d, label %again, label %out
again:
  call void @i6.throw(i32 %b, i32 %tok)
  unreachable
out:
  %s = add i32 %v1, %b
  ret i32 %s""", "Note,4,2", "Note,4,3")

# ---- undefined values which make no difference, and freeze ----

# The phi is only looked at when control came the other way.
shape("LegalizedUnusedPhi", "a b x", """
    if (a > 0) x = b*3; if (a > 0) return x+1; return b;""", """
entry:
  %c = icmp sgt i32 %a, 0
  br i1 %c, label %set, label %join
set:
  %m = mul i32 %b, 3
  br label %join
join:
  %p = phi i32 [ %m, %set ], [ undef, %entry ]
  %q = phi i1 [ true, %set ], [ false, %entry ]
  br i1 %q, label %use, label %out
use:
  %r = add i32 %p, 1
  ret i32 %r
out:
  ret i32 %b""", "1,2", "0,2", "-1,7")

shape("LegalizedUnusedArm", "a b", """
    if (a > 0) return b*2; return 5;""", """
  %c = icmp sgt i32 %a, 0
  %m = select i1 %c, i32 %b, i32 poison
  %n = mul i32 %m, 2
  %r = select i1 %c, i32 %n, i32 5
  ret i32 %r""", "1,2", "0,2")

# Whatever a freeze of nothing is, it is that wherever it is used.
shape("LegalizedFreezeNothing", "a", "return a+111;", """
  %f = freeze i32 undef
  %d = sub i32 %f, %f
  %x = add i32 %f, 3
  %y = sub i32 %x, %f
  %c = icmp eq i32 %f, 0
  %e = icmp ne i32 %f, 0
  %n = xor i1 %c, %e
  %t = select i1 %n, i32 108, i32 0
  %r1 = add i32 %a, %d
  %r2 = add i32 %r1, %y
  %r = add i32 %r2, %t
  ret i32 %r""", "0", "5")

shape("ConstantBitAlias", "a", "g = 1; return a;", """
  %one = zext i1 true to i32
  %zero = zext i1 false to i32
  store i32 %one, ptr @g
  %r = add i32 %a, %zero
  ret i32 %r""", "0", "17")

shape("LegalizedBitArithmetic", "a b", "return (a & 1) + 2*(b & 1);", """
  %x = trunc i32 %a to i1
  %y = trunc i32 %b to i1
  %flip = add i1 %x, true
  %back = sub i1 %flip, true
  %both = mul i1 %x, %y
  %diff = add i1 %x, %y
  %only_y = mul i1 %flip, %diff
  %bit = add i1 %both, %only_y
  %lo = zext i1 %back to i32
  %hi = zext i1 %bit to i32
  %twice = mul i32 %hi, 2
  %r = add i32 %lo, %twice
  ret i32 %r""", "0,0", "0,1", "1,0", "1,1")

shape("LegalizedFreezeNarrow", "a", "return a+11;", """
  %f = freeze i8 poison
  %w = zext i8 %f to i32
  %s = sext i8 %f to i32
  %u = trunc i32 %s to i8
  %same = icmp eq i8 %u, %f
  %x = add i8 %f, 1
  %other = icmp ne i8 %x, %f
  %l = and i32 %w, 255
  %z = sub i32 %l, %w
  %both = and i1 %same, %other
  %t = select i1 %both, i32 11, i32 %z
  %r = add i32 %a, %t
  ret i32 %r""", "0", "5")

# An undefined value from one side only, and arithmetic which must not overflow
# but does: after the freeze, each is one definite value.
shape("LegalizedFreezeSome", "f a b", "f(a); return a+b*2;", """
entry:
  %c = icmp sgt i32 %a, 0
  br i1 %c, label %set, label %join
set:
  br label %join
join:
  %p = phi i32 [ %b, %set ], [ poison, %entry ]
  %q = add nsw i32 %p, 2147483647
  %g = freeze i32 %q
  %x = call i32 @i6.callfi(i32 %f, i32 %a)
  %d = sub i32 %g, %g
  %e = icmp slt i32 %g, 100
  %e1 = zext i1 %e to i32
  %h = icmp sge i32 %g, 100
  %h1 = zext i1 %h to i32
  %one = add i32 %e1, %h1
  %bb = mul i32 %b, %one
  %b2 = add i32 %bb, %b
  %r1 = add i32 %a, %b2
  %r = add i32 %r1, %d
  ret i32 %r""", "Note,1,2", "Note,0,2", "Note,-1,50")

# The address is one of the two whatever the condition is.
shape("LegalizedFreezeCondition", "a b", "g = a; h = a; return a+b;", """
  store i32 %a, ptr @g
  store i32 %a, ptr @h
  %c = freeze i1 undef
  %p = select i1 %c, ptr @g, ptr @h
  %x = load i32, ptr %p
  %r = add i32 %x, %b
  ret i32 %r""", "3,4")

# ---- values passed on the VM stack ----

for op, inform in (("sub", "x-y"), ("sdiv", "x/y"), ("srem", "x%y"), ("add", "x+y"),
                   ("mul", "x*y"), ("xor", "x+y-2*(x&y)")):
    for order, ir_operands in (("", "%x, %y"), ("Reversed", "%y, %x")):
        inform_ordered = inform if not order else inform.translate(str.maketrans("xy", "yx"))
        shape(f"Operands_{op}{order}", "f a b x y",
              f"x = f(a); y = f(b); return {inform_ordered};", f"""
  %x = call i32 @i6.callfi(i32 %f, i32 %a)
  %y = call i32 @i6.callfi(i32 %f, i32 %b)
  %r = {op} i32 {ir_operands}
  ret i32 %r""", "Note,20,3", "Note,-9,4")

for predicate, inform in (("eq", "=="), ("ne", "~="), ("slt", "<"), ("sle", "<="),
                          ("sgt", ">"), ("sge", ">=")):
    for order in ("%x, %y", "%y, %x"):
        shape(f"Compare_{predicate}{'' if order[1] == 'x' else 'Reversed'}", "f a b x y",
              f"x = f(a); y = f(b); if ({order.replace('%', '').replace(',', inform)}) "
              "return 10; return 20;", f"""
entry:
  %x = call i32 @i6.callfi(i32 %f, i32 %a)
  %y = call i32 @i6.callfi(i32 %f, i32 %b)
  %c = icmp {predicate} i32 {order}
  br i1 %c, label %yes, label %no
yes:
  ret i32 10
no:
  ret i32 20""", "Note,1,2", "Note,2,1", "Note,2,2")

shape("Crossing", "f a b w x y z", """
    w = f(a); x = f(b); y = w-1; f(y); z = x*2; return z-y;""", """
  %w1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %x1 = call i32 @i6.callfi(i32 %f, i32 %b)
  %y1 = sub i32 %w1, 1
  %n = call i32 @i6.callfi(i32 %f, i32 %y1)
  %z1 = mul i32 %x1, 2
  %r = sub i32 %z1, %y1
  ret i32 %r""", "Note,30,4")

shape("StopsEarly", "f a b x y", """
    x = f(a); y = f(b); if (x > 3 && y > 3) return x+1; return 50;""", """
entry:
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %b)
  %c = icmp sgt i32 %x1, 3
  %d = icmp sgt i32 %y1, 3
  %e = select i1 %c, i1 %d, i1 false
  br i1 %e, label %yes, label %no
yes:
  %r = add i32 %a, 2
  ret i32 %r
no:
  ret i32 50""", "Note,1,1", "Note,1,9", "Note,9,1", "Note,9,9")

shape("StopsEarlyInLoop", "n f s x y", """
    while (n > 0) { x = n&3; y = n&5; if (x == 0 || y == 1) s = s+n; n--; } return s;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %next ]
  %t = phi i32 [ 0, %entry ], [ %t2, %next ]
  %x1 = and i32 %i, 3
  %y1 = and i32 %i, 5
  %c = icmp eq i32 %x1, 0
  %d = icmp eq i32 %y1, 1
  %e = select i1 %c, i1 true, i1 %d
  br i1 %e, label %yes, label %next
yes:
  %t1 = add i32 %t, %i
  br label %next
next:
  %t2 = phi i32 [ %t, %loop ], [ %t1, %yes ]
  %i1 = sub i32 %i, 1
  %more = icmp sgt i32 %i1, 0
  br i1 %more, label %loop, label %done
done:
  ret i32 %t2""", "9", "5000")

shape("SelectReadsLate", "f a b x y", """
    x = f(a); y = f(b); if (a > b) return x; return y;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %b)
  %c = icmp sgt i32 %a, %b
  %r = select i1 %c, i32 %x1, i32 %y1
  ret i32 %r""", "Note,1,2", "Note,2,1")

# A call with more arguments than fit in callfiii takes them from the VM stack,
# the first one on top. Compute them in every order.
ARGUMENTS = "abcde"
for number, order in enumerate(("edcba", "abcde", "edabc", "ecdba", "deabc", "ed", "e", "cba", "ba")):
    computed = "\n".join(f"  %x{c} = call i32 @i6.callfi(i32 %f, i32 %{c})" for c in order)
    passed = ", ".join(f"i32 %x{c}" if c in order else f"i32 %{c}" for c in ARGUMENTS)
    shape(f"Arguments{number}", "f k a b c d e",
          "".join(f"{c} = f({c}); " for c in order) + "return k(a, b, c, d, e);",
          f"{computed}\n  %r = call i32 @i6.call.s(i32 %k, i32 5, {passed})\n  ret i32 %r",
          "Note,Many,1,2,3,4,5", "Note,Count,10,20,30,40,50")

shape("ComputedCallee", "f s k a b", """
    b = f(b); a = f(a); k = s(k); return k(a, b);""", """
  %y = call i32 @i6.callfi(i32 %f, i32 %b)
  %x = call i32 @i6.callfi(i32 %f, i32 %a)
  %k1 = call i32 @i6.callfi(i32 %s, i32 %k)
  %r = call i32 @i6.call.s(i32 %k1, i32 2, i32 %x, i32 %y)
  ret i32 %r""", "Note,Same,Count,3,4")

shape("CallsInArguments", "f k a b x y z", """
    x = f(a); y = f(b); z = k(y, x, y, 1); return k(z, x, a, b)-x;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %b)
  %z1 = call i32 @i6.call.s(i32 %k, i32 4, i32 %y1, i32 %x1, i32 %y1, i32 1)
  %r = call i32 @i6.call.s(i32 %k, i32 4, i32 %z1, i32 %x1, i32 %a, i32 %b)
  %s = sub i32 %r, %x1
  ret i32 %s""", "Note,Many,3,4", "Note,Count,3,4")

shape("PushedAround", "f a b x y", """
    x = f(a); @push b; y = f(b); @pull b; return x*100+y*10+b;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  call void @i6.stkpush(i32 %b)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %b)
  %p = call i32 @i6.stkpop()
  %x2 = mul i32 %x1, 100
  %y2 = mul i32 %y1, 10
  %s = add i32 %x2, %y2
  %r = add i32 %s, %p
  ret i32 %r""", "Note,3,4")

shape("PushComputed", "f a b x y", """
    x = f(a); y = f(b); return x*100-y;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  call void @i6.stkpush(i32 %x1)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %b)
  call void @i6.stkpush(i32 %y1)
  %y2 = call i32 @i6.stkpop()
  %x2 = call i32 @i6.stkpop()
  %x3 = mul i32 %x2, 100
  %r = sub i32 %x3, %y2
  ret i32 %r""", "Note,3,4")

shape("PushInOtherOrder", "f a b x y", """
    x = f(a); y = f(b); return y*100-x;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %b)
  call void @i6.stkpush(i32 %x1)
  call void @i6.stkpush(i32 %y1)
  %y2 = call i32 @i6.stkpop()
  %x2 = call i32 @i6.stkpop()
  %y3 = mul i32 %y2, 100
  %r = sub i32 %y3, %x2
  ret i32 %r""", "Note,3,4")

shape("ArgumentsAlreadyPushed", "f k n a b x y", """
    x = f(a); @push b; @push a; y = f(n)-1; @call k y x; return x*3+f(a);""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  call void @i6.stkpush(i32 %b)
  call void @i6.stkpush(i32 %a)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %n)
  %y2 = sub i32 %y1, 1
  %r = call i32 @i6.call(i32 %k, i32 %y2)
  %r1 = mul i32 %r, 3
  %z = call i32 @i6.callfi(i32 %f, i32 %a)
  %s = add i32 %r1, %z
  ret i32 %s""", "Note,Count,2,8,9")

shape("ValueOverPushedArguments", "f k a b x y", """
    @push b; @push a; x = f(a); @call k 2 y; return y-x;""", """
  call void @i6.stkpush(i32 %b)
  call void @i6.stkpush(i32 %a)
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %r = call i32 @i6.call(i32 %k, i32 2)
  %s = sub i32 %r, %x1
  ret i32 %s""", "Note,Count,8,9")

shape("StackOpcodes", "f a b x y", """
    x = f(a); y = f(b); @push x; @push y; @stkswap; @pull x; @pull y; return x*100+y;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %b)
  %k = xor i32 %a, %b
  call void @i6.stkpush(i32 %x1)
  call void @i6.stkpush(i32 %y1)
  call void @i6.stkswap()
  %x2 = call i32 @i6.stkpop()
  %y2 = call i32 @i6.stkpop()
  %x3 = mul i32 %x2, 100
  %r = add i32 %x3, %y2
  %r1 = add i32 %r, %k
  %r2 = sub i32 %r1, %k
  ret i32 %r2""", "Note,3,4")

shape("StackCount", "a b x n", """
    x = a*b; @push x; @stkcount n; @pull x; return x*10+n;""", """
  %x1 = mul i32 %a, %b
  %k = sub i32 %a, %b
  call void @i6.stkpush(i32 %x1)
  %c = call i32 @i6.stkcount()
  %x2 = call i32 @i6.stkpop()
  %x3 = mul i32 %x2, 10
  %r = add i32 %x3, %c
  %r1 = add i32 %r, %k
  %r2 = sub i32 %r1, %k
  ret i32 %r2""", "3,4")

shape("ComputedStores", "f a x", """
    x = f(a); f(1); g = x; h = x*2; return h;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %n = call i32 @i6.callfi(i32 %f, i32 1)
  store i32 %x1, ptr @g
  %y = load i32, ptr @g
  %z = mul i32 %y, 2
  store i32 %z, ptr @h
  ret i32 %z""", "Note,3")

shape("Extends", "f a x y z", """
    x = f(a); y = f(x)&$ff; z = f(x); @sexs z z; if (x > 5) x = -1; else x = 0;
    return y*3+z-x;""", """
  %x1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %y1 = call i32 @i6.callfi(i32 %f, i32 %x1)
  %y2 = trunc i32 %y1 to i8
  %y3 = zext i8 %y2 to i32
  %z1 = call i32 @i6.callfi(i32 %f, i32 %x1)
  %z2 = trunc i32 %z1 to i16
  %z3 = sext i16 %z2 to i32
  %c = icmp sgt i32 %x1, 5
  %d = sext i1 %c to i32
  %p = mul i32 %y3, 3
  %q = add i32 %p, %z3
  %r = sub i32 %q, %d
  ret i32 %r""", "Note,3", "Note,300", "Note,40000", "Note,-70000")

# If something stays behind on the stack each time, there is no room for this.
shape("ManyTimes", "n f a s x y", """
    while (n > 0) { x = f(n); y = f(a); s = s+x-y; n--; } return s;""", """
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %i1, %loop ]
  %t = phi i32 [ 0, %entry ], [ %t2, %loop ]
  %x1 = call i32 @i6.callfi(i32 %f, i32 %i)
  %t1 = add i32 %t, %x1
  %y1 = call i32 @i6.callfi(i32 %f, i32 %a)
  %w = call i32 @i6.call.s(i32 %f, i32 1, i32 %y1)
  %t2 = sub i32 %t1, %y1
  %i1 = sub i32 %i, 1
  %more = icmp sgt i32 %i1, 0
  br i1 %more, label %loop, label %done
done:
  ret i32 %t2""", "5000,Twice,3")


# ---- conditions, in every form and every place ----

# Two comparisons are %p (a < b) and %q (a == 3), and %m and %n are values of 0
# or 1 which no comparison computes. The Inform side has P, Q, M and N.
CONDITIONS = {
    "p": ("%r = icmp slt i32 %a, %b", "P"),
    "not_p": ("%r = xor i1 %p, true", "~~P"),
    "and": ("%r = and i1 %p, %q", "P && Q"),
    "or": ("%r = or i1 %p, %q", "P || Q"),
    "xor": ("%r = xor i1 %p, %q", "(P && ~~Q) || (Q && ~~P)"),
    "sel_and": ("%r = select i1 %p, i1 %q, i1 false", "P && Q"),
    "sel_or": ("%r = select i1 %p, i1 true, i1 %q", "P || Q"),
    "sel_not_and": ("%r = select i1 %p, i1 false, i1 %q", "(~~P) && Q"),
    "sel_not_or": ("%r = select i1 %p, i1 %q, i1 true", "(~~P) || Q"),
    "sel_not": ("%r = select i1 %p, i1 false, i1 true", "~~P"),
    "sel_same": ("%r = select i1 %p, i1 true, i1 false", "P"),
    "sel_three": ("%r = select i1 %p, i1 %q, i1 %m", "(P && Q) || ((~~P) && M)"),
    "nand": ("%s = select i1 %p, i1 %q, i1 false\n  %r = xor i1 %s, true", "~~(P && Q)"),
    "nor": ("%s = or i1 %p, %q\n  %r = xor i1 %s, true", "~~(P || Q)"),
    "and_value": ("%r = and i1 %m, %q", "M && Q"),
    "value_and": ("%r = select i1 %q, i1 %m, i1 false", "Q && M"),
    "values_and": ("%r = and i1 %m, %n", "M && N"),
    "values_or": ("%r = select i1 %m, i1 true, i1 %n", "M || N"),
    "values_not": ("%r = xor i1 %m, true", "~~M"),
    "values_three": ("%r = select i1 %m, i1 %n, i1 %q", "(M && N) || ((~~M) && Q)"),
    "deep": ("%s = select i1 %p, i1 %m, i1 false\n  %t = xor i1 %s, true\n"
             "  %u = select i1 %t, i1 %q, i1 true\n  %r = select i1 %u, i1 %n, i1 %m",
             "((((~~(P && M)) && Q) || (P && M)) && N)"
             " || ((~~(((~~(P && M)) && Q) || (P && M))) && M)"),
    "chain": ("%s = or i1 %p, %q\n  %t = or i1 %s, %m\n  %r = and i1 %t, %n",
              "(P || Q || M) && N"),
    "true": ("%r = or i1 %p, true", "P || 1"),
    "false": ("%r = select i1 %p, i1 false, i1 false", "P && 0"),
    "of_bits": ("%r = icmp ne i1 %m, %n", "(M && ~~N) || (N && ~~M)"),
}
PLACES = {
    "Branch": ("entry", "br i1 %r, label %yes, label %no\nyes:\n  ret i32 7\nno:\n  ret i32 8",
               "if ({}) return 7; return 8;"),
    "Inverted": ("entry", "%i = xor i1 %r, true\n  br i1 %i, label %yes, label %no\nyes:\n"
                 "  %w = add i32 %a, 7\n  br label %no\nno:\n"
                 "  %x = phi i32 [ %b, %entry ], [ %w, %yes ]\n  ret i32 %x",
                 "if (~~({})) return a+7; return b;"),
    "Value": ("entry", "%x = zext i1 %r to i32\n  %y = mul i32 %x, 5\n  %z = add i32 %y, %x\n"
              "  ret i32 %z", "if ({}) return 6; return 0;"),
    "Select": ("entry", "%x = select i1 %r, i32 %a, i32 %b\n  ret i32 %x",
               "if ({}) return a; return b;"),
    "Twice": ("entry", "%x = select i1 %r, i32 %a, i32 7\n  br i1 %r, label %yes, label %no\n"
              "yes:\n  ret i32 %x\nno:\n  %y = sub i32 %x, %b\n  ret i32 %y",
              "if ({}) return a; return 7-b;"),
}


def add_conditions():
    meaning = {"P": "(a<b)", "Q": "(a==3)", "M": "((c&1)==1)", "N": "((c&2)==2)"}
    inputs = [f"{a},{b},{c}" for a, b in ((1, 2), (3, 9), (3, 1), (5, 2)) for c in range(4)]
    for condition, (ir, inform) in CONDITIONS.items():
        for letter, text in meaning.items():
            inform = re.sub(rf"\b{letter}\b", text, inform)
        for place, (entry, end, use) in PLACES.items():
            shape(f"Condition_{condition}_{place}", "a b c", use.format(inform), f"""
{entry}:
  %p = icmp slt i32 %a, %b
  %q = icmp eq i32 %a, 3
  %m = trunc i32 %c to i1
  %c1 = lshr i32 %c, 1
  %n = trunc i32 %c1 to i1
  {ir}
  {end}""", *inputs)


# ---- random routines without branches ----

def add_random(seed):
    """Values computed and used in any order, with calls and stack use between."""
    rand = random.Random(seed)
    values, unused, ir, inform, pushed = ["a", "b"], [], [], [], 0

    def pick():
        # Mostly take what nothing has used yet: only that can go on the stack.
        if unused and rand.random() < 0.75:
            return unused.pop(-1 if rand.random() < 0.6 else rand.randrange(len(unused)))
        return rand.choice(values) if rand.random() < 0.8 else rand.randint(-9, 300)

    def as_ir(v):
        return f"i32 {v}" if isinstance(v, int) else f"i32 %{v}"

    def define(ir_text, inform_text):
        name = f"v{len(values)}"
        ir.append(f"  %{name} = {ir_text}")
        inform.append(f"{name} = {inform_text};")
        values.append(name)
        unused.append(name)

    for _ in range(rand.randint(4, 28)):
        kind = rand.random()
        if kind < 0.35:
            op, sign = rand.choice([("add", "+"), ("sub", "-"), ("mul", "*"), ("and", "&"),
                                    ("or", "|"), ("sub", "-")])
            x, y = pick(), pick()
            define(f"{op} {as_ir(x)}, {as_ir(y)[4:]}", f"({x}){sign}({y})")
        elif kind < 0.6:
            x = pick()
            define(f"call i32 @i6.callfi(i32 %f, {as_ir(x)})", f"f({x})")
        elif kind < 0.75:
            args = [pick() for _ in range(rand.randint(4, 5))]
            define(f"call i32 @i6.call.s(i32 %k, i32 {len(args)}, "
                   f"{', '.join(map(as_ir, args))})", f"k({', '.join(map(str, args))})")
        elif kind < 0.8:
            var = rand.choice("gh")
            define(f"load i32, ptr @{var}", var)
        elif kind < 0.86:
            var, x = rand.choice("gh"), pick()
            ir.append(f"  store {as_ir(x)}, ptr @{var}")
            inform.append(f"{var} = {x};")
        elif kind < 0.93 or not pushed:
            x = pick()
            ir.append(f"  call void @i6.stkpush({as_ir(x)})")
            inform.append(f"@push {f'({x})' if isinstance(x, int) else x};")
            pushed += 1
        else:
            define("call i32 @i6.stkpop()", "0;")
            inform[-1] = f"@pull {values[-1]};"
            pushed -= 1
    total = "a"
    for number, v in enumerate(unused[::rand.choice([1, -1])]):
        ir.append(f"  %s{number}a = mul i32 %{total}, 3")
        ir.append(f"  %s{number} = sub i32 %s{number}a, %{v}")
        inform.append(f"a = a*3-{v};")
        total = f"s{number}"
    ir.append(f"  ret i32 %{total}")
    inform.append("return a;")
    shape(f"Random{seed}", " ".join(["f", "k", "a", "b", *values[2:]]),
          "\n    ".join(inform), "\n".join(ir),
          "Note,Many,5,-7", "Bump,Count,1000,3")


# ---- refused, with this reason (or accepted, to see that the check works) ----

REFUSED = {
    "Accepted": ("%r = sub i32 %a, %b\n  ret i32 %r", None),
    "UnpairedToken": ("%r = call i32 @i6.catchflag(i32 %a)\n  ret i32 %r",
                      "catchflag without token slot"),
    "TokenOfOther": ("%x = add i32 %a, 1\n  %r = call i32 @i6.catchflag(i32 %x)\n  ret i32 %r",
                     "catchflag without token slot"),
    "TokenArguments": ("%r = call i32 @i6.catchtok(i32 %a)\n  ret i32 %r", "catchtok arg count"),
    "UnknownOpcode": ("%r = call i32 @i6.nonsense(i32 %a)\n  ret i32 %r", "unknown opcode call"),
    "UnknownFunction": ("%r = call i32 @nonsense(i32 %a)\n  ret i32 %r",
                        "call to unknown function"),
    "UnknownIntrinsic": ("%r = call i32 @llvm.ctpop.i32(i32 %a)\n  ret i32 %r",
                         "unhandled intrinsic"),
    "TooFewOperands": ("%r = call i32 @i6.callfi(i32 %a)\n  ret i32 %r",
                       "opcode call arg count mismatch"),
    "TooManyOperands": ("%r = call i32 @i6.aload(i32 %a, i32 %b, i32 %a)\n  ret i32 %r",
                        "opcode call arg count mismatch"),
    "BranchAsValue": ("%r = call i32 @i6.jisnan(i32 %a)\n  ret i32 %r", "branch opcode call"),
    "ValueAsBranch": ("%r = call i32 @i6.aload.br(i32 %a, i32 %b)\n  ret i32 %r",
                      "branch opcode call"),
    "TwoResults": ("%r = call i32 @i6.fmod(i32 %a, i32 %b)\n  ret i32 %r", "two-store opcode"),
    "NarrowAdd": ("%x = trunc i32 %a to i1\n  %y = add i1 %x, true\n  %r = zext i1 %y to i32\n"
                  "  ret i32 %r", "narrow arithmetic"),
    "WideAdd": ("%x = sext i32 %a to i64\n  %y = add i64 %x, 1\n  %r = trunc i64 %y to i32\n"
                "  ret i32 %r", "sext to narrow type"),
    "NarrowCompare": ("%x = trunc i32 %a to i8\n  %c = icmp eq i8 %x, 3\n"
                      "  %r = zext i1 %c to i32\n  ret i32 %r", "narrow trunc with non-extend user"),
    "SignedBits": ("%x = trunc i32 %a to i1\n  %c = icmp slt i1 %x, false\n"
                   "  %r = zext i1 %c to i32\n  ret i32 %r", "signed compare of i1"),
    "UnsignedDivision": ("%r = udiv i32 %a, %b\n  ret i32 %r",
                         "unsigned division by non-constant"),
    "Alloca": ("%p = alloca i32\n  %r = load i32, ptr %p\n  ret i32 %r",
               "alloca survived optimization"),
    "Pointer": ("%p = inttoptr i32 %a to ptr\n  %r = load i32, ptr %p\n  ret i32 %r",
                "unhandled IR instruction"),
    "ComputedAddress": ("%r = call i32 @i6.deref(i32 %a)\n  ret i32 %r",
                        "computed deref address"),
    "Freeze": ("%r = freeze i32 %a\n  ret i32 %r", "unhandled IR instruction"),
    "PushNothing": ("call void @i6.stkpush()\n  ret i32 %a", "stkpush arg count"),
    # What a name stands for, which the type of the function does not say.
    "ComputedSymbol": ("%r = call i32 @i6.sym(i32 2, i32 %a, i32 -1)\n  ret i32 %r",
                       "symbolic constant with computed parts"),
    "UnknownSuffix": ("%r = call i32 @i6.aload.x(i32 %a, i32 %b)\n  ret i32 %r",
                      "unknown opcode call"),
    "ResultOfNothing": ("%r = call i32 @i6.astore(i32 %a, i32 0, i32 %b)\n  ret i32 %r",
                        "dialect call with the wrong kind of result"),
    "NoResult": ("call void @i6.aload(i32 %a, i32 %b)\n  ret i32 %a",
                 "dialect call with the wrong kind of result"),
    "MiscountedStack": ("%r = call i32 @i6.call.s(i32 %a, i32 2, i32 %b)\n  ret i32 %r",
                        "stack argument count mismatch"),
    "StackForNothing": ("%r = call i32 @i6.aload.s(i32 %a, i32 1, i32 %b)\n  ret i32 %r",
                        "stack arguments for an opcode which counts none"),
    "UnknownForm": ("call void @i6.raw.copys.vx(i32 %a)\n  ret i32 %a",
                    "malformed verbatim operand forms"),
    "ResultInTheMiddle": ("%r = call i32 @i6.raw.copys.rv(i32 %a)\n  ret i32 %r",
                          "malformed verbatim operand forms"),
    "TooFewForms": ("call void @i6.raw.copys.v(i32 %a)\n  ret i32 %a",
                    "verbatim operand count mismatch"),
    "FormsOfNothing": ("call void @i6.raw.nonsense.vv(i32 %a, i32 %b)\n  ret i32 %a",
                       "unknown verbatim opcode"),
    "UnmarkedBranch": ("%r = call i32 @i6.custom.34.2.v(i32 %a)\n  ret i32 %r",
                       "branch opcode call"),
    "CustomWithoutFlags": ("call void @i6.custom.34.v(i32 %a)\n  ret i32 %a",
                           "malformed verbatim call"),
    "ValueForVariable": ("call void @i6.raw.copys.vg(i32 %a, i32 %b)\n  ret i32 %a",
                         "verbatim operand is not a global variable"),
    "VariableWithoutNumber": ("%r = load i32, ptr @i6.gx\n  ret i32 %r",
                              "unknown global variable"),
    "VariableHalfNumber": ("%r = load i32, ptr @i6.g1x\n  ret i32 %r",
                           "unknown global variable"),
    "LocalOfNoArgument": ("%r = load i32, ptr @i6.l3\n  ret i32 %r", "unknown global variable"),
    "CodeWithoutNumber": ("call void @i6.codebytes.x()\n  ret i32 %a",
                          "malformed codebytes call"),
    # Undefined values. The lowerer wants none; before it, those are refused
    # which something depends on.
    "Undefined": ("%r = add i32 %a, undef\n  ret i32 %r", "undefined operand"),
    "UndefinedReturn": ("ret i32 poison", "undefined operand"),
    "UndefinedPhi": ("br label %x\nx:\n  %r = phi i32 [ undef, %0 ]\n  ret i32 %r",
                     "undefined operand"),
    "DivisionByZero": ("%r = sdiv i32 %a, 0\n  ret i32 %r", "signed division by zero"),
    "LegalizedAccepted": ("%x = add i32 %a, undef\n  ret i32 %b", None),
    "LegalizedPure": ("%x = call i32 @i6.fadd(i32 %a, i32 undef)\n  ret i32 %b", None),
    "LegalizedReturn": ("ret i32 undef", "undefined value returned"),
    "LegalizedBranch": ("br i1 poison, label %x, label %y\nx:\n  ret i32 1\ny:\n  ret i32 2",
                        "undefined condition"),
    "LegalizedSwitch": ("switch i32 undef, label %x [ i32 1, label %y ]\nx:\n  ret i32 1\n"
                        "y:\n  ret i32 2", "undefined condition"),
    "LegalizedStore": ("store i32 undef, ptr @g\n  ret i32 %a", "undefined value stored"),
    "LegalizedAddress": ("%c = icmp eq i32 %a, 0\n  %p = select i1 %c, ptr @g, ptr poison\n"
                         "  %r = load i32, ptr %p\n  ret i32 %r", "undefined address"),
    "LegalizedDivisor": ("%r = srem i32 %a, undef\n  ret i32 %r", "undefined divisor"),
    "LegalizedCall": ("%r = call i32 @i6.callfi(i32 %a, i32 undef)\n  ret i32 %r",
                      "undefined operand"),
    "LegalizedRead": ("%r = call i32 @i6.aload(i32 %a, i32 poison)\n  ret i32 %r",
                      "undefined operand"),
    # What the parser must not make, as LLVM may take it to never happen.
    # The first has nothing wrong with it, and only the lowerer objects.
    "BuiltAccepted": ("%p = alloca i32\n  store i32 %a, ptr %p\n  %x = load i32, ptr %p\n"
                      "  %y = sdiv i32 %x, 7\n  %z = shl i32 %y, 31\n  br i1 true, label %x1, "
                      "label %y1\nx1:\n  call void @i6.quit()\n  unreachable\ny1:\n"
                      "  br label %z1\nz1:\n  unreachable", "alloca survived optimization"),
    "BuiltUndefined": ("ret i32 undef", "undefined value built"),
    "BuiltFreeze": ("%r = freeze i32 %a\n  ret i32 %r",
                    "instruction built which may be undefined"),
    "BuiltNoOverflow": ("%r = add nsw i32 %a, 1\n  ret i32 %r",
                        "arithmetic built which must not overflow"),
    "BuiltDisjoint": ("%r = or disjoint i32 %a, 1\n  ret i32 %r",
                      "arithmetic built which must not overflow"),
    "BuiltExactShift": ("%r = lshr exact i32 %a, 1\n  ret i32 %r",
                        "shift built which must not lose bits"),
    "BuiltShift": ("%r = shl i32 %a, %b\n  ret i32 %r", "shift built by an unsafe amount"),
    "BuiltFarShift": ("%r = ashr i32 %a, 32\n  ret i32 %r", "shift built by an unsafe amount"),
    "BuiltDivision": ("%r = sdiv i32 %a, %b\n  ret i32 %r", "division built by an unsafe divisor"),
    "BuiltDivisionByZero": ("%r = srem i32 %a, 0\n  ret i32 %r",
                            "division built by an unsafe divisor"),
    "BuiltDivisionOverflow": ("%r = sdiv i32 %a, -1\n  ret i32 %r",
                              "division built by an unsafe divisor"),
    "BuiltUnsignedDivision": ("%r = udiv i32 %a, 3\n  ret i32 %r",
                              "instruction built which may be undefined"),
    "BuiltSameSign": ("%c = icmp samesign ult i32 %a, 3\n  %r = zext i1 %c to i32\n  ret i32 %r",
                      "comparison built for one sign only"),
    "BuiltIntrinsic": ("%r = call i32 @llvm.smax.i32(i32 %a, i32 %b)\n  ret i32 %r",
                       "call built of something unknown"),
    "BuiltEmptyLocal": ("%p = alloca i32\n  %r = load i32, ptr %p\n  ret i32 %r",
                        "local built without a value"),
    "BuiltEnd": ("unreachable", "end of code built where control can get to"),
    "BuiltLaterEnd": ("%c = icmp eq i32 %a, 0\n  br i1 %c, label %x, label %y\nx:\n"
                      "  ret i32 1\ny:\n  br label %z\nz:\n  unreachable",
                      "end of code built where control can get to"),
    "TooFree": ("call void @i6.mzero(i32 4, i32 %a)\n  ret i32 %a",
                "dialect function declared with too few effects"),
}

# What a function is declared to do to memory, if not anything. That of the
# last is wrong: it is there to be refused.
DECLARED = {"i6.aload": " memory(read)", "i6.fadd": " memory(none)", "i6.mzero": " memory(read)"}


def write_ir(path, routines):
    """routines: (name, parameters, body). Declares whatever they call."""
    text, declared = ["@g = external global i32", "@h = external global i32"], set()
    for variable in sorted({v for _, _, body in routines
                            for v in re.findall(r"ptr @(i6\.[\w.]+)", body)}):
        text.append(f"@{variable} = external global i32")
    for name, parameters, body in routines:
        # The IR may have its own value called like one of the Inform locals.
        own = set(re.findall(r"^ *%(\w+) =", body, re.M))
        parameters = [f"i32 %{p}{'.local' if p in own else ''}" for p in parameters]
        text.append(f"define i32 @{name}({', '.join(parameters)}) {{"
                    f"\n{body.strip(chr(10))}\n}}")
        for result, callee, arguments in re.findall(r"call (\S+) @([\w.]+)\((.*)\)", body):
            # The same function with other arguments needs a name of its own type.
            types = ", ".join(a.split()[0] for a in arguments.split(",") if a.strip())
            declared.add((callee, result, types))
    names = [callee for callee, _, _ in declared]
    for callee, result, types in sorted(declared):
        variadic = names.count(callee) > 1
        effects = DECLARED.get(callee, "")
        if not variadic:
            text.append(f"declare {result} @{callee}({types}){effects}")
        elif f"@{callee}(...)" not in "".join(text):
            text.append(f"declare {result} @{callee}(...){effects}")
    source = "\n".join(text)
    for callee in {c for c in names if names.count(c) > 1}:
        source = source.replace(f"call i32 @{callee}(", f"call i32 (...) @{callee}(")
    with open(path, "w") as f:
        f.write(source + "\n")


def run(command, **options):
    return subprocess.run(command, capture_output=True, text=True, errors="replace",
                          timeout=60, **options)


def check_shapes(upstream, ours, glulxe, shapes, folder):
    routines, main = [], []
    for name, locals_, inform, _, inputs in shapes:
        routines.append(f"[ {name} {locals_}; {inform}\n];\n[ Test_{name};")
        for arguments in inputs:
            routines.append(f'    g = 17; h = 5; print "{name}({arguments}): "; '
                            f'print {name}({arguments}), " ", g, " ", h, "^";')
        routines.append("];")
        main.append(f"    Test_{name}();\n")
    source, ir = f"{folder}/shapes.inf", f"{folder}/shapes.ll"
    with open(source, "w") as f:
        f.write(PROGRAM % ("\n".join(routines), "".join(main)))
    write_ir(ir, [(name, locals_.split(), body) for name, locals_, _, body, _ in shapes])

    outputs = []
    for compiler, environment in ((upstream, {}), (ours, {"LOWERER_TEST_IR": ir})):
        story = f"{folder}/shapes.ulx"
        build = run([compiler, "-G", "-w", source, story], env={**os.environ, **environment})
        if build.returncode or not os.path.exists(story):
            print("\n".join(re.findall(r".*(?:rror|LLVM).*", build.stdout + build.stderr)[:12]))
            sys.exit("FAIL  lowerer (the shapes do not compile)")
        outputs.append(run([glulxe, story]).stdout.split("\n"))
        os.remove(story)
    replaced = set(re.findall(r"^LOWERER-TEST (\w+)", build.stdout, re.M))
    missing = [name for name, *_ in shapes if name not in replaced]
    if missing:
        sys.exit(f"FAIL  lowerer (the IR was not used for {', '.join(missing)})")

    wanted, got = outputs
    if len([line for line in wanted if "): " in line]) != sum(len(s[4]) for s in shapes):
        sys.exit("FAIL  lowerer (upstream does not run all shapes)")
    if wanted == got:
        return True
    got += [""] * len(wanted)
    failed = [(a, b) for a, b in zip(wanted, got) if a != b]
    for a, b in failed[:10]:
        print(f"FAIL  lowerer\n    should print {a}\n    but prints   {b}")
    return False


def check_refused(ours, folder, name, body, reason):
    base = f"{folder}/{name}"
    with open(f"{base}.inf", "w") as f:
        f.write(f"Global g; Global h; [ {name} a b; return a-b; ]; [ Main; return {name}(1,2); ];")
    write_ir(f"{base}.ll", [(name, ["a", "b"], "  " + body)])
    build = run([ours, "-G", "-w", f"{base}.inf", f"{base}.ulx"],
                env={**os.environ, "LOWERER_TEST_IR": f"{base}.ll"})
    given = re.search(r'Routine "(\w+)" cannot be compiled for Glulx \([\w-]+: (.*?)\)',
                      build.stdout)
    given = given[2] if given else None
    if given != reason:
        print(f"FAIL  lowerer ({name} should give {reason!r}, but gives {given!r})")
    elif os.path.exists(f"{base}.ulx") != (reason is None):
        print(f"FAIL  lowerer ({name} should {'' if reason is None else 'not '}make a story file)")
    else:
        return True
    return False


def main():
    upstream, ours, glulxe = sys.argv[1:4]
    first, count = (int(a) for a in (sys.argv[4:6] + ["0", "400"][len(sys.argv) - 4:]))
    add_conditions()
    for seed in range(first, first + count):
        add_random(seed)
    with tempfile.TemporaryDirectory() as folder:
        ok = check_shapes(upstream, ours, glulxe, SHAPES, folder)
        cases = [(name, *case) for name, case in REFUSED.items()]
        with ThreadPoolExecutor(8) as pool:
            ok = all([ok, *pool.map(lambda case: check_refused(ours, folder, *case), cases)])
    if not ok:
        sys.exit(1)
    print("ok    lowerer")


main()
