bin_PROGRAMS = nebu
nebu_SOURCES = nebu.c
nebu_CFLAGS = -std=c99 -Wall -Wextra -pedantic -Wno-format-truncation $(DEPS_CFLAGS)
nebu_LDADD = $(DEPS_LIBS)

dist_man_MANS = nebu.1
dist_doc_DATA = README.md
examplesdir = $(docdir)/examples
dist_examples_DATA = demo.csv tour.csv

# Headless regression tests: "nebu -p" evaluates a sheet and prints it.
TESTS = tests/run.sh
AM_TESTS_ENVIRONMENT = NEBU='$(abs_builddir)/nebu$(EXEEXT)'; export NEBU;
EXTRA_DIST = autogen.sh LICENSE tests/run.sh \
	tests/acid.csv tests/acid.expect \
	tests/arabic.csv tests/arabic.expect \
	tests/cycle.csv tests/cycle.expect \
	tests/rt-quoting.csv tests/rt-quoting.expect

# Flags file for clangd and friends
compile_flags.txt:
	printf '%s\n' -std=c99 $(DEPS_CFLAGS) > $@

.PHONY: compile_flags.txt
