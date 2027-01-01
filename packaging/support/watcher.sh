#!/bin/bash
# Runs beside Altium Designer, started by launcher.sh in its own session:
#   watcher.sh <pid> <wineserver> <running-pattern> <log>
# While Altium (process <pid>) runs, it saves a report if Altium freezes (see below).
# When Altium has exited:
#  - if Altium's installer is running (Altium's own update starts it and quits), leave
#    the environment alone until the installer has closed, apply what the set-up window
#    applies after an installation, and carry on beside the Altium the installer started,
#    if it started one;
#  - unless another Altium is running by then, stop what is left in the environment
#    (browser helper processes, Wine services), so the next start is clean;
#  - if Wine's debugger logged a crash of Altium itself, show a Mac alert that offers the
#    log (the environment has Wine's crash dialog turned off, see engine.sh).
pid="$1"; wineserver="$2"; running="$3"; log="$4"

# A freeze on Wine's loader lock: every thread that waits for it says so in the log after
# 5 s and then once a minute, but the thread that holds it says nothing. While the log
# shows such waits, write down what every thread is doing (sample only reads), once at the
# start and once a minute later, next to the log. Only then tell the user: a wait that
# ended by itself was no freeze. The tail keeps this cheap with large, traced logs.
waits() { /usr/bin/grep -q 'loader_section.* wait timed out'; }
size() { /usr/bin/wc -c < "$log" | /usr/bin/tr -d ' '; }
report="$(dirname "$log")/freeze-$(basename "$log" .log)"
freeze=none; seen=0; since=0
check_freeze() {
  [ -f "$log" ] || return 0
  case "$freeze" in
    none)
      /usr/bin/tail -c 65536 "$log" | waits || return 0
      seen="$(size)"; since=$SECONDS; freeze=first
      # The newest ten reports are kept, as with the logs.
      /bin/ls -t "$(dirname "$log")"/freeze-*.txt 2>/dev/null | /usr/bin/tail -n +9 |
        while read -r old; do /bin/rm -f "$old"; done
      /usr/bin/sample "$pid" 3 -file "$report-1.txt" >/dev/null 2>&1 ;;
    first)
      [ $((SECONDS - since)) -ge 70 ] || return 0
      if /usr/bin/tail -c "+$((seen + 1))" "$log" | waits; then
        freeze=reported
        /usr/bin/sample "$pid" 3 -file "$report-2.txt" >/dev/null 2>&1
        # In the background, so that the end of Altium is still noticed.
        (
          answer="$(/usr/bin/osascript -e 'display alert "Altium Designer has stopped responding." message "It is waiting for itself and will most likely not recover. What it was doing has been saved next to the log. Include both when you report the problem, then force quit Altium." buttons {"Show Report", "OK"} default button "OK" as critical' 2>/dev/null)"
          case "$answer" in *"Show Report"*) /usr/bin/open -R "$report-2.txt" ;; esac
        ) &
      else
        freeze=over   # it went on by itself; the first report stays for reference
      fi ;;
  esac
}

while /bin/kill -0 "$pid" 2>/dev/null; do check_freeze; /bin/sleep 3; done
/bin/sleep 3

# Wine's debugger writes "Unhandled exception: …" and later the crashed process's module
# list, where Altium's main program shows up as module "x2". Crashes of helper processes
# (the bundled browser's, say) are left alone: Altium carries on without them.
crashed() {
  [ -f "$log" ] && /usr/bin/awk '
    /^Unhandled exception:/ { inblock = 1; x2 = 0; next }
    inblock && /^Modules:/ { mods = 1; next }
    inblock && mods && tolower($NF) == "x2" { x2 = 1 }
    inblock && mods && /^Threads:/ { mods = 0; if (x2) found = 1; inblock = 0 }
    END { if (inblock && x2) found = 1; exit !found }' "$log"
}

engine="$(dirname "$0")/engine.sh"
if /bin/bash "$engine" installing 2>/dev/null; then
  /bin/bash "$engine" installed >/dev/null 2>&1
  next="$(/usr/bin/pgrep -i -f "$running" | /usr/bin/head -1)"
  [ -z "$next" ] || exec /bin/bash "$0" "$next" "$wineserver" "$running" "$log"
fi

/usr/bin/pgrep -i -f "$running" >/dev/null || "$wineserver" -k

if crashed; then
  answer="$(/usr/bin/osascript -e 'display alert "Altium Designer quit unexpectedly." message "Wine wrote what happened to the log of this start. Include it when you report the problem." buttons {"Show Log", "OK"} default button "OK" as critical' 2>/dev/null)"
  case "$answer" in *"Show Log"*) /usr/bin/open -R "$log" ;; esac
fi
