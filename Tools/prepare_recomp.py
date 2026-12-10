#!/usr/bin/env python3
"""Prepara a copia de trabalho do recompilador (Clockwork 3047d9e, MIT) em Tools/recomp e compila recomp.exe.

Correcoes de descoberta do NSMB2 europeu, as mesmas do port de PC (Okxmir, MIT, tools/prepare_recompiler.py),
reaplicadas aqui por um script proprio:
  1. `udf`/`bkpt` condicional nao encerra o fluxo da funcao;
  2. entrada manual do comparador ARM em 0x0039141C (passado ao sort em 0x0045C90C).

Uso: python -I Tools/prepare_recomp.py [--clockwork Reference/clockwork-3047d9e] [--no-build]
"""

import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PATCHES = {
    "        Op::Udf | Op::Bkpt(_) => Flow::Stop,":
        "        Op::Udf | Op::Bkpt(_) if !conditional => Flow::Stop,",
    "        let (rejected_arm, rejected_thumb) = d.rejected_counts();": (
        "        // NSMB2 EUR: o jogo passa este comparador ARM ao sort em 0x0045c90c.\n"
        "        d.add_entry(0x0039_141c, false);\n"
        "        d.run();\n"
        "        let (rejected_arm, rejected_thumb) = d.rejected_counts();"),
}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--clockwork", default=os.path.join(ROOT, "Reference", "clockwork-3047d9e"))
    ap.add_argument("--no-build", action="store_true")
    args = ap.parse_args()

    src = os.path.join(args.clockwork, "tools", "recomp", "src")
    out = os.path.join(ROOT, "Tools", "recomp")
    dst = os.path.join(out, "src")
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    shutil.copytree(src, dst)
    shutil.copy2(os.path.join(args.clockwork, "LICENSE"), os.path.join(out, "LICENSE-Clockwork.txt"))
    path = os.path.join(dst, "discover.rs")
    with open(path, encoding="utf-8") as f:
        text = f.read()
    for old, new in PATCHES.items():
        if text.count(old) != 1:
            raise SystemExit("revisao do Clockwork inesperada: trecho nao encontrado uma unica vez:\n" + old)
        text = text.replace(old, new)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("copia de trabalho pronta: %s (2 correcoes do NSMB2 aplicadas)" % dst)
    if args.no_build:
        return 0
    rustc = os.path.join(ROOT, "Tools", "upstream", "rust-1.90.0", "bin", "rustc.exe")
    exe = os.path.join(out, "recomp.exe")
    cmd = [rustc, "--edition=2024", "-C", "opt-level=2", "-C", "debuginfo=0", "--crate-name", "recomp",
           os.path.join(dst, "main.rs"), "-o", exe]
    print(" ".join(cmd))
    r = subprocess.run(cmd)
    if r.returncode:
        return r.returncode
    print("recomp.exe pronto: %s" % exe)
    return 0


if __name__ == "__main__":
    sys.exit(main())
