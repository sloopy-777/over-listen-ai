# Especificación: capa de composición de salida virtual

**Versión:** 1.0.0
**Estado:** normativa

Este documento es la fuente de verdad del modelo (nodos y lista), de la composición y de la API de control. `api.md` y `README.md` lo explican y lo desarrollan, pero no lo amplían. Si discrepan de este documento, manda este documento y la discrepancia es un defecto de los otros.

Las reglas tienen identificador (`M1`, `L2`, `C5`…) para poder citarlas desde el código y desde los tests. El esquema de la sección 7 es normativo y se lee directamente desde este fichero.

---

## 1. Versionado

- **V1.** La especificación sigue versionado semántico `MAYOR.MENOR.PARCHE`:
  - **MAYOR:** cambio incompatible. Una petición o un perfil válidos dejan de serlo, una respuesta pierde o cambia el tipo de un campo, o cambia el significado de una regla.
  - **MENOR:** adición compatible. Una operación nueva, un campo nuevo en una respuesta, un tipo de nodo nuevo o un valor nuevo de `target`.
  - **PARCHE:** aclaraciones sin efecto en el comportamiento.
- **V2.** El backend declara la versión que implementa en `spec_version`, dentro de las respuestas de `ping` y `status`. Esa versión coincide con la de este documento.
- **V3.** El formato de perfil tiene su propio número entero (`"version": 1`). Solo cambia cuando un perfil guardado deja de poder cargarse tal cual.
- **V4.** Todo cambio de versión añade una entrada al historial (sección 9).

## 2. Nomenclatura

- **N1.** Ni el código ni la documentación nombran aplicaciones concretas. Esto incluye nombres de ficheros, identificadores, comentarios, mensajes, ejemplos, perfiles, tests y datos de prueba.
- **N2.** Los ejemplos usan el vocabulario genérico **"ventana"**, **"región"**, **"cámara"** y **"micrófono"**, además de "fondo" y "notas" para las capas propias. Cuando un ejemplo necesita un `WM_CLASS`, usa `ventana` o `ventana-<sufijo>`.
- **N3.** Los comentarios explican la composición, no casos de uso.
- **N4.** `tests/vocab.py` comprueba N2 con una lista de términos permitidos, sin lista de prohibidos: una lista de prohibidos tendría que nombrar aplicaciones y violaría N1. Las clases de ventana, los nombres de nodo de los perfiles y las clases de las ventanas de prueba tienen que pertenecer al vocabulario permitido. N1 y N3 se verifican además en revisión.

## 3. Modelo

### 3.1 Nodo

- **M1.** Un nodo tiene estas propiedades persistentes. Son las que se guardan en un perfil.

| Propiedad    | Tipo                           | Defecto     | Restricción |
|--------------|--------------------------------|-------------|-------------|
| `type`       | tipo de nodo (M3)              | —           | obligatoria al crear |
| `name`       | string                         | `""`        | libre |
| `target`     | string                         | `""`        | sintaxis según el tipo (M4) |
| `z`          | entero                         | arriba      | ver L2 |
| `opacity`    | número                         | `1`         | `0 ≤ opacity ≤ 1` |
| `enabled`    | booleano                       | `true`      | |
| `x`, `y`     | entero o `null`                | `null`      | `|v| ≤ 32767`; `null` = posición natural |
| `w`, `h`     | entero                         | `0`         | `0..16384`; `0` = tamaño natural |
| `color`      | `""` o `#rgb`/`#rrggbb`/`#rrggbbaa` | `""`   | |
| `background` | igual que `color`              | `""`        | |
| `font`       | patrón de fuente               | `""` (Sans-24) | |

- **M2.** `id` es un entero que asigna el backend. Es único entre los nodos y no se reutiliza mientras el backend siga en marcha. No forma parte del perfil.
- **M3.** Tipos: `window`, `region`, `pattern`, `image`, `text`, `web`, `video` y `audio`.
- **M4.** Sintaxis de `target` y significado de `w`/`h` para cada tipo:

| Tipo      | `target` | `w`/`h` |
|-----------|----------|---------|
| `window`  | `0x…` o un número (XID); `xid:<id>`; `class:<WM_CLASS>`; una palabra suelta equivale a `class:` | escalan |
| `region`  | `WxH+X+Y` o `X,Y,W,H` | escalan |
| `pattern` | `bars`, `checker`, `grid`, `gradient` o un color | generan (por defecto: el tamaño del display) |
| `image`   | ruta a PNG, PAM (P7) o PPM/PGM (P6/P5) | escalan |
| `text`    | texto; `\n` separa líneas | generan (por defecto: el tamaño del texto) |
| `web`     | URL | generan (por defecto: 1280×720) |
| `video`   | ruta de un dispositivo V4L2 (cámara) | piden el tamaño al dispositivo (por defecto 640×480) y escalan al mostrar |
| `audio`   | nombre de una fuente del servidor de sonido (micrófono o monitor), o `default` | sin efecto; `opacity` es la ganancia |

- **M5.** Estado de ejecución, que solo aparece en las respuestas:
  - `off`: deshabilitado; el nodo no retiene recursos.
  - `pending`: habilitado, pero el target todavía no está disponible.
  - `active`: contribuye a la salida.
  - `inert`: el target no es válido.

  `reason` explica los estados `pending` e `inert`. `source` describe la fuente: tamaño `w`/`h` y posición natural `x`/`y` en píxeles, y `ready`, que indica si ya entregó un frame.
- **M6.** Un nodo `inert` nunca impide componer a los demás.

### 3.2 Lista

- **L1.** La lista se compone de atrás hacia delante en orden `z` ascendente.
- **L2.** Después de cualquier operación, los valores `z` son exactamente `0..n-1`. Ante un empate, el desempate es por `id`.
- **L3.** `add` sin `z` coloca el nodo arriba del todo. Con `z = k`, lo inserta en la posición `k` y desplaza hacia arriba los demás. Lo mismo vale para un `set` que cambie `z`.
- **L4.** `move` lleva un nodo a la posición `z` indicada; los valores fuera de rango se ajustan al extremo.
- **L5.** `reorder` recibe una permutación de todos los ids, del fondo hacia delante. Cualquier otra lista se rechaza.
- **L6.** `remove` y `clear` renumeran según L2.
- **L7.** Una lista admite como máximo 256 nodos.

## 4. Composición

- **C1.** Una captura del root del display virtual devuelve exactamente la composición. Ninguna ventana fuera de la lista aparece en ella.
- **C2.** Solo se redirigen las ventanas enlazadas a un nodo, o todas mientras haya un nodo `region` habilitado (C9). Las demás quedan sin redirigir bajo la superposición, sin coste adicional para el servidor. Igual que bajo cualquier ventana opaca, no reciben `Expose` hasta que se componen.
- **C3.** El fondo es negro opaco. Cada nodo `active` se compone con el operador *Over*, multiplicado por su `opacity`, en el orden de L1.
- **C4.** Posición: si `x`/`y` valen `null`, se usa la posición natural: la de la ventana, la de la región, o `0` en el resto de tipos. Si `w`/`h` difieren del tamaño de la fuente en los tipos que escalan, se reescala con filtro bilineal.
- **C5.** Solo se recompone ante: `Damage`, `ConfigureNotify`, `MapNotify` o `UnmapNotify` de una ventana enlazada; un frame de cámara; o un cambio en la lista o en un estado. Una ventana fuera de la lista nunca provoca un composite.
- **C6.** Un composite se limita al área modificada (el daño, más la posición anterior y la nueva de cada nodo afectado). El resultado es idéntico al de recomponer la salida entera.
- **C7.** Antes de servir un frame se valida:
  - que la salida coincida con el root en ancho, alto, profundidad y visual;
  - que cada ventana tenga un formato Render para su visual y que su pixmap coincida con ella en ancho, alto y profundidad;
  - que cada frame de cámara esté completo y no venga marcado como erróneo.

  Si una comprobación falla, el nodo pasa a `inert` (o se descarta ese frame) y se aplica M6.
- **C8.** Enlace de ventanas:
  - Un XID se resuelve a su ventana de nivel superior. Si esa ventana se destruye, el nodo pasa a `inert`.
  - `class:` enlaza la ventana mapeada más alta cuyo nombre o clase de `WM_CLASS` coincida. Cuando esa ventana desaparece, el nodo enlaza otra que coincida o queda `pending`.
- **C9.** Un nodo `region` muestra su rectángulo tal como se vería el display sin la lista, con todas las ventanas. Mientras exista uno habilitado, se redirigen todas las ventanas de nivel superior.
- **C10.** Audio:
  - Los nodos `audio` habilitados se mezclan en un sink virtual (por defecto `vout_mix`), cada uno con ganancia `opacity`. La mezcla se lee de `<sink>.monitor`.
  - El backend crea el sink cuando hace falta y, al salir, descarga lo que haya creado, incluso si pierde el display.
- **C11.** Vista web: el backend ejecuta `<auxiliar> --class <clase-única> --size WxH <URL>` en el display virtual y compone la ventana que tenga esa clase. Si el auxiliar falla o termina, el nodo pasa a `inert`.
- **C12.** No se intercepta ningún proceso: ni `LD_PRELOAD` ni inyección de ningún tipo. Una captura dirigida al XID de una ventana concreta queda fuera del alcance de C1.

## 5. API de control

- **A1.** La API se sirve por un socket UNIX de tipo stream con permisos `0600`. Ruta por defecto: `$XDG_RUNTIME_DIR/vout.sock`.
- **A2.** Una petición es un objeto JSON en una sola línea. Cada petición recibe exactamente una respuesta, en una línea y en el mismo orden. Si la petición trae `seq`, la respuesta lo devuelve sin cambios.
- **A3.** Una respuesta es `{"ok":true, …resultado…}` o `{"ok":false,"error":"…"}`. Un JSON mal formado, una `op` desconocida, un parámetro que falta o un valor fuera de rango producen siempre `ok:false`.
- **A4.** Las peticiones son atómicas: una petición rechazada no modifica nada. Tanto en `set` como en `load` se valida todo antes de aplicar.
- **A5.** Conversión de valores: los números se aceptan como número JSON o como texto; `""` y `null` en `x`/`y` equivalen a la posición natural; los booleanos admiten `true`/`false`/`1`/`0`, también como texto.
- **A6.** Las propiedades desconocidas dentro de `node`/`props` se rechazan. Los miembros de la petición que la `op` no define se ignoran.
- **A7.** Después de `subscribe`, la conexión recibe `{"event":"changed","serial":N}` en cada cambio visible por la API. Los cambios seguidos pueden llegar agrupados en un solo evento.
- **A8.** Límites: 32 clientes simultáneos, 4 MiB por línea y 256 nodos (L7).
- **A9.** Estas son todas las operaciones. Coinciden con el esquema de la sección 7, con `ctl -l` y con `api.md`:

| op          | parámetros                        | resultado |
|-------------|-----------------------------------|-----------|
| `ping`      | —                                 | `spec_version` |
| `list`      | —                                 | `nodes`, `serial` |
| `get`       | `id`                              | `node` |
| `add`       | `node`                            | `id`, `node` |
| `remove`    | `id`                              | — |
| `enable`    | `id`                              | `node` |
| `disable`   | `id`                              | `node` |
| `set`       | `id`, `props`                     | `node` |
| `reorder`   | `order`                           | — |
| `move`      | `id`, `z`                         | `node` |
| `clear`     | —                                 | — |
| `save`      | `path` (opcional)                 | `profile` si no se da `path` |
| `load`      | `path` o `profile`                | — |
| `windows`   | —                                 | `windows` |
| `types`     | —                                 | `types` |
| `targets`   | `type`                            | `hint`, `targets` |
| `status`    | —                                 | `spec_version`, `display`, `width`, `height`, `depth`, `audio_sink`, `nodes`, `active`, `pending`, `inert`, `frames`, `last_composite_ms`, `serial` |
| `subscribe` | —                                 | `serial`; después, eventos (A7) |

- **A10.** `ctl` es un cliente fino. `ctl <op> clave=valor…` construye la petición: un valor que sea JSON válido se envía tal cual, y cualquier otro como string. `ctl -n` muestra la petición sin enviarla y `ctl -l` lista las operaciones de A9.

## 6. Perfiles

- **P1.** Un perfil es `{"version":1,"nodes":[…]}`. Cada nodo contiene sus propiedades persistentes (M1); `color`, `background` y `font` se omiten cuando están vacías.
- **P2.** `load` ignora los campos de ejecución (`id`, `state`, `reason`, `source`), así que la salida de `list` también sirve como perfil.
- **P3.** `load` es atómico (A4): si algún nodo no es válido, la lista no cambia.
- **P4.** `save` con `path` escribe primero un fichero temporal y después lo renombra.

## 7. Esquema normativo

Es un subconjunto de JSON Schema: `type`, `enum`, `const`, `pattern`, `minimum`, `maximum`, `properties`, `required`, `additionalProperties`, `items`, `allOf`, `anyOf` y `$ref` a `#/definitions/…`.

Para cada operación, `ops.<op>` define:

- **`params`:** los miembros de la petición, además de `op` y `seq`.
- **`required`:** los parámetros obligatorios.
- **`required_any`** (opcional): parámetros de los que debe aparecer al menos uno.
- **`result`:** los miembros de la respuesta, además de `ok` y `seq`.
- **`result_required`:** los miembros que siempre aparecen en la respuesta.

Las respuestas no pueden contener miembros que no estén definidos aquí.

<!-- schema:begin -->
```json
{
  "spec_version": "1.0.0",
  "definitions": {
    "node_type": {"enum": ["window", "region", "pattern", "image", "text", "web", "video", "audio"]},
    "state": {"enum": ["off", "pending", "active", "inert"]},
    "color": {"type": "string", "pattern": "^(#([0-9a-fA-F]{3}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8}))?$"},
    "id": {"type": "integer", "minimum": 1},
    "num_in": {"type": ["number", "string"]},
    "opt_num_in": {"type": ["number", "string", "null"]},
    "bool_in": {"type": ["boolean", "number", "string"]},
    "str_in": {"type": ["string", "null"]},
    "props_in": {
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "type": {"$ref": "#/definitions/node_type"},
        "name": {"$ref": "#/definitions/str_in"},
        "target": {"$ref": "#/definitions/str_in"},
        "z": {"$ref": "#/definitions/num_in"},
        "opacity": {"$ref": "#/definitions/num_in"},
        "enabled": {"$ref": "#/definitions/bool_in"},
        "x": {"$ref": "#/definitions/opt_num_in"},
        "y": {"$ref": "#/definitions/opt_num_in"},
        "w": {"$ref": "#/definitions/opt_num_in"},
        "h": {"$ref": "#/definitions/opt_num_in"},
        "color": {"$ref": "#/definitions/str_in"},
        "background": {"$ref": "#/definitions/str_in"},
        "font": {"$ref": "#/definitions/str_in"}
      }
    },
    "node_in": {"allOf": [{"$ref": "#/definitions/props_in"}, {"required": ["type"]}]},
    "profile_node_in": {
      "type": "object",
      "required": ["type"],
      "additionalProperties": false,
      "properties": {
        "type": {"$ref": "#/definitions/node_type"},
        "name": {"$ref": "#/definitions/str_in"},
        "target": {"$ref": "#/definitions/str_in"},
        "z": {"$ref": "#/definitions/num_in"},
        "opacity": {"$ref": "#/definitions/num_in"},
        "enabled": {"$ref": "#/definitions/bool_in"},
        "x": {"$ref": "#/definitions/opt_num_in"},
        "y": {"$ref": "#/definitions/opt_num_in"},
        "w": {"$ref": "#/definitions/opt_num_in"},
        "h": {"$ref": "#/definitions/opt_num_in"},
        "color": {"$ref": "#/definitions/str_in"},
        "background": {"$ref": "#/definitions/str_in"},
        "font": {"$ref": "#/definitions/str_in"},
        "id": {},
        "state": {},
        "reason": {},
        "source": {}
      }
    },
    "profile_in": {
      "type": "object",
      "required": ["nodes"],
      "additionalProperties": false,
      "properties": {
        "version": {"type": "integer"},
        "nodes": {"type": "array", "items": {"$ref": "#/definitions/profile_node_in"}}
      }
    },
    "node": {
      "type": "object",
      "additionalProperties": false,
      "required": ["id", "type", "name", "target", "z", "opacity", "enabled", "x", "y", "w", "h",
                   "color", "background", "font", "state", "reason", "source"],
      "properties": {
        "id": {"$ref": "#/definitions/id"},
        "type": {"$ref": "#/definitions/node_type"},
        "name": {"type": "string"},
        "target": {"type": "string"},
        "z": {"type": "integer", "minimum": 0, "maximum": 255},
        "opacity": {"type": "number", "minimum": 0, "maximum": 1},
        "enabled": {"type": "boolean"},
        "x": {"type": ["integer", "null"], "minimum": -32767, "maximum": 32767},
        "y": {"type": ["integer", "null"], "minimum": -32767, "maximum": 32767},
        "w": {"type": "integer", "minimum": 0, "maximum": 16384},
        "h": {"type": "integer", "minimum": 0, "maximum": 16384},
        "color": {"$ref": "#/definitions/color"},
        "background": {"$ref": "#/definitions/color"},
        "font": {"type": "string"},
        "state": {"$ref": "#/definitions/state"},
        "reason": {"type": "string"},
        "source": {
          "type": "object",
          "additionalProperties": false,
          "required": ["w", "h", "x", "y", "ready"],
          "properties": {
            "w": {"type": "integer", "minimum": 0},
            "h": {"type": "integer", "minimum": 0},
            "x": {"type": "integer"},
            "y": {"type": "integer"},
            "ready": {"type": "boolean"}
          }
        }
      }
    },
    "profile_node": {
      "type": "object",
      "additionalProperties": false,
      "required": ["type", "name", "target", "z", "opacity", "enabled", "x", "y", "w", "h"],
      "properties": {
        "type": {"$ref": "#/definitions/node_type"},
        "name": {"type": "string"},
        "target": {"type": "string"},
        "z": {"type": "integer", "minimum": 0},
        "opacity": {"type": "number", "minimum": 0, "maximum": 1},
        "enabled": {"type": "boolean"},
        "x": {"type": ["integer", "null"]},
        "y": {"type": ["integer", "null"]},
        "w": {"type": "integer", "minimum": 0, "maximum": 16384},
        "h": {"type": "integer", "minimum": 0, "maximum": 16384},
        "color": {"$ref": "#/definitions/color"},
        "background": {"$ref": "#/definitions/color"},
        "font": {"type": "string"}
      }
    },
    "profile": {
      "type": "object",
      "additionalProperties": false,
      "required": ["version", "nodes"],
      "properties": {
        "version": {"const": 1},
        "nodes": {"type": "array", "items": {"$ref": "#/definitions/profile_node"}}
      }
    },
    "window": {
      "type": "object",
      "additionalProperties": false,
      "required": ["xid", "class", "title", "mapped", "x", "y", "w", "h", "depth"],
      "properties": {
        "xid": {"type": "string", "pattern": "^0x[0-9a-f]+$"},
        "class": {"type": "string"},
        "title": {"type": "string"},
        "mapped": {"type": "boolean"},
        "x": {"type": "integer"},
        "y": {"type": "integer"},
        "w": {"type": "integer", "minimum": 0},
        "h": {"type": "integer", "minimum": 0},
        "depth": {"type": "integer", "minimum": 1}
      }
    },
    "type_info": {
      "type": "object",
      "additionalProperties": false,
      "required": ["type", "hint", "props"],
      "properties": {
        "type": {"$ref": "#/definitions/node_type"},
        "hint": {"type": "string"},
        "props": {"type": "array", "items": {"enum": ["name", "target", "opacity", "x", "y", "w", "h",
                                                      "color", "background", "font"]}}
      }
    },
    "target": {
      "type": "object",
      "additionalProperties": false,
      "required": ["target", "label"],
      "properties": {"target": {"type": "string"}, "label": {"type": "string"}}
    },
    "error": {
      "type": "object",
      "additionalProperties": false,
      "required": ["ok", "error"],
      "properties": {"ok": {"const": false}, "error": {"type": "string"}, "seq": {}}
    },
    "event": {
      "type": "object",
      "additionalProperties": false,
      "required": ["event", "serial"],
      "properties": {"event": {"const": "changed"}, "serial": {"type": "integer", "minimum": 0}}
    },
    "semver": {"type": "string", "pattern": "^[0-9]+\\.[0-9]+\\.[0-9]+$"}
  },
  "ops": {
    "ping": {"params": {}, "required": [],
             "result": {"spec_version": {"$ref": "#/definitions/semver"}}, "result_required": ["spec_version"]},
    "list": {"params": {}, "required": [],
             "result": {"nodes": {"type": "array", "items": {"$ref": "#/definitions/node"}},
                        "serial": {"type": "integer", "minimum": 0}},
             "result_required": ["nodes", "serial"]},
    "get": {"params": {"id": {"type": "number"}}, "required": ["id"],
            "result": {"node": {"$ref": "#/definitions/node"}}, "result_required": ["node"]},
    "add": {"params": {"node": {"$ref": "#/definitions/node_in"}}, "required": ["node"],
            "result": {"id": {"$ref": "#/definitions/id"}, "node": {"$ref": "#/definitions/node"}},
            "result_required": ["id", "node"]},
    "remove": {"params": {"id": {"type": "number"}}, "required": ["id"], "result": {}, "result_required": []},
    "enable": {"params": {"id": {"type": "number"}}, "required": ["id"],
               "result": {"node": {"$ref": "#/definitions/node"}}, "result_required": ["node"]},
    "disable": {"params": {"id": {"type": "number"}}, "required": ["id"],
                "result": {"node": {"$ref": "#/definitions/node"}}, "result_required": ["node"]},
    "set": {"params": {"id": {"type": "number"}, "props": {"$ref": "#/definitions/props_in"}},
            "required": ["id", "props"],
            "result": {"node": {"$ref": "#/definitions/node"}}, "result_required": ["node"]},
    "reorder": {"params": {"order": {"type": "array", "items": {"type": "number"}}}, "required": ["order"],
                "result": {}, "result_required": []},
    "move": {"params": {"id": {"type": "number"}, "z": {"$ref": "#/definitions/num_in"}}, "required": ["id", "z"],
             "result": {"node": {"$ref": "#/definitions/node"}}, "result_required": ["node"]},
    "clear": {"params": {}, "required": [], "result": {}, "result_required": []},
    "save": {"params": {"path": {"type": "string"}}, "required": [],
             "result": {"profile": {"$ref": "#/definitions/profile"}}, "result_required": []},
    "load": {"params": {"path": {"type": "string"}, "profile": {"$ref": "#/definitions/profile_in"}}, "required": [],
             "required_any": ["path", "profile"],
             "result": {}, "result_required": []},
    "windows": {"params": {}, "required": [],
                "result": {"windows": {"type": "array", "items": {"$ref": "#/definitions/window"}}},
                "result_required": ["windows"]},
    "types": {"params": {}, "required": [],
              "result": {"types": {"type": "array", "items": {"$ref": "#/definitions/type_info"}}},
              "result_required": ["types"]},
    "targets": {"params": {"type": {"$ref": "#/definitions/node_type"}}, "required": ["type"],
                "result": {"hint": {"type": "string"},
                           "targets": {"type": "array", "items": {"$ref": "#/definitions/target"}}},
                "result_required": ["hint", "targets"]},
    "status": {"params": {}, "required": [],
               "result": {"spec_version": {"$ref": "#/definitions/semver"},
                          "display": {"type": "string"},
                          "width": {"type": "integer", "minimum": 1},
                          "height": {"type": "integer", "minimum": 1},
                          "depth": {"type": "integer", "minimum": 1},
                          "audio_sink": {"type": "string"},
                          "nodes": {"type": "integer", "minimum": 0},
                          "active": {"type": "integer", "minimum": 0},
                          "pending": {"type": "integer", "minimum": 0},
                          "inert": {"type": "integer", "minimum": 0},
                          "frames": {"type": "integer", "minimum": 0},
                          "last_composite_ms": {"type": "number", "minimum": 0},
                          "serial": {"type": "integer", "minimum": 0}},
               "result_required": ["spec_version", "display", "width", "height", "depth", "audio_sink",
                                   "nodes", "active", "pending", "inert", "frames", "last_composite_ms", "serial"]},
    "subscribe": {"params": {}, "required": [],
                  "result": {"serial": {"type": "integer", "minimum": 0}}, "result_required": ["serial"]}
  }
}
```
<!-- schema:end -->

## 8. Conformidad

| Test | Qué verifica |
|------|--------------|
| `test.sh` | Comportamiento de composición y del modelo de punta a punta: C1–C9, M6, L1–L6, P1–P3. Cada comprobación cita su regla. |
| `tests/api.py` | A1–A10 y la sección 7. Concretamente: que versión, operaciones y esquema coincidan en `SPEC.md`, `src/node.h`, `src/api.c`, `ctl -l` y `api.md`; que cada comando de `ctl` genere una petición válida según el esquema y reciba una respuesta válida; los errores de A3; la atomicidad de A4; y los eventos de A7. |
| `tests/vocab.py` | N2 y N4. |
| `bench.sh` | Coste de arranque frente a un display sin la capa. Mide, no valida. |

`make test` ejecuta los tres tests. Un cambio en el modelo o en la API tiene que hacerse primero en este documento, con su cambio de versión según V1; después se adaptan el código y los tests.

## 9. Historial

| Versión | Cambios |
|---------|---------|
| 1.0.0   | Primera versión normativa: modelo, lista, composición, API (18 operaciones), perfiles y nomenclatura. Se añade `spec_version` en `ping` y `status`. |
