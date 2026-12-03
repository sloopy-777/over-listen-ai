#!/bin/bash
set -euo pipefail

root=$(dirname -- "$(readlink -f -- "$0")")
version=${1:-0.1.0}
if (( $# > 1 )) || ! dpkg --validate-version "$version" || [[ $version == *:* ]]; then
    printf 'Uso: %s [versión-sin-epoch]\n' "$0" >&2
    exit 2
fi

# shellcheck source=/dev/null
source /etc/os-release
base=${UBUNTU_CODENAME:-${VERSION_CODENAME:-}}
case "$base" in
    bookworm) python_version=3.11; next_python=3.12 ;;
    noble) python_version=3.12; next_python=3.13 ;;
    trixie) python_version=3.13; next_python=3.14 ;;
    *) printf 'Base de compilación no contemplada: %s\n' "$base" >&2; exit 1 ;;
esac
arch=$(dpkg --print-architecture)
if [[ $arch != amd64 ]] || ! /usr/bin/python3 -Ic \
    'import sys; assert sys.version_info[:2] == tuple(map(int, sys.argv[1].split(".")))' \
    "$python_version"; then
    printf 'Para %s se requiere amd64 y el Python %s del sistema.\n' "$base" "$python_version" >&2
    exit 1
fi

pkg-config --print-errors --exists \
    x11 xcomposite xrender xdamage xfixes xft libpng gtk+-3.0 webkit2gtk-4.1
printf 'Compilando Over Listen AI %s para %s/%s\n' "$version" "$base" "$arch"

work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
stage=$work/package
app=$stage/usr/lib/over-listen-ai
docs=$stage/usr/share/doc/over-listen-ai
install -d "$app/listen_ai" "$app/python" "$app/overlay" "$docs" \
    "$stage/DEBIAN" "$stage/usr/bin" "$stage/usr/share/applications"

if ! grep -Fxq 'GROQ_API_KEY=' "$root/vendor/listen-ai/listen_ai/config.py" ||
    grep -Eq 'gsk_[[:alnum:]]{20,}' "$root"/vendor/listen-ai/listen_ai/*.py; then
    printf '%s\n' 'La plantilla de Listen AI debe incluir GROQ_API_KEY vacío.' >&2
    exit 1
fi
install -m644 "$root"/vendor/listen-ai/listen_ai/*.py "$app/listen_ai"
install -m755 "$root/packaging/listen-ai" "$root/packaging/over-listen-ai" "$root/packaging/presentar" "$root/packaging/presentar-escritorio" "$app"
install -m644 "$root/packaging/presentar-menu.py" "$root/packaging/presentar-fondo.py" "$app"
ln -s ../lib/over-listen-ai/over-listen-ai "$stage/usr/bin/over-listen-ai"
install -m644 "$root/packaging/over-listen-ai.desktop" "$root/packaging/over-listen-ai-presentar.desktop" "$stage/usr/share/applications"

if /usr/bin/python3 -Im pip --version >/dev/null 2>&1; then
    /usr/bin/python3 -Im pip --disable-pip-version-check install --only-binary=:all: \
        --no-compile --require-hashes --target "$app/python" -r "$root/packaging/requirements.lock"
elif command -v uv >/dev/null; then
    uv pip install --python /usr/bin/python3 --link-mode copy --only-binary=:all: \
        --require-hashes --target "$app/python" -r "$root/packaging/requirements.lock"
else
    printf '%s\n' 'Para compilar, instala python3-pip o uv.' >&2
    exit 1
fi
rm -rf -- "$app/python/bin"

overlay=$root/vendor/overlay
# El Makefile original no escapa BUILD en sus reglas. Compila con una ruta relativa.
cp -r "$overlay/src" "$overlay/Makefile" "$work/"
make -C "$work" -j "$(getconf _NPROCESSORS_ONLN)" \
    build/backend build/ctl build/gui build/webview WEBKIT_PKG=webkit2gtk-4.1
for binary in backend ctl gui webview; do
    install -s -m755 "$work/build/$binary" "$app/overlay"
done
install -m755 "$overlay/run.sh" "$overlay/lanzar.sh" "$app/overlay/"
install -m644 "$root/README.md" "$root/vendor/SOURCES.md" "$overlay/api.md" \
    "$overlay/profiles/example.json" "$docs/"

mkdir "$work/debian"
printf 'Source: over-listen-ai\n' > "$work/debian/control"
shlibs=$(cd "$work" && dpkg-shlibdeps -O \
    "$app/overlay/backend" "$app/overlay/ctl" "$app/overlay/gui" "$app/overlay/webview" \
    "$app"/python/_webrtcvad*.so)
shlibs=${shlibs#shlibs:Depends=}

package_version=$version+$base
cat > "$stage/DEBIAN/control" <<EOF
Package: over-listen-ai
Version: $package_version
Section: utils
Priority: optional
Architecture: $arch
Maintainer: Over Listen AI
Installed-Size: $(du -sk "$stage" | cut -f1)
Depends: $shlibs, python3 (>= $python_version~), python3 (<< $next_python), python3-pyqt6, qt6-qpa-plugins, pulseaudio-utils, xvfb, xserver-xephyr, x11-utils, x11-xserver-utils, dbus-daemon, fonts-dejavu-core, cinnamon, cinnamon-settings-daemon, nemo, dconf-cli, python3-xlib, python3-pil
Recommends: nano
Description: Listen AI y Overlay en un solo lanzador de escritorio
 Abre el asistente de audio Listen AI y el compositor de salida virtual Overlay.
EOF

out=${OUTPUT_DIR:-$root/dist}
mkdir -p "$out"
package=over-listen-ai_${package_version}_$arch.deb
artifact=$(mktemp --tmpdir="$out" .$package.XXXXXXXX)
trap 'rm -f -- "$artifact"; rm -rf -- "$work"' EXIT
dpkg-deb --root-owner-group --build "$stage" "$artifact"
chmod 644 "$artifact"
mv -f -- "$artifact" "$out/$package"
printf '%s\n' "$out/$package"
