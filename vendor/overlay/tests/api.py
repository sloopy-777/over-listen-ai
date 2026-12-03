#!/usr/bin/env python3
"""API conformance against SPEC.md (rules A1-A10, section 7).

The schema is read from SPEC.md itself, so the specification stays the single
source of truth. Checks:
  * version and operation list agree across SPEC.md, src/node.h, src/api.c,
    `ctl -l` and api.md;
  * every ctl command produces a request valid under the schema (`ctl -n`)
    and gets a response valid under the schema from a live backend;
  * malformed / incomplete / out-of-range requests are rejected (A3) without
    side effects (A4); events after subscribe (A7); seq echo (A2).

Usage: python3 -I tests/api.py [build-dir]     (stdlib only)
"""
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(ROOT, "build")
CTL = os.path.join(BUILD, "ctl")

passed = failed = 0


def check(desc, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print(f"  ok    {desc}")
    else:
        failed += 1
        print(f"  FAIL  {desc}" + (f" ({detail})" if detail else ""))


def read(path):
    with open(os.path.join(ROOT, path), encoding="utf-8") as f:
        return f.read()


# ---------------------------------------------------------------- schema --

class Invalid(Exception):
    pass


class Validator:
    """Subset of JSON Schema used by SPEC.md section 7."""

    def __init__(self, root):
        self.root = root

    def resolve(self, ref):
        if not ref.startswith("#/"):
            raise ValueError(f"unsupported $ref {ref}")
        node = self.root
        for part in ref[2:].split("/"):
            node = node[part]
        return node

    @staticmethod
    def is_type(v, t):
        if t == "integer":
            return isinstance(v, int) and not isinstance(v, bool)
        if t == "number":
            return isinstance(v, (int, float)) and not isinstance(v, bool)
        return {"string": str, "boolean": bool, "null": type(None),
                "object": dict, "array": list}[t] is type(v)

    def validate(self, v, s, path="$"):
        if "$ref" in s:
            self.validate(v, self.resolve(s["$ref"]), path)
        for sub in s.get("allOf", []):
            self.validate(v, sub, path)
        if "anyOf" in s:
            errors = []
            for sub in s["anyOf"]:
                try:
                    self.validate(v, sub, path)
                    break
                except Invalid as e:
                    errors.append(str(e))
            else:
                raise Invalid(f"{path}: no alternative of anyOf matches ({'; '.join(errors)})")
        if "type" in s:
            types = s["type"] if isinstance(s["type"], list) else [s["type"]]
            if not any(self.is_type(v, t) for t in types):
                raise Invalid(f"{path}: {json.dumps(v)[:60]} is not {types}")
        if "const" in s and v != s["const"]:
            raise Invalid(f"{path}: expected {s['const']!r}")
        if "enum" in s and v not in s["enum"]:
            raise Invalid(f"{path}: {v!r} not in {s['enum']}")
        if "pattern" in s and isinstance(v, str) and not re.search(s["pattern"], v):
            raise Invalid(f"{path}: {v!r} does not match {s['pattern']}")
        if isinstance(v, (int, float)) and not isinstance(v, bool):
            if "minimum" in s and v < s["minimum"]:
                raise Invalid(f"{path}: {v} < {s['minimum']}")
            if "maximum" in s and v > s["maximum"]:
                raise Invalid(f"{path}: {v} > {s['maximum']}")
        if isinstance(v, dict):
            for k in s.get("required", []):
                if k not in v:
                    raise Invalid(f"{path}: missing {k!r}")
            props = s.get("properties", {})
            extra = s.get("additionalProperties", True)
            for k, val in v.items():
                if k in props:
                    self.validate(val, props[k], f"{path}.{k}")
                elif extra is False:
                    raise Invalid(f"{path}: unexpected member {k!r}")
                elif isinstance(extra, dict):
                    self.validate(val, extra, f"{path}.{k}")
        if isinstance(v, list) and "items" in s:
            for i, item in enumerate(v):
                self.validate(item, s["items"], f"{path}[{i}]")

    def ok(self, v, s):
        try:
            self.validate(v, s)
            return True, ""
        except Invalid as e:
            return False, str(e)


spec_text = read("SPEC.md")
m = re.search(r"<!-- schema:begin -->\s*```json\n(.*?)```\s*<!-- schema:end -->", spec_text, re.S)
SCHEMA = json.loads(m.group(1))
V = Validator(SCHEMA)
OPS = SCHEMA["ops"]


def request_schema(op):
    o = OPS[op]
    s = {"type": "object", "additionalProperties": False,
         "required": ["op"] + o["required"],
         "properties": {"op": {"const": op}, "seq": {}, **o["params"]}}
    if o.get("required_any"):
        s["anyOf"] = [{"required": [k]} for k in o["required_any"]]
    return s


def response_schema(op):
    o = OPS[op]
    return {"type": "object", "additionalProperties": False,
            "required": ["ok"] + o["result_required"],
            "properties": {"ok": {"const": True}, "seq": {}, **o["result"]}}


ERROR = {"$ref": "#/definitions/error"}

# ------------------------------------------------------- static agreement --

print("== versión y lista de operaciones (V2, A9, A10)")
spec_version = re.search(r"\*\*Versión:\*\*\s*(\d+\.\d+\.\d+)", spec_text).group(1)
check("el esquema declara la misma versión que SPEC.md", SCHEMA["spec_version"] == spec_version,
      f"{SCHEMA['spec_version']} != {spec_version}")
hdr = re.search(r'#define SPEC_VERSION "([^"]+)"', read("src/node.h")).group(1)
check("src/node.h implementa la versión de SPEC.md", hdr == spec_version, f"{hdr} != {spec_version}")
history = spec_text[spec_text.index("## 9."):]
check("el historial tiene una entrada para la versión actual", f"| {spec_version} " in history)

schema_ops = set(OPS)
a9 = spec_text[spec_text.index("**A9.**"):spec_text.index("**A10.**")]
table_ops = set(re.findall(r"^\| `(\w+)`", a9, re.M))
check("la tabla A9 lista las mismas operaciones que el esquema", table_ops == schema_ops,
      f"{sorted(table_ops ^ schema_ops)}")
code_ops = set(re.findall(r'strcmp\(op, "(\w+)"\)', read("src/api.c")))
check("src/api.c atiende exactamente las operaciones del esquema", code_ops == schema_ops,
      f"{sorted(code_ops ^ schema_ops)}")
doc_ops = set()
for line in read("api.md").splitlines():
    if line.startswith("### "):
        doc_ops.update(re.findall(r"`(\w+)`", line))
check("api.md documenta exactamente las operaciones del esquema", doc_ops == schema_ops,
      f"{sorted(doc_ops ^ schema_ops)}")
ctl_list = subprocess.run([CTL, "-l"], capture_output=True, text=True).stdout.splitlines()
ctl_ops = {}
for line in ctl_list:
    name, _, synopsis = line.partition(" ")
    ctl_ops[name] = set(re.findall(r"(\w+)=", synopsis))
check("ctl -l lista exactamente las operaciones del esquema", set(ctl_ops) == schema_ops,
      f"{sorted(set(ctl_ops) ^ schema_ops)}")
for op in sorted(schema_ops & set(ctl_ops)):
    check(f"ctl -l {op}: parámetros = esquema", ctl_ops[op] == set(OPS[op]["params"]),
          f"{sorted(ctl_ops[op])} vs {sorted(OPS[op]['params'])}")

# ------------------------------------------------------------- live run --

tmp = tempfile.mkdtemp(prefix="vout-api-", dir=os.environ.get("XDG_RUNTIME_DIR") or "/tmp")
sock = os.path.join(tmp, "s")
procs = []


def cleanup():
    for p in reversed(procs):
        if p.poll() is None:
            p.send_signal(signal.SIGTERM)
            try:
                p.wait(3)
            except subprocess.TimeoutExpired:
                p.kill()
    shutil.rmtree(tmp, ignore_errors=True)


try:
    r, w = os.pipe()
    procs.append(subprocess.Popen(["Xvfb", "-displayfd", str(w), "-noreset", "-screen", "0", "640x480x24",
                                   "-nolisten", "tcp"], pass_fds=(w,),
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    os.close(w)
    display = ":" + os.read(r, 32).decode().strip()
    os.close(r)
    env = dict(os.environ, DISPLAY=display)
    procs.append(subprocess.Popen([os.path.join(BUILD, "backend"), "-d", display, "-s", sock],
                                  stderr=subprocess.DEVNULL))
    procs.append(subprocess.Popen([os.path.join(BUILD, "probe"), "window", "-c", "ventana-a",
                                   "-g", "120x80+10+10"], env=env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    for _ in range(200):
        if os.path.exists(sock) and subprocess.run([CTL, "-q", "-s", sock, "ping"]).returncode == 0:
            break
        time.sleep(0.02)
    time.sleep(0.2)

    def dry(args):
        out = subprocess.run([CTL, "-n", *args], capture_output=True, text=True)
        return json.loads(out.stdout)

    def send(args):
        out = subprocess.run([CTL, "-s", sock, *args], capture_output=True, text=True)
        return json.loads(out.stdout.splitlines()[0])

    covered = set()

    def ok_case(desc, args):
        """A ctl command that must succeed: request and response per schema."""
        req = dry(args)
        op = req.get("op")
        good, why = V.ok(req, request_schema(op)) if op in OPS else (False, f"op {op!r} not in schema")
        check(f"{desc}: petición conforme", good, why)
        resp = send(args)
        good, why = V.ok(resp, response_schema(op)) if op in OPS else (False, "")
        check(f"{desc}: respuesta conforme", good, why or json.dumps(resp)[:120])
        covered.add(op)
        return resp

    def err_case(desc, args, schema_invalid):
        """A ctl command that must be rejected with a conforming error (A3).
        schema_invalid: the request already violates the schema (so the
        schema and the backend agree), or is valid but semantically wrong."""
        req = dry(args)
        op = req.get("op")
        if schema_invalid is not None:
            good, _ = V.ok(req, request_schema(op)) if op in OPS else (False, "")
            check(f"{desc}: el esquema {'rechaza' if schema_invalid else 'admite'} la petición",
                  good != schema_invalid)
        resp = send(args)
        good, why = V.ok(resp, ERROR)
        check(f"{desc}: error conforme", good, why or json.dumps(resp)[:120])
        return resp

    def ids():
        return [n["id"] for n in send(["list"])["nodes"]]

    print("== comandos de ctl: petición y respuesta según el esquema")
    r = ok_case("ping", ["ping"])
    check("ping: spec_version es la de SPEC.md", r.get("spec_version") == spec_version)
    r = ok_case("status", ["status"])
    check("status: spec_version es la de SPEC.md", r.get("spec_version") == spec_version)
    ok_case("types", ["types"])
    r = ok_case("windows", ["windows"])
    check("windows: incluye la ventana de prueba", any(w["class"] == "ventana-a" for w in r["windows"]))
    r = ok_case("targets", ["targets", "type=window"])
    check("targets: sugiere class:ventana-a", any(t["target"] == "class:ventana-a" for t in r["targets"]))
    r = ok_case("add ventana", ["add", 'node={"type":"window","target":"class:ventana-a","name":"ventana"}'])
    id_win = r["id"]
    r = ok_case("add fondo en z=0 (L3)", ["add", 'node={"type":"pattern","target":"#202020","name":"fondo","z":0}'])
    id_bg = r["id"]
    check("add con z=0 inserta al fondo (L3)", r["node"]["z"] == 0)
    r = ok_case("add notas con valores en texto (A5)",
                ["add", 'node={"type":"text","target":"notas","x":"10","y":"","opacity":"0.5","enabled":"true"}'])
    id_txt = r["id"]
    check("conversión A5 aplicada", r["node"]["x"] == 10 and r["node"]["y"] is None and r["node"]["opacity"] == 0.5)
    r = ok_case("list", ["list"])
    check("list: z denso 0..n-1 (L2)", [n["z"] for n in r["nodes"]] == list(range(len(r["nodes"]))))
    ok_case("get", ["get", f"id={id_win}"])
    r = ok_case("set", ["set", f"id={id_txt}", 'props={"opacity":1,"x":null}'])
    check("set aplica las propiedades", r["node"]["opacity"] == 1 and r["node"]["x"] is None)
    r = ok_case("disable", ["disable", f"id={id_win}"])
    check("disable deja el nodo en off (M5)", r["node"]["state"] == "off" and not r["node"]["enabled"])
    r = ok_case("enable", ["enable", f"id={id_win}"])
    check("enable vuelve a enlazar la ventana", r["node"]["enabled"] and r["node"]["state"] == "active")
    r = ok_case("move", ["move", f"id={id_txt}", "z=0"])
    check("move lleva el nodo a z=0 (L4)", r["node"]["z"] == 0)
    r = ok_case("move fuera de rango", ["move", f"id={id_txt}", "z=99"])
    check("move ajusta al extremo (L4)", r["node"]["z"] == len(ids()) - 1)
    order = list(reversed(ids()))
    ok_case("reorder", ["reorder", f"order={json.dumps(order)}"])
    check("reorder aplica la permutación (L5)", ids() == order)
    r = ok_case("save sin path", ["save"])
    profile = r.get("profile")
    path = os.path.join(tmp, "perfil.json")
    ok_case("save con path", ["save", f"path={path}"])
    with open(path) as f:
        saved = json.load(f)
    good, why = V.ok(saved, {"$ref": "#/definitions/profile"})
    check("el fichero guardado es un perfil conforme (P1)", good, why)
    check("el fichero y la respuesta contienen el mismo perfil", saved == profile)
    ok_case("load path", ["load", f"path={path}"])
    check("load restaura el número de nodos", len(ids()) == len(profile["nodes"]))
    listing = send(["list"])
    ok_case("load profile en línea (salida de list, P2)",
            ["load", "profile=" + json.dumps({"nodes": listing["nodes"]})])
    check("load de la salida de list conserva los nodos", len(ids()) == len(listing["nodes"]))
    ok_case("remove", ["remove", f"id={ids()[0]}"])
    check("remove renumera (L6)", [n["z"] for n in send(["list"])["nodes"]] == list(range(len(ids()))))
    ok_case("clear", ["clear"])
    check("clear vacía la lista", ids() == [])

    # subscribe + event (A7), and seq echo (A2): raw socket
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock)
    f = s.makefile("rw")
    sub = {"op": "subscribe", "seq": "s-1"}
    good, why = V.ok(sub, request_schema("subscribe"))
    check("subscribe: petición conforme", good, why)
    f.write(json.dumps(sub) + "\n")
    f.flush()
    resp = json.loads(f.readline())
    good, why = V.ok(resp, response_schema("subscribe"))
    check("subscribe: respuesta conforme", good, why)
    check("seq se devuelve sin cambios (A2)", resp.get("seq") == "s-1")
    covered.add("subscribe")
    send(["add", 'node={"type":"pattern","target":"#000000"}'])
    s.settimeout(2)
    ev = json.loads(f.readline())
    good, why = V.ok(ev, {"$ref": "#/definitions/event"})
    check("tras un cambio llega un evento conforme (A7)", good, why)
    check("el serial del evento es posterior al de subscribe", ev.get("serial", 0) > resp.get("serial", 0))
    s.close()
    send(["clear"])

    check("todas las operaciones del esquema tienen un caso de éxito",
          covered == schema_ops, f"sin cubrir: {sorted(schema_ops - covered)}")

    print("== rechazos (A3) y atomicidad (A4)")
    r = send(["add", 'node={"type":"text","target":"notas"}'])
    id_txt = r["id"]
    err_case("get sin id", ["get"], True)
    err_case("get de un id inexistente", ["get", "id=9999"], False)
    err_case("add sin node", ["add"], True)
    err_case("add sin type", ["add", 'node={"target":"x"}'], True)
    err_case("add con tipo desconocido", ["add", 'node={"type":"otro"}'], True)
    err_case("add con propiedad desconocida (A6)", ["add", 'node={"type":"text","tamaño":3}'], True)
    err_case("remove sin id", ["remove"], True)
    err_case("enable sin id", ["enable"], True)
    err_case("disable sin id", ["disable"], True)
    err_case("set sin props", ["set", f"id={id_txt}"], True)
    err_case("set sin id", ["set", 'props={"opacity":1}'], True)
    err_case("set con propiedad desconocida (A6)", ["set", f"id={id_txt}", 'props={"tamaño":3}'], True)
    before = send(["get", f"id={id_txt}"])["node"]
    err_case("set con opacidad fuera de rango", ["set", f"id={id_txt}", 'props={"opacity":0.2,"w":-5}'], False)
    after = send(["get", f"id={id_txt}"])["node"]
    check("un set rechazado no cambia nada (A4)", before == after)
    err_case("set con color inválido", ["set", f"id={id_txt}", 'props={"color":"rojo"}'], False)
    err_case("reorder sin order", ["reorder"], True)
    send(["add", 'node={"type":"pattern","target":"#000000"}'])
    err_case("reorder parcial (L5)", ["reorder", f"order=[{id_txt}]"], False)
    err_case("reorder con ids repetidos (L5)", ["reorder", f"order=[{id_txt},{id_txt}]"], False)
    err_case("move sin z", ["move", f"id={id_txt}"], True)
    err_case("targets sin type", ["targets"], True)
    err_case("targets con tipo desconocido", ["targets", "type=otro"], True)
    err_case("load sin path ni profile", ["load"], True)
    n_before = ids()
    err_case("load de un perfil inválido", ["load", 'profile={"nodes":[{"type":"text"},{"type":"otro"}]}'], True)
    check("un load rechazado no cambia la lista (A4, P3)", ids() == n_before)
    err_case("load de un fichero inexistente", ["load", f"path={tmp}/no-existe.json"], False)
    err_case("op desconocida", ["otra"], None)
    r = subprocess.run([CTL, "-s", sock], input="esto no es json\n", capture_output=True, text=True)
    good, why = V.ok(json.loads(r.stdout), ERROR)
    check("JSON mal formado: error conforme (A3)", good, why)
    r = subprocess.run([CTL, "-s", sock], input="[1,2]\n", capture_output=True, text=True)
    good, why = V.ok(json.loads(r.stdout), ERROR)
    check("petición que no es un objeto: error conforme (A3)", good, why)

    print("== transporte (A1, A2)")
    mode = os.stat(sock).st_mode & 0o777
    check("el socket tiene permisos 0600 (A1)", mode == 0o600, oct(mode))
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock)
    f = s.makefile("rw")
    f.write('{"op":"ping","seq":1}\n{"op":"get","id":9999,"seq":2}\n{"op":"status","seq":3}\n')
    f.flush()
    seqs = [json.loads(f.readline()).get("seq") for _ in range(3)]
    check("una respuesta por petición, en orden (A2)", seqs == [1, 2, 3], str(seqs))
    s.close()
finally:
    cleanup()

print(f"\npassed {passed}, failed {failed}")
sys.exit(1 if failed else 0)
