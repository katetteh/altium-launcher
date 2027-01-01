#!/bin/bash
# Threads that exit with a window still open, while others need the loader lock
# (probes/exit_window_probe.c). Altium froze on 31 Dec (1.2.4, macOS 26.7.3) with its threads
# waiting for that lock for good; this tries to make the same happen on demand.
#   env/exit_window_test.sh [seconds per case]      (default 120)
# Runs in a throwaway environment that is removed at the end, so a real Altium, its settings
# and its licence are left alone. Small windows flash on the screen meanwhile. Two cases: as
# described, and with a thread that suspends the exiting ones, as the .NET collector does.
#
# A good run prints two "ok" lines and NO FREEZE OK. On a freeze it saves what every thread
# was doing ("sample") and the output in ~/Desktop/altium-freeze-reports, and ends the probe.
#   ALTIUM_LAUNCHER_ENGINE   engine.sh to use (default: the app just built, else the installed one)
#   PROBE                    the program to run (default: probes/exit_window_probe.exe)
set -uo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
secs="${1:-120}"
case "$secs" in ''|*[!0-9]*) echo "usage: $0 [seconds per case]" >&2; exit 2 ;; esac

probe="${PROBE:-}"
for p in "$here/../probes/exit_window_probe.exe" "$here/exit_window_probe.exe"; do
  [ -z "$probe" ] && [ -f "$p" ] && probe="$p"
done
[ -f "$probe" ] || { echo "exit_window_probe.exe is missing: run probes/build.sh exit_window_probe" >&2; exit 2; }

E="${ALTIUM_LAUNCHER_ENGINE:-}"
for app in "/Users/Shared/altium-launcher-build/app/Altium Launcher.app" "/Applications/Altium Launcher.app" \
           "$HOME/Applications/Altium Launcher.app"; do
  [ -z "$E" ] && [ -f "$app/Contents/Resources/support/engine.sh" ] && E="$app/Contents/Resources/support/engine.sh"
done
[ -f "$E" ] || { echo "Altium Launcher was not found in Applications." >&2; exit 2; }

# Everything below happens in $tmp: with these set, the engine leaves the real environment,
# its logs and the Altium Designer app alone.
tmp="$(mktemp -d /tmp/altium-exit-window.XXXXXX)" || exit 2
export ALTIUM_LAUNCHER_HOME="$tmp/home" ALTIUM_LAUNCHER_LOGS="$tmp/logs" ALTIUM_LAUNCHER_APPS_DIR="$tmp/apps"
tag="tag$$x$RANDOM"
cleanup() {
  pkill -9 -f "exit_window_probe\.exe .*$tag" 2>/dev/null
  /bin/bash "$E" stop >/dev/null 2>&1
  sleep 1
  case "$tmp" in /tmp/altium-exit-window.*) rm -rf "$tmp" ;; esac
}
trap cleanup EXIT
trap 'echo; echo "Stopped."; exit 130' INT TERM

echo "Using $E"
echo "Making a throwaway Windows environment (a minute or two)..."
/bin/bash "$E" prefix --scale 1 > "$tmp/prefix.out" 2>&1 ||
  { echo "Could not make it:"; tail -5 "$tmp/prefix.out"; tail -5 "$tmp/logs/setup.log" 2>/dev/null; exit 2; }
mkdir -p "$ALTIUM_LAUNCHER_HOME/prefix/drive_c/probes"
cp "$probe" "$ALTIUM_LAUNCHER_HOME/prefix/drive_c/probes/exit_window_probe.exe"
fail=0

save_report() {   # case name, output
  local dir pid
  dir="$HOME/Desktop/altium-freeze-reports/$(date +%Y%m%d-%H%M%S)-test-$1"
  mkdir -p "$dir" || return 1
  cp "$2" "$dir/output.txt"
  # Wine may show more than one process for it; each gets its own file.
  for pid in $(pgrep -f "exit_window_probe\.exe .*$tag"); do
    sample "$pid" 3 -file "$dir/sample-$pid.txt" >/dev/null 2>&1
  done
  ls "$dir"/sample-*.txt >/dev/null 2>&1 || echo "      (sample wrote nothing)"
  echo "      report: $dir"
}

run_case() {   # name, closers, movers, churners, collectors
  local name="$1" out="$tmp/$1.out" job i line last; shift
  echo "$name: $secs s..."
  ALTIUM_WINEDEBUG="fixme-all,err+all" /bin/bash "$E" run 'C:\probes\exit_window_probe.exe' \
    "$secs" "$@" 60 "$tag" > "$out" 2>&1 &
  job=$!; disown "$job" 2>/dev/null
  for ((i = 0; i < (secs + 60) * 2; i++)); do
    grep -a -q -E '^(EXIT WINDOW (OK|ERROR)|FROZEN REPORT COMPLETE)' "$out" && break
    kill -0 "$job" 2>/dev/null || break
    sleep 0.5
  done
  line="$(grep -a '^EXIT WINDOW' "$out" | tail -1 | tr -d '\r')"
  case "$line" in
    "EXIT WINDOW OK"*) echo "ok    $name: $line" ;;
    "EXIT WINDOW FROZEN"*)
      fail=1
      echo "FAIL  $name: $line"
      echo "      $(grep -a 'loader lock' "$out" | grep -a -v 'wait timed out' | tail -1 | tr -d '\r')"
      save_report "$name" "$out" ;;
    *)
      # Ended early, or frozen with its own watchdog.
      fail=1
      last="$(grep -a '^t=' "$out" | tail -1 | tr -d '\r')"
      if kill -0 "$job" 2>/dev/null; then echo "FAIL  $name: no answer at all; last: $last"
      else echo "FAIL  $name: ended early; last: ${last:-nothing}"; fi
      save_report "$name" "$out" ;;
  esac
  pkill -9 -f "exit_window_probe\.exe .*$tag" 2>/dev/null
  for ((i = 0; i < 20; i++)); do kill -0 "$job" 2>/dev/null || break; sleep 0.5; done
}

run_case "exiting-threads" 6 3 4 0
run_case "with-a-collector" 6 3 4 1
[ "$fail" = 0 ] && echo "NO FREEZE OK"
exit "$fail"
