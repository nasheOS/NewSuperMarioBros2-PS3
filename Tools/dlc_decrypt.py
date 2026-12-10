#!/usr/bin/env python3
"""NSMB2-X360: descriptografa o .cia da DLC do Coin Rush com as chaves do proprio 3DS do usuario.

Escrito para este projeto (sem codigo de terceiros). Formatos e algoritmo pela documentacao publica do 3dbrew
(CIA, TMD, NCCH, "NCCH#Encryption", "AES Registers": gerador de chave normal) e AES-128 pela FIPS-197.

As chaves ficam so em 3DS-AES-Keys\\aes_keys.txt (formato Citra), nunca sao impressas, gravadas em outro lugar
nem empacotadas. A saida tem o mesmo leiaute do .cia, com cada NCCH em claro e a marca NoCrypto ligada.

Conferencias:
  - AES contra o vetor do apendice C.1 da FIPS-197;
  - cada conteudo criptografado contra o SHA-256 do TMD;
  - depois de descriptografar: SHA-256 do ExHeader, super-hash do ExeFS e do RomFS (cabecalho do NCCH)
    e cada bloco do nivel 3 do RomFS contra o nivel 2.

Uso:
  python -I Tools/dlc_decrypt.py ["New Super Mario Bros. 2 (Europe).cia"] [--keys 3DS-AES-Keys/aes_keys.txt]
         [--out GameData/NSMB2-EUR-DLC/NSMB2-EUR-DLC.cia]
"""

import argparse
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ctr_extract  # noqa: E402  (Ncch, walk_romfs, verify_romfs_level3)

MEDIA = 0x200
DLC_TITLE = 0x0004008C0007AF00

# ---- AES-128 (so cifrar: o CTR so precisa disso) ----
SBOX = [0] * 256


def _init_sbox():
    p = q = 1
    while True:
        p = p ^ ((p << 1) & 0xFF) ^ (0x1B if p & 0x80 else 0)
        q ^= q << 1
        q ^= q << 2
        q ^= q << 4
        q &= 0xFF
        if q & 0x80:
            q ^= 0x09
        x = q ^ ((q << 1) | (q >> 7)) & 0xFF ^ ((q << 2) | (q >> 6)) & 0xFF ^ ((q << 3) | (q >> 5)) & 0xFF \
            ^ ((q << 4) | (q >> 4)) & 0xFF
        SBOX[p] = (x ^ 0x63) & 0xFF
        if p == 1:
            break
    SBOX[0] = 0x63


_init_sbox()


def _xt(b):
    return ((b << 1) ^ 0x1B) & 0xFF if b & 0x80 else b << 1


T0 = []
for _s in SBOX:
    _s2 = _xt(_s)
    T0.append((_s2 << 24) | (_s << 16) | (_s << 8) | (_s2 ^ _s))
T1 = [((t >> 8) | (t << 24)) & 0xFFFFFFFF for t in T0]
T2 = [((t >> 16) | (t << 16)) & 0xFFFFFFFF for t in T0]
T3 = [((t >> 24) | (t << 8)) & 0xFFFFFFFF for t in T0]


def expand_key(key):
    w = list(struct.unpack(">4I", key))
    rcon = 1
    for i in range(4, 44):
        t = w[i - 1]
        if i % 4 == 0:
            t = ((t << 8) | (t >> 24)) & 0xFFFFFFFF
            t = (SBOX[t >> 24] << 24) | (SBOX[(t >> 16) & 0xFF] << 16) | (SBOX[(t >> 8) & 0xFF] << 8) | SBOX[t & 0xFF]
            t ^= rcon << 24
            rcon = _xt(rcon)
        w.append(w[i - 4] ^ t)
    return w


def encrypt_block(w, block):
    s0, s1, s2, s3 = struct.unpack(">4I", block)
    s0 ^= w[0]
    s1 ^= w[1]
    s2 ^= w[2]
    s3 ^= w[3]
    for r in range(1, 10):
        k = 4 * r
        t0 = T0[s0 >> 24] ^ T1[(s1 >> 16) & 0xFF] ^ T2[(s2 >> 8) & 0xFF] ^ T3[s3 & 0xFF] ^ w[k]
        t1 = T0[s1 >> 24] ^ T1[(s2 >> 16) & 0xFF] ^ T2[(s3 >> 8) & 0xFF] ^ T3[s0 & 0xFF] ^ w[k + 1]
        t2 = T0[s2 >> 24] ^ T1[(s3 >> 16) & 0xFF] ^ T2[(s0 >> 8) & 0xFF] ^ T3[s1 & 0xFF] ^ w[k + 2]
        t3 = T0[s3 >> 24] ^ T1[(s0 >> 16) & 0xFF] ^ T2[(s1 >> 8) & 0xFF] ^ T3[s2 & 0xFF] ^ w[k + 3]
        s0, s1, s2, s3 = t0, t1, t2, t3
    out = []
    for a, b, c, d, k in ((s0, s1, s2, s3, w[40]), (s1, s2, s3, s0, w[41]), (s2, s3, s0, s1, w[42]),
                          (s3, s0, s1, s2, w[43])):
        out.append(((SBOX[a >> 24] << 24) | (SBOX[(b >> 16) & 0xFF] << 16) | (SBOX[(c >> 8) & 0xFF] << 8)
                    | SBOX[d & 0xFF]) ^ k)
    return struct.pack(">4I", *out)


def aes_selftest():
    w = expand_key(bytes(range(16)))
    got = encrypt_block(w, bytes.fromhex("00112233445566778899aabbccddeeff"))
    if got != bytes.fromhex("69c4e0d86a7b0430d8cdb78070b4c55a"):
        raise SystemExit("AES: falhou no vetor da FIPS-197")


def ctr_xor(key, ctr, data, start_offset=0):
    """AES-128-CTR. ctr e o contador inicial (inteiro de 128 bits); start_offset em bytes, multiplo de 16."""
    w = expand_key(key)
    out = bytearray(data)
    c = (ctr + start_offset // 16) & ((1 << 128) - 1)
    for i in range(0, len(out), 16):
        ks = encrypt_block(w, c.to_bytes(16, "big"))
        n = min(16, len(out) - i)
        for j in range(n):
            out[i + j] ^= ks[j]
        c = (c + 1) & ((1 << 128) - 1)
    return bytes(out)


# ---- chaves ----
def load_keys(path):
    keys = {}
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            name, value = line.split("=", 1)
            try:
                keys[name.strip()] = int(value.strip(), 16)
            except ValueError:
                pass
    return keys


def rol128(x, n):
    n %= 128
    return ((x << n) | (x >> (128 - n))) & ((1 << 128) - 1)


def normal_key(key_x, key_y, generator):
    return rol128((rol128(key_x, 2) ^ key_y) + generator & ((1 << 128) - 1), 87).to_bytes(16, "big")


SECONDARY_SLOT = {0x00: "slot0x2CKeyX", 0x01: "slot0x25KeyX", 0x0A: "slot0x18KeyX", 0x0B: "slot0x1BKeyX"}


def decrypt_ncch(raw, keys, log, label):
    """Devolve o NCCH em claro (bytes) ou levanta erro. raw = conteudo inteiro do .cia."""
    if raw[0x100:0x104] != b"NCCH":
        raise ValueError("%s: sem NCCH" % label)
    flags = bytearray(raw[0x188:0x190])
    if flags[7] & 0x04:
        log("  %s: ja estava em claro" % label)
        return raw
    if flags[7] & 0x20:
        raise ValueError("%s: usa seed (nao esperado em DLC); pare" % label)
    if flags[7] & 0x01:
        raise ValueError("%s: chave fixa (titulo de sistema/dev); pare" % label)
    method = flags[3]
    if method not in SECONDARY_SLOT:
        raise ValueError("%s: metodo de criptografia %#x desconhecido" % (label, method))
    gen = keys.get("generator")
    kx_primary = keys.get("slot0x2CKeyX")
    kx_secondary = keys.get(SECONDARY_SLOT[method])
    if gen is None or kx_primary is None or kx_secondary is None:
        raise ValueError("%s: faltam chaves no aes_keys.txt (generator, slot0x2CKeyX, %s)"
                         % (label, SECONDARY_SLOT[method]))
    key_y = int.from_bytes(raw[0:16], "big")
    primary = normal_key(kx_primary, key_y, gen)
    secondary = normal_key(kx_secondary, key_y, gen)

    version = struct.unpack_from("<H", raw, 0x112)[0]
    pid = raw[0x108:0x110]

    def counter(kind, section_off):
        if version in (0, 2):
            return int.from_bytes(pid[::-1] + bytes([kind]) + b"\0" * 7, "big")
        if version == 1:
            return int.from_bytes(pid + b"\0" * 4 + struct.pack(">I", section_off), "big")
        raise ValueError("%s: versao de NCCH %d desconhecida" % (label, version))

    out = bytearray(raw)
    exh_size = struct.unpack_from("<I", raw, 0x180)[0]
    if exh_size:
        exh = ctr_xor(primary, counter(1, 0x200), raw[0x200:0x200 + 0x800])
        if hashlib.sha256(exh[:0x400]).digest() != raw[0x160:0x180]:
            raise ValueError("%s: hash do ExHeader nao bate (chave errada?)" % label)
        out[0x200:0xA00] = exh
    exefs_off, exefs_size, exefs_hsize = (x * MEDIA for x in struct.unpack_from("<III", raw, 0x1A0))
    if exefs_size:
        exefs = bytearray(ctr_xor(primary, counter(2, exefs_off), raw[exefs_off:exefs_off + exefs_size]))
        if hashlib.sha256(bytes(exefs[:exefs_hsize])).digest() != raw[0x1C0:0x1E0]:
            raise ValueError("%s: super-hash do ExeFS nao bate" % label)
        if primary != secondary:
            for i in range(8):
                name = bytes(exefs[i * 16:i * 16 + 8]).rstrip(b"\0")
                foff, fsize = struct.unpack_from("<II", exefs, i * 16 + 8)
                if name == b".code" and fsize:
                    a = 0x200 + foff
                    if a & 15:
                        raise ValueError("%s: .code desalinhado no ExeFS" % label)
                    enc = raw[exefs_off + a:exefs_off + a + fsize]
                    exefs[a:a + fsize] = ctr_xor(secondary, counter(2, exefs_off), enc, a)
        out[exefs_off:exefs_off + exefs_size] = exefs
    romfs_off, romfs_size, romfs_hsize = (x * MEDIA for x in struct.unpack_from("<III", raw, 0x1B0))
    if romfs_size:
        romfs = ctr_xor(secondary, counter(3, romfs_off), raw[romfs_off:romfs_off + romfs_size])
        if hashlib.sha256(romfs[:romfs_hsize]).digest() != raw[0x1E0:0x200]:
            raise ValueError("%s: super-hash do RomFS nao bate (chave errada?)" % label)
        out[romfs_off:romfs_off + romfs_size] = romfs
    flags[3] = 0
    flags[7] = (flags[7] & ~0x21) | 0x04
    out[0x188:0x190] = flags
    return bytes(out)


def parse_cia(d):
    hdr_size, _typ, _ver, cert, tik, tmd, _meta = struct.unpack_from("<IHHIIII", d, 0)
    align = lambda x: (x + 63) & ~63
    tik_off = align(align(hdr_size) + cert)
    tmd_off = align(tik_off + tik)
    content_off = align(tmd_off + tmd)
    sig = struct.unpack_from(">I", d, tmd_off)[0]
    sig_len = {0x10003: 0x200 + 0x3C, 0x10004: 0x100 + 0x3C, 0x10005: 0x3C + 0x40}[sig]
    body = tmd_off + 4 + sig_len
    title = struct.unpack_from(">Q", d, body + 0x4C)[0]
    version = struct.unpack_from(">H", d, body + 0x9C)[0]
    count = struct.unpack_from(">H", d, body + 0x9E)[0]
    chunks = body + 0xC4 + 64 * 36
    contents = []
    pos = content_off
    for k in range(count):
        cid, idx, ctype, csize = struct.unpack_from(">IHHQ", d, chunks + 48 * k)
        digest = d[chunks + 48 * k + 16:chunks + 48 * k + 48]
        contents.append(dict(id=cid, index=idx, type=ctype, size=csize, offset=pos, sha256=digest))
        pos += csize
    return dict(title=title, version=version, contents=contents, chunks=chunks)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cia", nargs="?", default=os.path.join(root, "New Super Mario Bros. 2 (Europe).cia"))
    ap.add_argument("--keys", default=os.path.join(root, "3DS-AES-Keys", "aes_keys.txt"))
    ap.add_argument("--out", default=os.path.join(root, "GameData", "NSMB2-EUR-DLC", "NSMB2-EUR-DLC.cia"))
    args = ap.parse_args()
    lines = []

    def log(msg):
        print(msg)
        lines.append(msg)

    aes_selftest()
    log("AES-128: vetor da FIPS-197 OK")
    with open(args.cia, "rb") as f:
        d = f.read()
    cia = parse_cia(d)
    if cia["title"] != DLC_TITLE:
        raise SystemExit("titulo %016X nao e a DLC do NSMB2 EUR (%016X)" % (cia["title"], DLC_TITLE))
    log("CIA: titulo %016X versao %d, %d conteudos" % (cia["title"], cia["version"], len(cia["contents"])))
    keys = load_keys(args.keys)
    out = bytearray(d)
    for c in cia["contents"]:
        raw = d[c["offset"]:c["offset"] + c["size"]]
        label = "conteudo %2d (%08X)" % (c["index"], c["id"])
        if c["type"] & 1:
            raise SystemExit("%s: ainda tem a camada de titulo (nao esperado neste .cia)" % label)
        if hashlib.sha256(raw).digest() != c["sha256"]:
            raise SystemExit("%s: SHA-256 do TMD nao bate: .cia corrompido?" % label)
        clear = decrypt_ncch(raw, keys, log, label)
        out[c["offset"]:c["offset"] + c["size"]] = clear
        # RomFS: nivel 3 inteiro conferido e lista de arquivos
        tmp = os.path.join(os.path.dirname(os.path.abspath(args.out)), ".tmp_ncch.bin")
        os.makedirs(os.path.dirname(tmp), exist_ok=True)
        with open(tmp, "wb") as t:
            t.write(clear)
        with open(tmp, "rb") as t:
            n = ctr_extract.Ncch(t, 0)
            files, info = ctr_extract.walk_romfs(n) if n.romfs_size else ([], None)
            blocks, bad = ctr_extract.verify_romfs_level3(n, info) if info else (0, 0)
        os.remove(tmp)
        if bad:
            raise SystemExit("%s: %d blocos do RomFS com hash errado" % (label, bad))
        log("  %s: em claro; RomFS %d blocos OK, %d arquivos: %s" % (
            label, blocks, len(files), ", ".join("%s (%d)" % (p, s) for p, _o, s in files[:6])
            + (" ..." if len(files) > 6 else "")))
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(out)
    log("gravado: %s (%d bytes, SHA-256 %s)" % (args.out, len(out), hashlib.sha256(out).hexdigest().upper()))
    with open(os.path.splitext(args.out)[0] + "_info.txt", "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
