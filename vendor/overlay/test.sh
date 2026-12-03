#!/usr/bin/env bash
# End-to-end acceptance test on a private headless display.
#
# Main criterion (SPEC.md C1): two windows open on the virtual display, one
# of them in the node list -> a capture of the root returns only that window.
# Every check names the SPEC.md rule it verifies; test names follow the
# vocabulary of rule N2 (ventana, región, cámara, micrófono).
set -u

here=$(cd "$(dirname "$0")" && pwd)
B=${VOUT_BIN:-$here/build}
tmp=$(mktemp -d)
sock=$tmp/ctl.sock
pids=()
pass=0 fail=0

cleanup() {
    for ((i = ${#pids[@]} - 1; i >= 0; i--)); do kill "${pids[i]}" 2>/dev/null; done
    wait 2>/dev/null
    rm -rf "$tmp"
}
trap cleanup EXIT

ok()   { pass=$((pass + 1)); printf '  ok    %s\n' "$1"; }
bad()  { fail=$((fail + 1)); printf '  FAIL  %s\n' "$1"; }
check() { # check "description" actual expected
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', expected '$3')"; fi
}
ctl()   { "$B/ctl" -s "$sock" "$@"; }
field() { # field <json> <key>: crude scalar extraction, enough for tests
    sed -n "s/.*\"$2\":\"\{0,1\}\([^\",}]*\).*/\1/p" <<<"$1" | head -n1
}
count() { DISPLAY=$D "$B/probe" count "$@"; }
pixel() { DISPLAY=$D "$B/probe" pixel "$@"; }
settle() { sleep "${1:-0.15}"; }
window() { # window class color geometry -> prints pid, waits until mapped
    DISPLAY=$D "$B/probe" window -c "$1" -C "$2" -A "${4:-00ff00}" -g "$3" >"$tmp/$1.xid" 2>/dev/null &
    local p=$!
    pids+=("$p")
    for _ in $(seq 50); do [ -s "$tmp/$1.xid" ] && break; sleep 0.02; done
    echo "$p"
}

# ---- display + backend -------------------------------------------------
mkfifo "$tmp/dfd"
Xvfb -displayfd 3 -noreset -screen 0 800x600x24 -nolisten tcp 3>"$tmp/dfd" >"$tmp/x.log" 2>&1 &
pids+=($!)
read -r num <"$tmp/dfd" || { echo "Xvfb failed"; cat "$tmp/x.log"; exit 1; }
D=:$num
echo "display $D"

A=$(window ventana-a ff0000 200x200+0+0)
Bw=$(window ventana-b 0000ff 200x200+300+0)
check "sin la capa, las dos ventanas están en el root" "$(pixel 100 100) $(pixel 400 100)" "ff0000 0000ff"

"$B/backend" -d "$D" -s "$sock" 2>"$tmp/backend.log" &
bk=$!
pids+=($bk)
for _ in $(seq 100); do ctl -q ping 2>/dev/null && break; sleep 0.02; done
settle

echo "== criterio principal"
check "[C1] lista vacía: el root no muestra ninguna ventana" "$(count ff0000) $(count 0000ff)" "0 0"
r=$(ctl add node='{"type":"window","target":"class:ventana-a"}')
id_a=$(field "$r" id)
settle
check "[C1] solo ventana A en la lista: píxeles rojos = área de ventana A" "$(count ff0000)" "40000"
check "[C1] solo ventana A en la lista: ningún píxel de ventana B" "$(count 0000ff)" "0"
DISPLAY=$D "$B/probe" grab -o "$tmp/root.ppm" >/dev/null && ok "captura del root escrita (${tmp##*/}/root.ppm)"

echo "== daño, activación, opacidad"
kill -USR1 "$A"; settle
check "[C5] un cambio de contenido de la ventana llega a la salida" "$(count 00ff00) $(count ff0000)" "40000 0"
ctl -q disable id="$id_a"; settle
check "[M5] un nodo deshabilitado no se compone" "$(count 00ff00)" "0"
ctl -q enable id="$id_a"; settle
check "[M5] un nodo rehabilitado se compone de nuevo" "$(count 00ff00)" "40000"
ctl -q set id="$id_a" props='{"opacity":0.5}'; settle
px=$(pixel 100 100)
case $px in 007f00|008000|008100) ok "[C3] opacidad 0.5 se mezcla con el fondo ($px)";; *) bad "[C3] opacidad 0.5 dio $px";; esac
ctl -q set id="$id_a" props='{"opacity":"1"}'; settle
check "[A5] se aceptan números en texto" "$(pixel 100 100)" "00ff00"
r=$(ctl set id="$id_a" props='{"opacity":3}')
check "[A3] una propiedad fuera de rango se rechaza" "$(field "$r" ok)" "false"

echo "== posición, escala, redimensionado"
ctl -q set id="$id_a" props='{"x":500,"y":300}'; settle
check "[C4] una posición explícita mueve la ventana en la salida" "$(pixel 600 400) $(pixel 100 100)" "00ff00 000000"
ctl -q set id="$id_a" props='{"x":null,"y":null,"w":100,"h":100}'; settle
check "[C4] w/h escalan la fuente" "$(count 00ff00)" "10000"
ctl -q set id="$id_a" props='{"w":0,"h":0}'
kill -USR2 "$A"; settle 0.3
check "[C7] la ventana redimensionada se vuelve a enlazar a su nuevo tamaño" "$(count 00ff00)" "90000"
kill -USR2 "$A"; settle 0.3
check "[C6] al encoger no quedan restos (recomposición parcial)" "$(count 00ff00)" "40000"
kill -WINCH "$A"; settle 0.3
check "[C6] la ventana movida se dibuja en su sitio nuevo y el antiguo se limpia" "$(pixel 225 225) $(pixel 25 25) $(count 00ff00)" "00ff00 000000 40000"
kill -WINCH "$A"; settle 0.3

echo "== orden Z"
r=$(ctl add node='{"type":"pattern","target":"#ffff00","w":100,"h":100,"x":50,"y":50}')
id_p=$(field "$r" id)
settle
check "[L3] un patrón añadido arriba tapa la ventana" "$(pixel 100 100)" "ffff00"
ctl -q reorder order="[$id_p,$id_a]"; settle
check "[L5] reorder pone la ventana arriba" "$(pixel 100 100)" "00ff00"
ctl -q move id="$id_p" z=1; settle
check "[L4] move vuelve a poner el patrón arriba" "$(pixel 100 100)" "ffff00"
r=$(ctl reorder order="[$id_p]")
check "[L5] un reorder parcial se rechaza" "$(field "$r" ok)" "false"
ctl -q remove id="$id_p"; settle

echo "== los targets inválidos no rompen el composite"
r=$(ctl add node='{"type":"window","target":"0x7fffff0"}')
check "[C8] un XID inexistente deja el nodo inert" "$(field "$r" state)" "inert"
id_bad=$(field "$r" id)
r=$(ctl add node='{"type":"video","target":"/dev/camara-inexistente"}')
check "[C7] una cámara inexistente deja el nodo inert" "$(field "$r" state)" "inert"
id_bad2=$(field "$r" id)
r=$(ctl add node='{"type":"image","target":"/imagen-inexistente.png"}')
check "[M6] una imagen inexistente deja el nodo inert" "$(field "$r" state)" "inert"
id_bad3=$(field "$r" id)
settle
check "[M6] el composite sigue sirviendo el nodo válido" "$(count 00ff00)" "40000"
for i in $id_bad $id_bad2 $id_bad3; do ctl -q remove id="$i"; done

echo "== otras fuentes"
printf 'P6\n10 10\n255\n' >"$tmp/m.ppm"
for _ in $(seq 100); do printf '\377\000\377'; done >>"$tmp/m.ppm"
r=$(ctl add node="{\"type\":\"image\",\"target\":\"$tmp/m.ppm\",\"x\":700,\"y\":500}")
id_i=$(field "$r" id); settle
check "[M4] nodo de imagen" "$(count ff00ff)" "100"
r=$(ctl add node='{"type":"region","target":"200x200+300+0","x":0,"y":300}')
id_r=$(field "$r" id); settle
check "[C9] el nodo de región muestra esa zona del display" "$(count 0000ff -g 200x200+0+300)" "40000"
check "[C9] la región no añade la ventana en su propia posición" "$(count 0000ff -g 200x200+300+0)" "0"
r=$(ctl add node="{\"type\":\"window\",\"target\":\"$(cat "$tmp/ventana-b.xid")\",\"x\":300,\"y\":300}")
check "[C2] una ventana se enlaza con una región activa" "$(field "$r" state)" "active"
id_wb=$(field "$r" id)
ctl -q remove id="$id_r"; settle
check "[C2] la ventana sigue compuesta al quitar la región" "$(count 0000ff)" "40000"
ctl -q remove id="$id_wb"; id_r=
r=$(ctl add node='{"type":"text","target":"nota\nsegunda linea","x":400,"y":300}')
check "[M4] nodo de notas (texto)" "$(field "$r" state)" "active"
id_t=$(field "$r" id)
r=$(ctl add node='{"type":"pattern","target":"bars","w":140,"h":60,"x":600,"y":0}')
check "[M4] nodo de patrón de prueba" "$(field "$r" state)" "active"
id_b=$(field "$r" id)
settle
check "[M4] se dibujan las barras" "$(pixel 610 10)" "bfbfbf"
for i in $id_i $id_r $id_t $id_b; do ctl -q remove id="$i"; done

echo "== ciclo de vida de la ventana"
kill "$A"; settle 0.3
s=$(field "$(ctl get id="$id_a")" state)
check "[C8] un nodo por clase pasa a pending cuando su ventana desaparece" "$s" "pending"
check "[C1] no queda nada en la salida" "$(count 00ff00) $(count ff0000)" "0 0"
A=$(window ventana-a ff0000 200x200+0+0); settle 0.3
check "[C8] un nodo por clase enlaza una ventana nueva de esa clase" "$(count ff0000)" "40000"
xid_b=$(cat "$tmp/ventana-b.xid")
r=$(ctl add node="{\"type\":\"window\",\"target\":\"$xid_b\"}")
id_x=$(field "$r" id); settle
check "[M4] ventana por XID" "$(count 0000ff)" "40000"
ctl -q remove id="$id_x"; settle
check "[L6] un nodo eliminado sale de la salida" "$(count 0000ff)" "0"

echo "== perfiles"
ctl -q save path="$tmp/p.json"
n_before=$(ctl list | grep -o '"id":' | wc -l)
ctl -q clear
check "[L6] clear vacía la lista" "$(ctl list | grep -o '"id":' | wc -l)" "0"
ctl -q load path="$tmp/p.json"; settle
check "[P1] load restaura los mismos nodos" "$(ctl list | grep -o '"id":' | wc -l)" "$n_before"
check "[P1] el perfil cargado se compone de nuevo" "$(count ff0000)" "40000"
r=$(ctl load path="$here/profiles/example.json")
check "[P1] el perfil de ejemplo carga" "$(field "$r" ok)" "true"
check "[P1] el perfil de ejemplo tiene tres nodos" "$(ctl list | grep -o '"id":' | wc -l)" "3"
r=$(ctl load profile='{"nodes":[{"type":"otro"}]}')
check "[P3] un perfil inválido se rechaza" "$(field "$r" ok)" "false"
check "[P3] un perfil rechazado no toca la lista" "$(ctl list | grep -o '"id":' | wc -l)" "3"

echo "== robustez"
r=$(printf 'esto no es json\n' | "$B/ctl" -s "$sock" 2>/dev/null)
check "[A3] una petición mal formada recibe un error" "$(field "$r" ok)" "false"
kill -0 "$bk" 2>/dev/null && ok "[M6] el backend sigue vivo después de todo lo anterior" || bad "[M6] el backend murió"

echo
echo "passed $pass, failed $fail"
[ "$fail" = 0 ]
