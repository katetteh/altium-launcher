#!/bin/bash
# Runs flush_unload_probe (its source is beside this file) under Rosetta, and the one
# suspect case once more as an Apple Silicon program. No Wine, no Altium.
#   bash run_mac_test.sh [seconds per case]      (default 60)
# Uses the programs in built/ if that folder is there, else builds them with Apple's clang.
# The results, and a sample of each case that froze, go to ~/Desktop/altium-freeze-reports.
set -uo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
secs="${1:-60}"
case "$secs" in ''|*[!0-9]*) echo "usage: $0 [seconds per case]" >&2; exit 2 ;; esac
out="$HOME/Desktop/altium-freeze-reports/$(date +%Y%m%d-%H%M%S)-mac-test"
tmp="$(mktemp -d /tmp/altium-mac-test.XXXXXX)" || exit 2
cleanup() {
  pkill -9 -f "$tmp/.*/flush_unload_probe" 2>/dev/null
  case "$tmp" in /tmp/altium-mac-test.*) rm -rf "$tmp" ;; esac
}
trap cleanup EXIT
trap 'echo; echo "Stopped."; exit 130' INT TERM
mkdir -p "$out" || exit 2
if [ -d "$here/built" ]; then
  cp -R "$here/built/." "$tmp/" || exit 2
else
  for arch in x86_64 arm64; do
    d="$tmp/$arch"; [ "$arch" = arm64 ] && d="$tmp/aarch64"
    mkdir -p "$d"
    for n in 0 1 2 3; do
      clang -arch "$arch" -O1 -dynamiclib -DNUMBER="$n" -o "$d/libprobe$n.dylib" "$here/probe_library.c" || exit 2
    done
    clang -arch "$arch" -O1 -o "$d/flush_unload_probe" "$here/flush_unload_probe.c" || exit 2
  done
fi
chmod 755 "$tmp"/*/*
for f in "$tmp"/*/*; do codesign --force --sign - "$f" 2>/dev/null; done
{
  sw_vers | tr '\n' ' '; echo; sysctl -n machdep.cpu.brand_string
  "$tmp/x86_64/flush_unload_probe" "$secs" "$out" || echo "The Intel program could not run."
  "$tmp/aarch64/flush_unload_probe" "$secs" "$out/apple-silicon" || echo "The Apple Silicon program could not run."
} 2>&1 | tee "$out/results.txt"
echo "Saved in $out"
