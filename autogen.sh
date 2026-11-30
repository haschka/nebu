#!/bin/sh
# Generate the configure script and Makefile.in from a git checkout.
# Release tarballs (made with "make dist") already contain them.
set -e
cd "$(dirname "$0")"
autoreconf --force --install --verbose "$@"
echo
echo "Now run ./configure && make"
