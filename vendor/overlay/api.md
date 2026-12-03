# API de control

> Guía de uso de la API. La definición normativa (reglas, operaciones y esquema JSON) está en [SPEC.md](SPEC.md), versión 1.0.0; si este documento discrepa, manda SPEC.md. `tests/api.py` comprueba que ambos listan las mismas operaciones.

El backend expone una única API local. La GUI (`gui`) y la línea de órdenes (`ctl`) son clientes de esta API como cualquier otro: no guardan estado propio ni validan nada.

## Transporte

- Socket UNIX de tipo stream. Ruta por defecto: `$XDG_RUNTIME_DIR/vout.sock`. `run.sh` usa `$XDG_RUNTIME_DIR/vout-<display>.sock` y la exporta como `VOUT_SOCKET`. Se crea con permisos `0600`.
- `ctl -l` lista todas las operaciones y sus parámetros; `ctl -n <op> …` muestra la petición que enviaría sin conectarse.
- Una petición es un objeto JSON en una sola línea terminada en `\n`. Cada petición recibe exactamente una respuesta, también en una línea y en el mismo orden.
- Si la petición incluye `"seq"`, la respuesta lo devuelve sin cambios.
- Respuesta correcta: `{"ok":true, ...campos de la operación...}`.
- Error: `{"ok":false,"error":"mensaje"}`. Una petición rechazada no cambia nada: las propiedades se validan todas antes de aplicar ninguna.
- Límites: 32 clientes simultáneos, 4 MiB por línea, 256 nodos.

```sh
$ ctl list                                    # forma corta: op y luego clave=valor
$ ctl set id=2 props='{"opacity":0.5}'
$ echo '{"op":"list","seq":7}' | ctl          # JSON crudo, una petición por línea
$ ctl -f subscribe                            # se queda imprimiendo eventos
```

## Modelo de nodo

Un nodo es una fuente con su posición en la pila. La lista se compone de atrás hacia delante en orden `z` ascendente.

| Propiedad    | Tipo                 | Por defecto | Significado |
|--------------|----------------------|-------------|-------------|
| `id`         | entero (solo lectura)| asignado    | Identificador estable mientras el nodo exista. |
| `type`       | string               | obligatorio | `window`, `region`, `pattern`, `image`, `text`, `web`, `video` o `audio`. |
| `name`       | string               | `""`        | Etiqueta libre. |
| `target`     | string               | `""`        | Selector de la fuente; la sintaxis depende del tipo (ver abajo). |
| `z`          | entero               | arriba      | Posición en la pila, `0` = fondo. Se mantiene densa (`0..n-1`). |
| `opacity`    | número `0..1`        | `1`         | Opacidad en el composite; en nodos de audio es la ganancia. |
| `enabled`    | booleano             | `true`      | Un nodo deshabilitado no retiene ningún recurso. |
| `x`, `y`     | entero o `null`      | `null`      | Posición en la salida. `null` = posición natural (la de la ventana o la de la región; `0` para el resto). |
| `w`, `h`     | entero `0..16384`    | `0`         | Tamaño en la salida; `0` = tamaño natural. Ver la tabla de tipos para saber si escala o genera. |
| `color`      | `#rgb`, `#rrggbb`, `#rrggbbaa` | `""` | Color de texto o de primer plano del patrón. |
| `background` | igual que `color`    | `""`        | Fondo de la capa de texto, o segundo color del patrón. |
| `font`       | patrón de fuente     | `Sans-24`   | Fuente de la capa de texto (p. ej. `Sans-20`, `Mono:bold-16`). |

Campos de ejecución, que solo aparecen en las respuestas:

| Campo    | Significado |
|----------|-------------|
| `state`  | `off` (deshabilitado), `pending` (habilitado, el target aún no está disponible, p. ej. la ventana no está mapeada), `active` (se está componiendo), `inert` (target inválido: el composite lo salta). |
| `reason` | Explicación legible de `pending` o `inert`. |
| `source` | `{"w","h","x","y","ready"}`: tamaño y posición natural de la fuente; `ready` indica si ya entregó al menos un frame. |

**Conversión de valores.** Los números se aceptan como número JSON o como texto (`"0.5"`). En `x`/`y`, una cadena vacía equivale a `null`. Los booleanos admiten `true`/`false`/`1`/`0`, también como texto. La conversión la hace el backend, así que un cliente puede enviar el texto tal cual lo escribió el usuario.

## Tipos y sintaxis de `target`

| Tipo      | `target` | `w`/`h` | Notas |
|-----------|----------|---------|-------|
| `window`  | `0x1a00007` o `xid:<id>` para una ventana concreta; `class:<WM_CLASS>`, o una palabra suelta, para la primera ventana mapeada cuyo nombre o clase de `WM_CLASS` coincida | escalan | Si el XID es de una subventana, se compone su ventana de nivel superior. Un nodo por clase se vuelve a enlazar solo cuando su ventana desaparece y aparece otra de la misma clase. |
| `region`  | `WxH+X+Y` (o `X,Y,W,H`) del display | escalan | Muestra ese rectángulo tal como se vería el display sin la lista, con todas sus ventanas. |
| `pattern` | `bars`, `checker`, `grid`, `gradient` o un color `#rrggbb[aa]` | generan | Tamaño por defecto: el del display. `color` y `background` ajustan `checker`, `grid` y `gradient`. |
| `image`   | ruta a un PNG, PAM (P7) o PPM/PGM (P6/P5) | escalan | Se respeta el canal alfa. |
| `text`    | el texto de la nota; `\n` separa líneas | generan | Sin `w`/`h`, la caja se ajusta al texto. |
| `web`     | URL | generan | Tamaño de la vista; por defecto 1280×720. Ver *Vista web*. |
| `video`   | dispositivo V4L2, p. ej. `/dev/video0` (una cámara) | piden | Tamaño que se solicita al dispositivo (por defecto 640×480); el composite escala al tamaño que este acepte. |
| `audio`   | nombre de una fuente del servidor de sonido (un micrófono, o el monitor de una salida), o `default` | — | `opacity` es la ganancia (1 = 100 %). |

"Escalan" significa que la fuente se reescala con filtro bilineal al tamaño `w`×`h`. "Generan" significa que el contenido se genera directamente a ese tamaño, sin reescalar.

## Operaciones

Todas las peticiones llevan `"op"`. Cuando una respuesta incluye un nodo, tiene la forma del modelo anterior, con los campos de ejecución.

### `list`
Devuelve los nodos en orden de pila, del fondo hacia delante.
```json
{"op":"list"}
{"ok":true,"nodes":[{"id":1,"type":"pattern","name":"fondo","target":"#1e1e1e","z":0,"opacity":1,"enabled":true,"x":null,"y":null,"w":0,"h":0,"color":"","background":"","font":"","state":"active","reason":"","source":{"w":1920,"h":1080,"x":0,"y":0,"ready":true}}],"serial":11}
```

### `get`
```json
{"op":"get","id":2}
{"ok":true,"node":{"id":2,"type":"window","target":"class:ventana","state":"active", "...":"..."}}
```

### `add`
`node` lleva las propiedades; `type` es obligatorio. Sin `z`, el nodo se añade arriba del todo; con `z`, se inserta en esa posición.
```json
{"op":"add","node":{"type":"window","target":"class:ventana","name":"ventana"}}
{"ok":true,"id":4,"node":{"id":4,"state":"pending","reason":"no mapped window with class \"ventana\"", "...":"..."}}
```

### `remove`
```json
{"op":"remove","id":4}
{"ok":true}
```

### `enable` / `disable`
```json
{"op":"disable","id":2}
{"ok":true,"node":{"id":2,"enabled":false,"state":"off", "...":"..."}}
```

### `set`
Cambia cualquier subconjunto de propiedades, incluido `type`. Es atómico: si un valor no es válido, no se aplica ninguno.
```json
{"op":"set","id":3,"props":{"opacity":0.5,"x":40,"y":"40"}}
{"ok":true,"node":{"...":"..."}}
{"op":"set","id":3,"props":{"opacity":"abc"}}
{"ok":false,"error":"\"opacity\" must be a number"}
```

### `reorder`
Fija la pila completa. `order` debe incluir cada id exactamente una vez, empezando por el fondo.
```json
{"op":"reorder","order":[3,1,2]}
{"ok":true}
```

### `move`
Mueve un nodo a la posición `z` (`0` = fondo) y desplaza los demás.
```json
{"op":"move","id":1,"z":2}
{"ok":true,"node":{"id":1,"z":2, "...":"..."}}
```

### `clear`
Elimina todos los nodos.

### `save`
Con `path`, escribe el perfil en ese fichero de forma atómica: primero un temporal y después `rename`. Sin `path`, lo devuelve en la respuesta.
```json
{"op":"save","path":"/home/usuario/perfil.json"}
{"ok":true}
{"op":"save"}
{"ok":true,"profile":{"version":1,"nodes":[ ... ]}}
```

### `load`
Sustituye la lista completa, ya sea desde un fichero (`path`) o desde un perfil incluido en la petición (`profile`); uno de los dos es obligatorio. Antes de tocar la lista se validan todos los nodos; si alguno falla, la lista actual se queda como estaba.
```json
{"op":"load","path":"profiles/example.json"}
{"op":"load","profile":{"nodes":[{"type":"pattern","target":"bars"}]}}
```

### `windows`
Lista las ventanas de nivel superior del display (estén o no en la lista), de la más alta a la más baja.
```json
{"op":"windows"}
{"ok":true,"windows":[{"xid":"0x400001","class":"ventana","title":"ventana","mapped":true,"x":10,"y":120,"w":200,"h":100,"depth":24}]}
```

### `types`
Para cada tipo, devuelve las propiedades que tienen efecto y una pista sobre la sintaxis de `target`. La GUI construye sus campos a partir de esta respuesta.
```json
{"op":"types"}
{"ok":true,"types":[{"type":"window","hint":"XID (0x...), xid:<id> or class:<WM_CLASS>; ...","props":["name","target","opacity","x","y","w","h"]}, "..."]}
```

### `targets`
Devuelve los valores de `target` disponibles ahora para un tipo: ventanas mapeadas, dispositivos `/dev/video*`, fuentes de sonido, patrones…
```json
{"op":"targets","type":"window"}
{"ok":true,"hint":"...","targets":[{"target":"class:ventana","label":"class:ventana (ventana)"},{"target":"0x400001","label":"0x400001 ventana 200x100+10+120"}]}
```

### `status`
```json
{"op":"status"}
{"ok":true,"spec_version":"1.0.0","display":":1","width":1920,"height":1080,"depth":24,"audio_sink":"vout_mix","nodes":3,"active":3,"pending":0,"inert":0,"frames":2,"last_composite_ms":0.009,"serial":11}
```
`spec_version` es la versión de SPEC.md que implementa el backend. `frames` cuenta los composites hechos desde el arranque y `serial` aumenta con cada cambio visible por la API.

### `subscribe`
Convierte la conexión en receptora de eventos. Responde `{"ok":true,"serial":N}` y, a partir de ahí, envía una línea por cada cambio de la lista o del estado de algún nodo:
```json
{"event":"changed","serial":12}
```
Un evento no incluye el contenido del cambio: el cliente vuelve a pedir `list`. Si hay varios cambios seguidos, pueden llegar agrupados en un solo evento.

### `ping`
Responde `{"ok":true,"spec_version":"1.0.0"}`.

## Perfiles

Un perfil es JSON con la lista de nodos y solo sus propiedades persistentes, un nodo por línea:

```json
{"version":1,"nodes":[
  {"type":"pattern","name":"fondo","target":"#1e1e1e","z":0,"opacity":1,"enabled":true,"x":null,"y":null,"w":0,"h":0},
  {"type":"window","name":"ventana","target":"class:ventana","z":1,"opacity":1,"enabled":true,"x":null,"y":null,"w":0,"h":0},
  {"type":"text","name":"notas","target":"Notas","z":2,"opacity":0.9,"enabled":true,"x":24,"y":24,"w":0,"h":0,"color":"#ffffff","background":"#00000099","font":"Sans-20"}
]}
```

Al cargar se ignoran los campos de ejecución (`id`, `state`, `reason`, `source`), así que la salida de `list` también sirve como perfil. Los ids se asignan de nuevo.

## Composición

- **Superficie.** La ventana de superposición de Composite cubre todo el root y queda por encima de cualquier otra ventana. El framebuffer solo contiene lo que pinta el backend, de modo que cualquier captura del root devuelve exactamente la composición.
- **Ventanas en la lista.** Solo se redirigen (`CompositeRedirectManual`) las ventanas enlazadas a un nodo. El composite lee su pixmap con XRender, en orden `z` y con su opacidad.
- **Ventanas fuera de la lista.** No se redirigen. Quedan debajo de la superposición, totalmente tapadas, así que no llegan al framebuffer y el servidor no reserva memoria fuera de pantalla para ellas: arrancarlas cuesta lo mismo que en un display sin la capa. Igual que bajo cualquier ventana opaca, no reciben `Expose` hasta que se componen. Al añadirlas a la lista se redirigen, reciben `Expose` y se pintan.
- **Cuándo se recompone.** Ante `Damage`, `ConfigureNotify`, `MapNotify` o `UnmapNotify` de una ventana enlazada, ante un frame nuevo de una cámara, o ante un cambio en la lista. Una ventana que no está en la lista no provoca ningún composite. Cada composite se limita al área que cambió (el daño, más la posición anterior y la nueva de un nodo); el ritmo máximo se fija con `backend -r` (60 por defecto).
- **Validación.** El frame de salida debe coincidir con el root en ancho, alto, profundidad y visual. De cada ventana se comprueba que tenga un formato Render para su visual y que el pixmap coincida en ancho, alto y profundidad con la ventana. Los frames de cámara cortos o marcados como erróneos se descartan. Si algo no cuadra, el nodo pasa a `inert` con su `reason` y el resto del composite sigue funcionando.
- **Región.** Mientras haya un nodo `region` habilitado, se redirigen todas las ventanas de nivel superior, porque la región tiene que poder leerlas. Ese coste solo se paga mientras exista la región.

## Audio

El primer nodo de audio crea un sink nulo, llamado `vout_mix` por defecto (se cambia con `backend -a`). Cada nodo de audio habilitado añade una conexión de bucle desde su fuente hacia ese sink, con la ganancia que indique `opacity`. El servidor de sonido mezcla todas las conexiones, y el resultado se lee del monitor del sink (`vout_mix.monitor`). Al deshabilitar o quitar un nodo se elimina su conexión. Al cerrar el backend, aunque sea porque se perdió el display, se descargan las conexiones y el sink que haya creado él mismo. Requiere `pactl` y un servidor de sonido compatible.

## Vista web

Un nodo `web` arranca un proceso auxiliar en el display virtual:

```
<helper> --class <clase-única> --size WxH <URL>
```

El auxiliar abre una ventana sin decoración que muestra la URL, con `WM_CLASS` igual a la clase recibida, y el nodo compone esa ventana. Por defecto se usa `webview`, que se compila junto al backend si hay WebKitGTK disponible. Cualquier programa que cumpla este mismo contrato puede sustituirlo con `backend -w <ruta>`. Al deshabilitar o quitar el nodo, el proceso termina. Si el auxiliar falla o sale, el nodo pasa a `inert`.

La otra forma de conectar un navegador es lanzarlo directamente en el display virtual (`DISPLAY=:N <navegador>`) y añadir su ventana como nodo `window`.

## Excepciones y límites

- **Sin intercepción de procesos.** Toda la captura se resuelve con el display virtual. No se usa `LD_PRELOAD` ni ningún otro mecanismo dentro de otros procesos, así que no hay excepciones que documentar en ese sentido.
- **Capturas dirigidas a una ventana.** La capa define lo que devuelve el root. Una captura dirigida al XID de una ventana concreta (`XGetImage` sobre esa ventana, o su pixmap) no pasa por el composite: devuelve lo que contenga esa ventana. En una ventana fuera de la lista, ese contenido es indefinido, porque nunca se pinta.
- **Cámaras.** Se aceptan los formatos YUYV, UYVY, RGB24, BGR24, BGR32/XBGR32/ABGR32 y GREY. Un dispositivo que solo ofrezca formatos comprimidos (MJPEG, H.264) queda `inert` y su `reason` indica el formato.
- **Menús y ventanas emergentes.** Son ventanas de nivel superior independientes. Solo se componen si están en la lista; un nodo por clase enlaza una sola ventana, la más alta.
