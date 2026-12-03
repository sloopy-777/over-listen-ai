#!/usr/bin/env python3
"""Naming rule N2/N4 of SPEC.md: example names come from the allowed
vocabulary. This is an allowlist on purpose: a list of forbidden names would
itself have to name applications (N1).

Checked in every source, script, document and profile:
  * window classes in `class:<name>` targets;
  * classes given to test windows (probe -c, test.sh `window <name> ...`,
    defaults inside probe.c);
  * node names in profiles and in documentation examples.
The vocabulary is read from rule N2 in SPEC.md.

Usage: python3 -I tests/vocab.py
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SELF = os.path.abspath(__file__)

spec = open(os.path.join(ROOT, "SPEC.md"), encoding="utf-8").read()
n2 = re.search(r"\*\*N2\.\*\*(.*?)\n- \*\*N3", spec, re.S).group(1)
VOCAB = set(re.findall(r'"([^"\s]+)"', n2))
# a word of the vocabulary, optionally with -suffix (ventana-a, ventana-bench)
WORD = "(?:" + "|".join(re.escape(w) for w in sorted(VOCAB)) + r")(?:-[a-z0-9]+)*"
NAME_OK = re.compile(rf"^{WORD}$")
PLACEHOLDER = re.compile(r"^(<[^>]+>|%s|\$.*|\{.*)$")

failed = 0
checked = 0


def report(path, line_no, kind, value):
    global failed
    failed += 1
    print(f"  FAIL  {os.path.relpath(path, ROOT)}:{line_no}: {kind} \"{value}\" fuera del vocabulario N2")


def files():
    for d, dirs, names in os.walk(ROOT):
        dirs[:] = [x for x in dirs if x not in ("build", ".git") and not x.startswith(".")]
        for n in names:
            p = os.path.join(d, n)
            if p == SELF:
                continue
            if n == "Makefile" or n.endswith((".c", ".h", ".sh", ".md", ".json", ".py")):
                yield p


CLASS_TARGET = re.compile(r"class:([^\s\"'`)\\,|;]+)")
PROBE_CLASS = re.compile(r"""(?:\s-c\s+|"-c",\s*)["']?([A-Za-z0-9_.$-]+)""")
TEST_WINDOW = re.compile(r"^\s*\w+=\$\(window\s+(\S+)\s", re.M)
PROBE_DEFAULT = re.compile(r'(?:klass = |make_window\(d, )"([^"]+)"')
NODE_NAME = re.compile(r'"name"\s*:\s*"([^"]*)"')

for path in files():
    text = open(path, encoding="utf-8", errors="replace").read()
    is_example = path.endswith((".md", ".json", ".sh", ".py"))
    for i, line in enumerate(text.splitlines(), 1):
        for v in CLASS_TARGET.findall(line):
            checked += 1
            if not (NAME_OK.match(v) or PLACEHOLDER.match(v)):
                report(path, i, "clase", v)
        if path.endswith((".sh", ".py")) and "probe" in line:
            for v in PROBE_CLASS.findall(line):
                checked += 1
                if not (NAME_OK.match(v) or PLACEHOLDER.match(v)):
                    report(path, i, "clase de ventana de prueba", v)
        if path.endswith("probe.c"):
            for v in PROBE_DEFAULT.findall(line):
                checked += 1
                if not NAME_OK.match(v):
                    report(path, i, "clase por defecto", v)
        if is_example:
            for v in NODE_NAME.findall(line):
                checked += 1
                if v and not NAME_OK.match(v):
                    report(path, i, "nombre de nodo", v)
    if path.endswith("test.sh"):
        for m in TEST_WINDOW.finditer(text):
            checked += 1
            if not NAME_OK.match(m.group(1)):
                report(path, text[:m.start()].count("\n") + 1, "clase de ventana de prueba", m.group(1))

print(f"vocabulario N2: {', '.join(sorted(VOCAB))}")
print(f"{checked} nombres comprobados, {failed} fuera del vocabulario")
sys.exit(1 if failed or not checked else 0)
