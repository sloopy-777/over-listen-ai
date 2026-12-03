#!/bin/sh
# Launch a command on the virtual display started by run.sh.
#
#   ./lanzar.sh [-d :N] orden [argumentos...]
#
# Without -d, the display is taken from the only control socket of run.sh
# ($XDG_RUNTIME_DIR/vout-<N>.sock). The command is isolated from the desktop
# session so it opens its window on the virtual display instead of joining
# an instance already running elsewhere:
#   - no WAYLAND_DISPLAY, toolkits forced to X11, so DISPLAY is honoured;
#   - its own D-Bus session bus (single-instance programs start anew);
#   - detached from this terminal (setsid), output discarded.
set -eu

display=
if [ "${1:-}" = "-d" ]; then
    display=$2
    shift 2
fi
if [ $# -eq 0 ]; then
    sed -n '2,13p' "$0"
    exit 2
fi

if [ -z "$display" ]; then
    rt=${XDG_RUNTIME_DIR:-/tmp}
    socks=$(ls "$rt"/vout-*.sock 2>/dev/null || true)
    n=$(printf '%s\n' "$socks" | grep -c . || true)
    if [ "$n" -eq 0 ]; then
        echo "lanzar.sh: no hay ningún display virtual en marcha; arranca primero ./run.sh" >&2
        exit 1
    fi
    if [ "$n" -gt 1 ]; then
        echo "lanzar.sh: hay varios displays virtuales; elige uno con -d :N" >&2
        printf '%s\n' "$socks" | sed 's/.*vout-\([0-9]*\)\.sock/  :\1/' >&2
        exit 1
    fi
    display=:$(printf '%s' "$socks" | sed 's/.*vout-\([0-9]*\)\.sock/\1/')
fi

command -v "$1" >/dev/null || { echo "lanzar.sh: orden no encontrada: $1" >&2; exit 1; }

setsid env -u WAYLAND_DISPLAY -u DBUS_SESSION_BUS_ADDRESS DISPLAY="$display" \
    GDK_BACKEND=x11 QT_QPA_PLATFORM=xcb MOZ_ENABLE_WAYLAND=0 \
    dbus-run-session -- "$@" >/dev/null 2>&1 </dev/null &
echo "lanzado en $display: $*"
