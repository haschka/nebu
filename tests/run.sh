#!/bin/sh
# headless regression tests: nebu -p evaluates a sheet and prints it
# NEBU names the binary to test (make check sets it; out-of-tree builds need it)
NEBU=${NEBU:-./nebu}
case $NEBU in /*) ;; *) NEBU=$(pwd)/$NEBU ;; esac
cd "$(dirname "$0")/.." || exit 1
fail=0
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
for t in tests/*.csv; do
	exp="${t%.csv}.expect"
	[ -f "$exp" ] || continue
	if "$NEBU" -p "$t" | diff -u "$exp" - ; then echo "ok   $t"
	else echo "FAIL $t"; fail=1; fi
	# rt-*: files without formulas must survive a write/read cycle unchanged
	case "$t" in tests/rt-*)
		cp "$exp" "$tmp/again.csv"
		if "$NEBU" -p "$tmp/again.csv" | cmp -s "$exp" - ; then echo "ok   $t (round trip)"
		else echo "FAIL $t (round trip)"; fail=1; fi
	esac
done
exit $fail
