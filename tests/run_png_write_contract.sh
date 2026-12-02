#!/usr/bin/env bash
#
# run_png_write_contract.sh - build and run the PNG write lossless contract
# suite (test_png_write_contract.c).
#
# What it does, fully offline and deterministic:
#   1. compiles the C suite with the system C compiler (CC overrides,
#      default cc/gcc) with strict warnings;
#   2. if clang is available, builds and runs it a second time with clang;
#   3. runs the suite twice into separate dump directories and verifies the
#      dumped PNGs + manifest are byte-identical (reproducibility);
#   4. runs the stdlib-only Python/zlib independent oracle
#      (test_png_contract_oracle.py) against the dumped artifacts.
#
# Exit status: 0 only if every stage passes.
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

CC_BIN="${CC:-cc}"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/png-contract.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

FAIL=0

echo "== [1/4] compile with ${CC_BIN} (-std=c11 -Wall -Wextra) =="
if ! "$CC_BIN" -std=c11 -Wall -Wextra -I.. \
      test_png_write_contract.c -lm -o "$WORK/png_contract"; then
   echo "BUILD FAILED with ${CC_BIN}"
   exit 2
fi

echo "== [2/4] second compiler check (clang, if available) =="
if command -v clang >/dev/null 2>&1 && [ "${CC_BIN##*/}" != "clang" ]; then
   if clang -std=c11 -Wall -Wextra -I.. test_png_write_contract.c -lm \
         -o "$WORK/png_contract_clang" 2>"$WORK/clang_build.log"; then
      if "$WORK/png_contract_clang" > "$WORK/clang_run.log" 2>&1 \
         && grep -q "failures: 0" "$WORK/clang_run.log"; then
         echo "clang build + run: PASS"
      else
         echo "clang build ok but run reported failure:"
         grep -E "FAIL|RESULT|checks executed" "$WORK/clang_run.log" | tail -20
         FAIL=1
      fi
   else
      echo "clang build failed:"
      cat "$WORK/clang_build.log"
      FAIL=1
   fi
else
   echo "clang not selected/available; skipping second-compiler check"
fi

mkdir -p "$WORK/dump1" "$WORK/dump2"
echo "== [3/4] run contract suite (run A) =="
"$WORK/png_contract" "$WORK/dump1" | tee "$WORK/run1.log"
RC1="${PIPESTATUS[0]}"

echo "== run B: repeat for byte-reproducibility =="
"$WORK/png_contract" "$WORK/dump2" > "$WORK/run2.log"
RC2=$?
tail -4 "$WORK/run2.log"

if [ "$RC1" -ne 0 ] || [ "$RC2" -ne 0 ]; then
   echo "C suite exited nonzero (run A rc=${RC1}, run B rc=${RC2})"
   FAIL=1
fi

if diff -r "$WORK/dump1" "$WORK/dump2" > "$WORK/diff.log"; then
   echo "reproducibility: two runs produced identical PNGs and manifest"
else
   echo "reproducibility: artifacts differ between runs:"
   cat "$WORK/diff.log"
   FAIL=1
fi

echo "== [4/4] independent Python/zlib format oracle =="
if command -v python3 >/dev/null 2>&1; then
   if python3 -I "$SCRIPT_DIR/test_png_contract_oracle.py" "$WORK/dump1" \
         > "$WORK/pyoracle.log" 2>&1; then
      tail -2 "$WORK/pyoracle.log"
   else
      echo "Python/zlib oracle FAILED; relevant output:"
      grep -E "ORACLE FAIL|^    -|Traceback|Error" "$WORK/pyoracle.log" | head -40
      FAIL=1
   fi
else
   echo "python3 not found; the self-contained C suite is authoritative"
fi

echo
if [ "$FAIL" -eq 0 ]; then
   echo "ALL PNG WRITE CONTRACT CHECKS PASSED"
   exit 0
fi
echo "PNG WRITE CONTRACT CHECKS FAILED"
exit 1
