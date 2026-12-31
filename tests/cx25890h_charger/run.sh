#!/bin/sh
# Runs the charger driver on the PC against a simulated charger chip, USB PD chip, chargers and battery. Needs gcc and rustc 1.85 or newer.
set -e
cd "$(dirname "$0")"; D=$(realpath ../../kernel/drivers/cx25890h_charger); O=$(mktemp -d); trap 'rm -rf "$O"' EXIT
rustc --edition 2024 --cfg host --crate-type staticlib -Cpanic=abort -Copt-level=1 -Coverflow-checks=y -Cdebug-assertions=y -Aunexpected_cfgs -o "$O/fc.a" "$D/fc.rs"
gcc -O1 -g -fsanitize=address,undefined -w "-DPD_LOCK=cx()->pd.lock.l" -I. -I"$D" -o "$O/test" test.c "$O/fc.a"
ASAN_OPTIONS=detect_leaks=0 "$O/test" > "$O/log"; tail -1 "$O/log"
! grep FAIL "$O/log"
