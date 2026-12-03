#!/bin/sh
# Start a virtual X display, the output compositor on it and the control GUI.
#
#   ./run.sh [-g WxH] [-p profile] [-s socket] [--view] [--no-gui] [-- command...]
#
#   -g WxH      size of the virtual display (default 1920x1080)
#   -p FILE     profile to load at start
#   -s PATH     control socket (default $XDG_RUNTIME_DIR/vout-<display>.sock)
#   --view      use a nested server shown as a window on the current display
#               (lets you see and use the composed output) instead of a
#               headless one
#   --no-gui    do not start the GUI; stop with Ctrl+C
#   -- cmd...   launch cmd on the virtual display once it is ready
#
# Everything started here is stopped when the GUI closes (or on Ctrl+C).
set -eu

here=$(cd "$(dirname "$0")" && pwd)
bin=${VOUT_BIN:-}
if [ -z "$bin" ]; then
    if [ -x "$here/build/backend" ]; then bin=$here/build; else bin=$here; fi
fi

geom=1920x1080
profile=
sock=
view=0
gui=1
while [ $# -gt 0 ]; do
    case $1 in
        -g) geom=$2; shift 2 ;;
        -p) profile=$2; shift 2 ;;
        -s) sock=$2; shift 2 ;;
        --view) view=1; shift ;;
        --no-gui) gui=0; shift ;;
        --) shift; break ;;
        -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
        *) echo "run.sh: unknown option $1" >&2; exit 2 ;;
    esac
done

for b in backend ctl; do
    [ -x "$bin/$b" ] || { echo "run.sh: $bin/$b missing, run make first" >&2; exit 1; }
done

host_display=${DISPLAY:-}
rt=${XDG_RUNTIME_DIR:-/tmp}
work=$(mktemp -d "$rt/vout.XXXXXX")
xpid= bpid= gpid=

cleanup() {
    trap - EXIT INT TERM
    for p in $gpid $bpid; do kill "$p" 2>/dev/null || true; done
    [ -n "$bpid" ] && wait "$bpid" 2>/dev/null || true
    [ -n "$xpid" ] && kill "$xpid" 2>/dev/null || true
    [ -n "$xpid" ] && wait "$xpid" 2>/dev/null || true
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# El servidor escribe el número de display al arrancar. Un archivo permite
# detectar la salida temprana del servidor sin bloquear la lectura.
: > "$work/displayfd"
if [ "$view" = 1 ]; then
    [ -n "$host_display" ] || { echo "run.sh: --view needs a current DISPLAY" >&2; exit 1; }
    command -v Xephyr >/dev/null || { echo "run.sh: Xephyr not found" >&2; exit 1; }
    Xephyr -displayfd 3 -noreset -screen "$geom" -nolisten tcp -no-host-grab -title "virtual output" \
        3>"$work/displayfd" >"$work/x.log" 2>&1 &
else
    command -v Xvfb >/dev/null || { echo "run.sh: Xvfb not found" >&2; exit 1; }
    Xvfb -displayfd 3 -noreset -screen 0 "${geom}x24" -nolisten tcp \
        3>"$work/displayfd" >"$work/x.log" 2>&1 &
fi
xpid=$!
i=0
until read -r num < "$work/displayfd"; do
    i=$((i + 1))
    if [ "$i" -gt 100 ] || ! kill -0 "$xpid" 2>/dev/null; then
        echo "run.sh: X server failed:" >&2
        cat "$work/x.log" >&2
        exit 1
    fi
    sleep 0.05
done
vdisplay=:$num
[ -n "$sock" ] || sock=$rt/vout-$num.sock

"$bin/backend" -d "$vdisplay" -s "$sock" ${profile:+-p "$profile"} &
bpid=$!

i=0
until [ -S "$sock" ] && "$bin/ctl" -q -s "$sock" ping 2>/dev/null; do
    i=$((i + 1))
    if [ $i -gt 100 ] || ! kill -0 "$bpid" 2>/dev/null; then
        echo "run.sh: backend did not start" >&2
        exit 1
    fi
    sleep 0.05
done

cat <<EOF
virtual display  $vdisplay ($geom)
control socket   $sock
launch apps      DISPLAY=$vdisplay <command>
control          VOUT_SOCKET=$sock $bin/ctl list
audio mix        sink "vout_mix" (created on the first audio node), read from vout_mix.monitor
EOF

if [ $# -gt 0 ]; then
    DISPLAY=$vdisplay "$@" &
fi

if [ "$gui" = 1 ] && [ -x "$bin/gui" ] && [ -n "$host_display" ]; then
    DISPLAY=$host_display VOUT_SOCKET=$sock \
        VOUT_EXAMPLE_PROFILE=${VOUT_EXAMPLE_PROFILE:-$here/profiles/example.json} "$bin/gui" -s "$sock" &
    gpid=$!
    wait "$gpid" || true
    gpid=
else
    [ "$gui" = 1 ] && echo "run.sh: GUI unavailable (not built or no DISPLAY); running headless, Ctrl+C to stop"
    wait "$bpid" || true
    bpid=
fi
