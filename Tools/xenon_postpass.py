#!/usr/bin/env python3
"""NSMB2-X360: prepara o codigo gerado pelo recompilador para o cl 16 do XDK (PowerPC).

Le Generated/nsmb2-eur-pc (saida do recomp) e escreve Generated/nsmb2-eur-x360:
  1. o pragma C99 `STDC FP_CONTRACT OFF` (ignorado pelo cl, aviso C4068) vira comentario; a contracao de
     multiplicacao+soma e desligada por /fp:precise na compilacao (KNOWN_ISSUES NSMB2-01);
  2. as funcoes listadas em Tools/recomp/ice_functions.txt (erro interno C1001 do cl) ficam entre
     `#pragma optimize("g", off)` e `#pragma optimize("", on)`; com `nome:off` a otimizacao inteira e desligada.
  Arquivos sem mudanca nao sao regravados (a compilacao incremental continua valendo).

Passadas futuras (Etapa 2.4): registros e flags em locais com verificador, base da memoria em local.

Uso: python -I Tools/xenon_postpass.py [--src Generated/nsmb2-eur-pc] [--dst Generated/nsmb2-eur-x360]
"""

import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FN_START = re.compile(r"^void (f_[0-9a-f]{8})\(Ctx \*RECOMP_RESTRICT ctx\) \{$")


def load_ice_list(path):
    out = {}
    if not os.path.exists(path):
        return out
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            name, _, mode = line.partition(":")
            out[name.strip()] = (mode.strip() or "g")
    return out


# ganchos no codigo gerado: (rotulo, linha inserida logo depois). NSMB2-15: o ramo do estado 0 da trava do sistema
# (0x00115190) girava para sempre no console; o runtime registra e conserta o estado (kernel/lock_spin.cpp)
HOOKS = [
    # NSMB2-15: trava do jogo em estado 0 (nao era a causa do congelamento do teste 10; fica como defesa)
    ("L_00115218:;", "    recomp_lock_spin(ctx, ctx->r[4]);"),
]

# ganchos ANTES de uma instrucao (o comentario do recomp com o endereco)
HOOKS_BEFORE = [
    # NSMB2-16: Voice::AppendWaveBuffer do nn::snd, com a trava da voz presa e antes de andar na fila (r4 = voz,
    # r5 = buffer): um buffer que ja esta na fila viraria um circulo e o laco do fim da lista nunca terminaria
    ("    /* 0015ddf8: ldr r0, [r4, #48] */", "    recomp_snd_queue_guard(ctx, ctx->r[4], ctx->r[5]);"),
]


def add_hooks(text):
    n = 0
    for label, line in HOOKS:
        if label + "\n" in text:
            text = text.replace(label + "\n", label + "\n" + line + "\n", 1)
            n += 1
    for anchor, line in HOOKS_BEFORE:
        if anchor + "\n" in text:
            text = text.replace(anchor + "\n", line + "\n" + anchor + "\n", 1)
            n += 1
    return text, n


def transform(text, ice):
    text = text.replace("#pragma STDC FP_CONTRACT OFF", "/* STDC FP_CONTRACT OFF: no XDK vale /fp:precise */")
    text, _ = add_hooks(text)
    if not ice:
        return text, 0
    lines = text.split("\n")
    out = []
    wrapped = 0
    inside = None
    for line in lines:
        m = FN_START.match(line)
        if m and m.group(1) in ice:
            mode = ice[m.group(1)]
            out.append('#pragma optimize("%s", off) /* cl 16: erro interno C1001 nesta funcao */' %
                       ("" if mode == "off" else "g"))
            inside = m.group(1)
            wrapped += 1
        out.append(line)
        if inside and line == "}":
            out.append('#pragma optimize("", on)')
            inside = None
    return "\n".join(out), wrapped


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", default=os.path.join(ROOT, "Generated", "nsmb2-eur-pc"))
    ap.add_argument("--dst", default=os.path.join(ROOT, "Generated", "nsmb2-eur-x360"))
    ap.add_argument("--ice", default=os.path.join(ROOT, "Tools", "recomp", "ice_functions.txt"))
    args = ap.parse_args()
    ice = load_ice_list(args.ice)
    os.makedirs(args.dst, exist_ok=True)
    changed = wrapped_total = 0
    for name in sorted(os.listdir(args.src)):
        src = os.path.join(args.src, name)
        if not os.path.isfile(src):
            continue
        with open(src, encoding="ascii", newline="") as f:
            text = f.read()
        if name.endswith(".c"):
            text, wrapped = transform(text, ice)
            wrapped_total += wrapped
        dst = os.path.join(args.dst, name)
        old = None
        if os.path.exists(dst):
            with open(dst, encoding="ascii", newline="") as f:
                old = f.read()
        if old != text:
            with open(dst, "w", encoding="ascii", newline="") as f:
                f.write(text)
            changed += 1
    print("%s: %d arquivos regravados, %d funcoes com excecao do compilador (lista: %d)"
          % (args.dst, changed, wrapped_total, len(ice)))
    if wrapped_total != len(ice):
        print("AVISO: a lista tem %d funcoes, mas %d foram encontradas no codigo gerado" % (len(ice), wrapped_total))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
