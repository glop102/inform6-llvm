# Inform 6 compiler, built from the sources under src/
# with LLVM-based code generation

CC      := clang
CFLAGS  := -O2 -g --std=c11 -DUNIX -Wall -Wno-unused-but-set-variable
SRCDIR  := src
BUILDDIR := build

# LLVM 21 is required. llvm-config, which LLVM ships to report its install's
# include and link flags, must be on the PATH or given as LLVM_CONFIG=/path.
LLVM_CONFIG ?= llvm-config
LLVM_CFLAGS := $(shell $(LLVM_CONFIG) --cflags)
LLVM_LIBS   := $(shell $(LLVM_CONFIG) --ldflags --libs core analysis passes --system-libs)

SRCS := $(wildcard $(SRCDIR)/*.c)
OBJS := $(patsubst $(SRCDIR)/%.c,$(BUILDDIR)/%.o,$(SRCS))

all: inform6-llvm

inform6-llvm: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LLVM_LIBS)

$(BUILDDIR)/%.o: $(SRCDIR)/%.c $(SRCDIR)/header.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -c -o $@ $<

# Only the LLVM modules need the LLVM headers.
$(BUILDDIR)/llvm_codegen.o $(BUILDDIR)/llvm_dialect.o $(BUILDDIR)/llvm_calls.o \
    $(BUILDDIR)/llvm_defined.o $(BUILDDIR)/llvm_lower.o: \
    $(BUILDDIR)/llvm_%.o: $(SRCDIR)/llvm_%.c $(SRCDIR)/header.h $(SRCDIR)/llvm_codegen.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -c -o $@ $<

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

test:
	nix run .#tests

clean:
	rm -rf $(BUILDDIR) inform6-llvm

.PHONY: all test clean
