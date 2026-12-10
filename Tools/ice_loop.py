#!/usr/bin/env python3
"""NSMB2-X360: laco contra erro interno do compilador (C1001) do cl 16 do XDK, no codigo gerado.

Ideia da base (JSRF ice_loop.py, BRE regs_skip.txt): compila os arquivos que falham, acha a funcao da linha do
C1001 em Generated/nsmb2-eur-x360, poe na lista Tools/recomp/ice_functions.txt (primeiro "g": so a otimizacao
global desligada; se a mesma funcao voltar a falhar, "off"), roda Tools/xenon_postpass.py e repete.

Uso: python -I Tools/ice_loop.py [arquivo ...]   (sem argumentos: todos os recomp_*.c)
"""

import os
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GEN = os.path.join(ROOT, "Generated", "nsmb2-eur-x360")
OBJ = os.path.join(ROOT, "Builds", "obj", "gen_probe")
ICE = os.path.join(ROOT, "Tools", "recomp", "ice_functions.txt")
C1001 = re.compile(r"\\([^\\(]+\.c)\((\d+)\) : fatal error C1001")
FN = re.compile(r"^void (f_[0-9a-f]{8})\(")


def cl_env():
    xedk = os.environ.get("XEDK")
    if not xedk:
        raise SystemExit("XEDK nao definido")
    env = dict(os.environ)
    env["PATH"] = os.path.join(xedk, "bin", "win32") + os.pathsep + env["PATH"]
    env["INCLUDE"] = os.path.join(xedk, "include", "xbox")
    return env


def compile_files(names, env):
    cl = os.path.join(os.environ["XEDK"], "bin", "win32", "cl.exe")
    flags = [cl, "/nologo", "/c", "/O2", "/TP", "/fp:precise", "/EHs-c-", "/GF", "/Gy", "/W3", "/wd4102", "/wd4101",
             "/wd4068", "/wd4307", "/D_XBOX", "/DNDEBUG", "/I" + os.path.join(ROOT, "Source", "runtime", "include"),
             "/I" + GEN, "/MP", "/Fo" + OBJ + "\\"]
    srcs = [os.path.join(GEN, n) for n in names]
    r = subprocess.run(flags + srcs, env=env, capture_output=True, text=True, errors="replace")
    return r.stdout + r.stderr


def function_at(path, line):
    name = None
    with open(path, encoding="ascii") as f:
        for i, text in enumerate(f, 1):
            m = FN.match(text)
            if m:
                name = m.group(1)
            if i >= line:
                break
    return name


def load_list():
    entries = {}
    order = []
    with open(ICE, encoding="utf-8") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if line:
                n, _, mode = line.partition(":")
                entries[n] = mode or "g"
                order.append(n)
    return entries, order


def add_to_list(name, mode):
    entries, _ = load_list()
    if name in entries and entries[name] == mode:
        return False
    with open(ICE, encoding="utf-8") as f:
        text = f.read()
    if name in entries:
        text = re.sub(r"(?m)^%s(:\w+)?\s*$" % re.escape(name), "%s:%s" % (name, mode), text)
    else:
        text += "%s%s\n" % (name, "" if mode == "g" else ":" + mode)
    with open(ICE, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return True


def main():
    os.makedirs(OBJ, exist_ok=True)
    env = cl_env()
    names = sys.argv[1:] or sorted(n for n in os.listdir(GEN) if n.startswith("recomp_") and n.endswith(".c"))
    names = [n if n.endswith(".c") else n + ".c" for n in names]
    pending = list(names)
    for rnd in range(1, 200):
        subprocess.run([sys.executable, "-I", os.path.join(ROOT, "Tools", "xenon_postpass.py")], check=True,
                       capture_output=True)
        t0 = time.time()
        out = compile_files(pending, env)
        hits = C1001.findall(out)
        other = [l for l in out.splitlines() if ": error " in l or ("fatal error" in l and "C1001" not in l)]
        print("rodada %d: %d arquivos, %d com C1001, %d outros erros, %.0f s" % (rnd, len(pending), len(hits),
                                                                                 len(other), time.time() - t0))
        for l in other[:10]:
            print("  " + l.strip())
        if other:
            return 1
        if not hits:
            print("sem erros internos: %d arquivos compilam" % len(names))
            return 0
        failing = []
        entries, _ = load_list()
        for fname, line in hits:
            fname = os.path.basename(fname)
            fn = function_at(os.path.join(GEN, fname), int(line))
            if fn is None:
                print("  %s(%s): funcao nao encontrada" % (fname, line))
                return 1
            mode = "off" if fn in entries else "g"
            if fn in entries and entries[fn] == "off":
                print("  %s ainda derruba o compilador sem otimizacao: precisa de outra saida" % fn)
                return 1
            add_to_list(fn, mode)
            print("  %s(%s): %s -> %s" % (fname, line, fn, mode))
            failing.append(fname)
        pending = sorted(set(failing))
    return 1


if __name__ == "__main__":
    sys.exit(main())
