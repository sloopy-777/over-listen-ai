# Over Listen AI

Un paquete Debian y un acceso de menú para abrir **Listen AI** y **Overlay v2.0** juntos. Listen AI conserva su ventana Qt y escucha un monitor de la salida de audio. Overlay abre su panel GTK y una salida X11 virtual, visible en una ventana Xephyr. Al cerrar Listen AI o el panel de control de Overlay se cierra la sesión conjunta.

## Instalar en Mint 22.3 Cinnamon

El paquete para Mint 22.3 se construye en **Ubuntu 24.04 Noble**, su base de paquetes. La primera sesión de prueba es **Cinnamon en Xorg**. El ejecutable es de 64 bits. Comprueba que `dpkg --print-architecture` devuelve `amd64` y que `echo "$XDG_SESSION_TYPE"` devuelve `x11`. [Versiones de Linux Mint](https://linuxmint.com/download_all.php)

Copia el archivo `over-listen-ai_0.1.0+noble_amd64.deb` al equipo Mint y abre una terminal en esa carpeta.

```sh
sudo apt install ./over-listen-ai_0.1.0+noble_amd64.deb
over-listen-ai listen configure
over-listen-ai doctor --groq
over-listen-ai
```

`configure` abre el archivo privado `${XDG_CONFIG_HOME:-~/.config}/listen-ai/.env`. Completa `GROQ_API_KEY` con tu clave. `doctor --groq` comprueba el display, el monitor de audio y el acceso al catálogo de Groq sin enviar audio. También puedes abrir **Over Listen AI** desde el menú de Cinnamon. Inicia la aplicación como tu usuario de escritorio.

En Mint, reproduce audio en la salida predeterminada y comprueba que el medidor de Listen AI reacciona y que puedes obtener una respuesta. En el panel de Overlay, añade una fuente de patrón para comprobar que aparece en Xephyr. Cierra el panel y comprueba que se cierren Xephyr y Listen AI. Esta prueba cubre la sesión física de Cinnamon/Muffin, la ruta de audio y el kernel instalado.

## Uso diario

| Comando | Función |
| --- | --- |
| `over-listen-ai start --prompt ~/mi-prompt.txt` | Abrir ambos y elegir un prompt para esa sesión |
| `over-listen-ai listen sources` | Listar monitores de audio disponibles |
| `over-listen-ai listen pause` / `over-listen-ai listen cancel` | Controlar la sesión de Listen AI |
| `over-listen-ai overlay --view -g 1280x720` | Abrir solo Overlay |
| `over-listen-ai presentar [URL]` | Abrir una sola pantalla completa con Chrome y un menú privado en Cinnamon |
| `over-listen-ai lanzar orden argumentos` | Abrir una aplicación dentro del display virtual activo |
| `over-listen-ai ctl -s /ruta/al/socket list` | Consultar la composición indicando el socket que imprimió Overlay |

Listen AI reutiliza la configuración y el historial de una instalación previa bajo el mismo usuario. Conserva el prompt en el directorio de configuración o elígelo con `--prompt`. El empaquetado usa el nombre `over-listen-ai` para el comando y la entrada de menú. El perfil de ejemplo de Overlay está en `/usr/share/doc/over-listen-ai/example.json`.

En Cinnamon (Xorg), `over-listen-ai presentar` abre un segundo proceso de Cinnamon con una sola pantalla. También puedes abrir **Over Listen AI · Presentar** desde el menú de Mint. El escritorio de presentación usa una copia de tus ajustes de Cinnamon y de tus applets, el fondo visible al iniciar, el panel, el menú de aplicaciones y el escritorio de Nemo. Requiere Google Chrome y conserva su perfil de presentación bajo `${XDG_DATA_HOME:-~/.local/share}/over-listen-ai/presentacion/control`. La URL opcional se abre en otra pestaña de ese Chrome. En Meet, elige **Presentar ahora → Toda la pantalla** y selecciona la única miniatura. Meet forma parte de esa pantalla. Las aplicaciones que abras desde el menú de ese escritorio también aparecen en la presentación. El **Menú privado**, en la esquina superior derecha de Cinnamon, abre Terminal, Navegador B y Listen AI en tu escritorio local.

Para quitarlo, cierra la sesión y ejecuta `sudo apt remove over-listen-ai`. La configuración y el historial se guardan en los directorios XDG de tu usuario.

## Construir el paquete

Usa la misma base que el equipo destino. El C de Overlay se compila contra las bibliotecas de esa base y la extensión de detección de voz se ajusta al ABI de su Python. El script genera un archivo por base, todos para `amd64`.

| Equipo destino | Base de compilación | Sufijo del paquete |
| --- | --- | --- |
| Linux Mint 22.x, Ubuntu 24.04 | Noble | `+noble_amd64.deb` |
| Debian 13, LMDE 7 | Trixie | `+trixie_amd64.deb` |
| Debian 12 | Bookworm | `+bookworm_amd64.deb` |

En la base correspondiente, instala las herramientas de compilación y ejecuta el script desde este repositorio.

```sh
sudo apt install build-essential pkg-config dpkg-dev python3-pip ca-certificates \
  libx11-dev libxcomposite-dev libxrender-dev libxdamage-dev libxfixes-dev \
  libxft-dev libpng-dev libgtk-3-dev libwebkit2gtk-4.1-dev
./build-deb.sh
```

El script admite una versión opcional y deja el paquete en `dist/`. `apt install ./archivo.deb` resuelve PyQt6, GTK, Xephyr, Xvfb y las demás dependencias de la base. Las dependencias Python de Listen AI se incluyen en la compilación con versiones y hashes fijados. En los equipos destino basta con instalar el archivo mediante APT.
