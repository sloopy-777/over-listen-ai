#!/usr/bin/env bash
# Start-up cost of an application on the virtual display, with and without
# the compositor. Three identical headless displays run side by side:
#
#   plain    no compositor
#   layer    compositor running, the application's window is not in the list
#            (the profile still has a pending window node, a bound window,
#            a pattern and a text layer, so the map path is exercised)
#   listed   compositor running and a node that matches the application's
#            WM_CLASS, so each new window is bound, redirected and composed
#
# Rounds rotate the order of the displays to cancel drift; the summary is the
# median over rounds, which is robust to a busy machine.
#
#   N=200 ROUNDS=7 HOLD=15 ./bench.sh
#
# in-process  connect + create + map + MapNotify + first draw + round trip,
#             repeated inside one process (probe bench): the X-side cost
# exec        fork/exec of a short client doing the same and exiting, timed
#             end to end from the shell (EXEC_N launches per round)
#
# Every window is kept HOLD ms after the timed part, on all displays alike,
# so that on "listed" the compositor really binds, redirects and composes
# each one (the composite counts printed at the end confirm it). The hold is
# excluded from both measurements.
set -u
here=$(cd "$(dirname "$0")" && pwd)
B=${VOUT_BIN:-$here/build}
N=${N:-200}
HOLD=${HOLD:-15}
ROUNDS=${ROUNDS:-7}
EXEC_N=${EXEC_N:-50}
tmp=$(mktemp -d)
rt=${XDG_RUNTIME_DIR:-/tmp}
pids=()
cleanup() {
    for ((i = ${#pids[@]} - 1; i >= 0; i--)); do kill "${pids[i]}" 2>/dev/null; done
    wait 2>/dev/null
    rm -rf "$tmp" "$rt"/vout-bench-$$-*.sock
}
trap cleanup EXIT

# -noreset: without it a server with no clients left regenerates itself on
# every disconnect (tens of ms), which would only penalise the plain display.
xserver() { # name -> sets xs_num
    mkfifo "$tmp/fd$1"
    Xvfb -displayfd 3 -noreset -screen 0 1920x1080x24 -nolisten tcp 3>"$tmp/fd$1" >/dev/null 2>&1 &
    pids+=($!)
    read -r xs_num <"$tmp/fd$1"
}
backend() { # display name profile-json
    local sock=$rt/vout-bench-$$-$2.sock
    "$B/backend" -d "$1" -s "$sock" 2>"$tmp/backend-$2.log" &
    pids+=($!)
    for _ in $(seq 100); do "$B/ctl" -q -s "$sock" ping 2>/dev/null && break; sleep 0.02; done
    DISPLAY=$1 "$B/probe" window -c ventana-fija -g 400x300+100+100 >/dev/null 2>&1 &
    pids+=($!)
    sleep 0.2
    "$B/ctl" -q -s "$sock" load profile="$3" || { echo "bench: profile load failed on $2" >&2; exit 1; }
    "$B/ctl" -s "$sock" list | grep -o '"target":"[^"]*","z":[0-9]*' | sed "s/^/  $2: /" >&2
}

xserver plain; d_plain=:$xs_num
xserver layer; d_layer=:$xs_num
xserver listed; d_listed=:$xs_num
base='{"type":"pattern","target":"bars"},
 {"type":"window","target":"class:ventana-ausente"},
 {"type":"window","target":"class:ventana-fija"},
 {"type":"text","target":"nota","x":20,"y":20}'
backend "$d_layer" layer "{\"nodes\":[$base]}"
backend "$d_listed" listed "{\"nodes\":[$base,
 {\"type\":\"window\",\"target\":\"class:ventana-bench\"},
 {\"type\":\"window\",\"target\":\"class:ventana-start\"}]}"

names=(plain layer listed)
declare -A IN EX
med_of() { sed -n "s/.*median_us=\([0-9.]*\).*/\1/p" <<<"$1"; }
exec_run() { # display -> mean microseconds per launch
    local t0 t1
    t0=$(date +%s%N)
    for _ in $(seq "$EXEC_N"); do DISPLAY=$1 "$B/probe" start -k "$HOLD"; done
    t1=$(date +%s%N)
    echo $(( (t1 - t0) / EXEC_N / 1000 - HOLD * 1000 ))
}

printf 'displays: plain %s, layer %s, listed %s; %d rounds, %d in-process runs, %d launches\n\n' \
    "$d_plain" "$d_layer" "$d_listed" "$ROUNDS" "$N" "$EXEC_N"
printf '%-6s | %10s %10s %10s | %10s %10s %10s\n' round "in plain" "in layer" "in listed" "ex plain" "ex layer" "ex listed"
for r in $(seq "$ROUNDS"); do
    order=("${names[@]:$((r % 3))}" "${names[@]:0:$((r % 3))}")
    for k in "${order[@]}"; do
        d=d_$k
        IN[$k,$r]=$(med_of "$(DISPLAY=${!d} "$B/probe" bench -n "$N" -k "$HOLD")")
        EX[$k,$r]=$(exec_run "${!d}")
    done
    printf '%-6s | %10s %10s %10s | %10s %10s %10s\n' "$r" \
        "${IN[plain,$r]}" "${IN[layer,$r]}" "${IN[listed,$r]}" "${EX[plain,$r]}" "${EX[layer,$r]}" "${EX[listed,$r]}"
done

median() { sort -n | awk '{a[NR]=$1} END {print (NR % 2) ? a[(NR+1)/2] : (a[NR/2] + a[NR/2+1]) / 2}'; }
declare -A M
for k in "${names[@]}"; do
    M[in,$k]=$(for r in $(seq "$ROUNDS"); do echo "${IN[$k,$r]}"; done | median)
    M[ex,$k]=$(for r in $(seq "$ROUNDS"); do echo "${EX[$k,$r]}"; done | median)
done
printf '%-6s | %10s %10s %10s | %10s %10s %10s\n' median \
    "${M[in,plain]}" "${M[in,layer]}" "${M[in,listed]}" "${M[ex,plain]}" "${M[ex,layer]}" "${M[ex,listed]}"
echo "(microseconds)"
echo
ratio() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.3f", a / b }'; }
echo "layer/plain   in-process $(ratio "${M[in,layer]}" "${M[in,plain]}")  exec $(ratio "${M[ex,layer]}" "${M[ex,plain]}")"
echo "listed/plain  in-process $(ratio "${M[in,listed]}" "${M[in,plain]}")  exec $(ratio "${M[ex,listed]}" "${M[ex,plain]}")"
echo "(<= 1.000: start-up is not slower than on the plain display)"
frames() { "$B/ctl" -s "$rt/vout-bench-$$-$1.sock" status | sed -n 's/.*"frames":\([0-9]*\).*/\1/p'; }
echo "composites run by the backend: layer $(frames layer) (unlisted windows trigger none), listed $(frames listed)"
echo "windows created per display: $(( ROUNDS * (N + EXEC_N) ))"
