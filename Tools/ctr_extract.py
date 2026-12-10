#!/usr/bin/env python3
"""NSMB2-X360: extrai e confere o cartucho europeu do usuario (CTR-P-ABEP).

Escrito para este projeto (sem codigo de terceiros). Formatos seguidos pela documentacao publica do 3dbrew
(NCSD, NCCH, ExHeader, ExeFS, RomFS/IVFC) e pelo algoritmo publico de LZ "reverso" do .code.

Saida (padrao GameData/NSMB2-EUR):
  NSMB2-EUR.cxi      particao 0 do cartucho (o runtime le o RomFS daqui)
  exheader.bin       0x800 bytes (SCI + ACI)
  code.bin           .code descomprimido (entrada do recompilador)
  exefs/<nome>.bin   icon, banner, logo
  romfs_index.tsv    caminho, offset absoluto na .cxi, tamanho
  info.txt           resumo e resultados das conferencias

Uso:
  python -I Tools/ctr_extract.py "<cartucho>.3ds" [--out GameData/NSMB2-EUR] [--verify-romfs] [--no-cxi]
  python -I Tools/ctr_extract.py --dlc "<dlc>.cia"      (so inspeciona o DLC)
"""

import argparse
import hashlib
import os
import struct
import sys

MEDIA = 0x200
EXPECTED_3DS_SHA256 = "DE52D6F5775B6452584C17405CD583FDD50760A762CAD80091510C59B562033C"
EXPECTED_CODE_SHA256 = "596068EDC3508AA8822CC389461B585D530875B02A66070FC0AF25FE88E98C94"
EXPECTED_CODE_SIZE = 0x503000
EXPECTED_TITLE = 0x000400000007AF00
FATX_NAME_MAX = 42


def sha256_file(path, start=0, size=None):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        f.seek(start)
        left = size
        while True:
            n = 1 << 22 if left is None else min(1 << 22, left)
            if n == 0:
                break
            chunk = f.read(n)
            if not chunk:
                break
            h.update(chunk)
            if left is not None:
                left -= len(chunk)
    return h.hexdigest().upper()


def blz_decompress(data):
    """LZ reverso do .code do 3DS. Mesmas regras de validacao do formato publico."""
    if len(data) < 8:
        raise ValueError("arquivo pequeno demais para BLZ")
    top_bottom, orig_bottom = struct.unpack_from("<II", data, len(data) - 8)
    top = top_bottom & 0xFFFFFF
    bottom = top_bottom >> 24
    if not (8 <= bottom <= 11 and bottom <= top <= len(data)):
        raise ValueError("rodape BLZ invalido")
    total = len(data) + orig_bottom
    out = bytearray(total)
    out[: len(data)] = data
    dest = total
    src = len(data) - bottom
    end = len(data) - top
    while src > end:
        src -= 1
        flags = out[src]
        for i in range(8):
            if (flags << i) & 0x80 == 0:
                if dest - end < 1 or src - end < 1:
                    raise ValueError("BLZ: literal fora dos limites")
                dest -= 1
                src -= 1
                out[dest] = out[src]
            else:
                if src - end < 2:
                    raise ValueError("BLZ: par fora dos limites")
                src -= 1
                hi = out[src]
                src -= 1
                lo = out[src]
                offset = (((hi & 0x0F) << 8) | lo) + 3
                size = ((hi >> 4) & 0x0F) + 3
                if size > dest - end:
                    raise ValueError("BLZ: copia maior que o espaco")
                pdata = dest + offset
                if pdata > total:
                    raise ValueError("BLZ: deslocamento fora do buffer")
                for _ in range(size):
                    dest -= 1
                    pdata -= 1
                    out[dest] = out[pdata]
            if src - end <= 0:
                break
    return bytes(out)


class Ncch:
    def __init__(self, f, base):
        self.f = f
        self.base = base
        f.seek(base + 0x100)
        h = f.read(0x100)
        if h[0:4] != b"NCCH":
            raise ValueError("NCCH nao encontrado em 0x%X" % base)
        self.size = struct.unpack_from("<I", h, 0x04)[0] * MEDIA
        self.partition_id = struct.unpack_from("<Q", h, 0x08)[0]
        self.version = struct.unpack_from("<H", h, 0x12)[0]
        self.program_id = struct.unpack_from("<Q", h, 0x18)[0]
        self.product = h[0x50:0x60].rstrip(b"\0").decode("ascii", "replace")
        self.exheader_hash = h[0x60:0x80]
        self.exheader_size = struct.unpack_from("<I", h, 0x80)[0]
        self.flags = h[0x88:0x90]
        self.exefs_off, self.exefs_size, self.exefs_hash_size = (x * MEDIA for x in struct.unpack_from("<III", h, 0xA0))
        self.romfs_off, self.romfs_size, self.romfs_hash_size = (x * MEDIA for x in struct.unpack_from("<III", h, 0xB0))
        self.exefs_super_hash = h[0xC0:0xE0]
        self.romfs_super_hash = h[0xE0:0x100]

    @property
    def no_crypto(self):
        return bool(self.flags[7] & 0x04)

    def read(self, off, size):
        self.f.seek(self.base + off)
        return self.f.read(size)


def parse_exheader(exh):
    sci = {}
    sci["name"] = exh[0:8].rstrip(b"\0").decode("ascii", "replace")
    sci["flags"] = exh[0x0D]
    sci["remaster"] = struct.unpack_from("<H", exh, 0x0E)[0]
    for key, off in (("text", 0x10), ("ro", 0x20), ("data", 0x30)):
        addr, pages, size = struct.unpack_from("<III", exh, off)
        sci[key] = (addr, pages, size)
    sci["stack"] = struct.unpack_from("<I", exh, 0x1C)[0]
    sci["bss"] = struct.unpack_from("<I", exh, 0x3C)[0]
    sci["deps"] = [d for d in struct.unpack_from("<48Q", exh, 0x40) if d]
    aci = exh[0x200:0x400]
    sci["aci_program_id"] = struct.unpack_from("<Q", aci, 0)[0]
    sci["priority"] = aci[0x0F]
    sci["services"] = [aci[0x50 + 8 * i: 0x58 + 8 * i].rstrip(b"\0").decode("ascii", "replace") for i in range(34)]
    sci["services"] = [s for s in sci["services"] if s and s.isprintable()]
    return sci


def read_exefs(ncch):
    hdr = ncch.read(ncch.exefs_off, 0x200)
    files = []
    for i in range(8):
        name = hdr[i * 16: i * 16 + 8].rstrip(b"\0").decode("ascii", "replace")
        off, size = struct.unpack_from("<II", hdr, i * 16 + 8)
        if name:
            digest = hdr[0x200 - 32 * (i + 1): 0x200 - 32 * i]
            files.append((name, off, size, digest))
    return hdr, files


def walk_romfs(ncch):
    """Devolve (lista de (caminho, offset absoluto na particao, tamanho), dados do IVFC)."""
    ivfc = ncch.read(ncch.romfs_off, 0x60)
    if ivfc[0:4] != b"IVFC" or struct.unpack_from("<I", ivfc, 4)[0] != 0x10000:
        raise ValueError("cabecalho IVFC invalido")
    master_hash_size = struct.unpack_from("<I", ivfc, 0x08)[0]
    levels = []
    for i in range(3):
        logical, hash_size, block_log2 = struct.unpack_from("<QQI", ivfc, 0x0C + i * 0x18)
        levels.append((logical, hash_size, block_log2))
    lvl3_block = 1 << levels[2][2]
    lvl3_off = (0x60 + master_hash_size + lvl3_block - 1) & ~(lvl3_block - 1)
    base = ncch.romfs_off + lvl3_off
    head = ncch.read(base, 0x28)
    (hlen, dh_off, dh_len, dm_off, dm_len, fh_off, fh_len, fm_off, fm_len, data_off) = struct.unpack_from("<10I", head, 0)
    if hlen != 0x28:
        raise ValueError("cabecalho do nivel 3 do RomFS invalido")
    dmeta = ncch.read(base + dm_off, dm_len)
    fmeta = ncch.read(base + fm_off, fm_len)
    none = 0xFFFFFFFF
    out = []
    dirs = 0

    def name_at(table, off, name_off, name_len):
        return table[off + name_off: off + name_off + name_len].decode("utf-16-le")

    stack = [(0, "")]
    while stack:
        doff, path = stack.pop()
        dirs += 1
        _parent, _sibling, child, first_file, _hnext, nlen = struct.unpack_from("<6I", dmeta, doff)
        name = name_at(dmeta, doff, 0x18, nlen)
        here = path + "/" + name if doff else ""
        f = first_file
        while f != none:
            _p, sib, d_off, d_size, _hn, fnl = struct.unpack_from("<IIQQII", fmeta, f)
            fname = name_at(fmeta, f, 0x20, fnl)
            out.append((here + "/" + fname, base + data_off + d_off, d_size))
            f = sib
        c = child
        while c != none:
            stack.append((c, here))
            c = struct.unpack_from("<I", dmeta, c + 4)[0]
    info = dict(master_hash_size=master_hash_size, levels=levels, lvl3_off=lvl3_off, dirs=dirs)
    return sorted(out), info


def verify_romfs_level3(ncch, info):
    """Confere cada bloco do nivel 3 contra os hashes do nivel 2 (SHA-256 por bloco)."""
    levels = info["levels"]
    l1_log, l1_hsize, l1_b = levels[0]
    l2_log, l2_hsize, l2_b = levels[1]
    l3_log, l3_size, l3_b = levels[2]
    block = 1 << l3_b
    lvl3_off = info["lvl3_off"]
    # os niveis 1 e 2 vem depois do nivel 3, cada um alinhado ao proprio bloco
    lvl1_off = (lvl3_off + l3_size + (1 << l1_b) - 1) & ~((1 << l1_b) - 1)
    lvl2_off = (lvl1_off + l1_hsize + (1 << l2_b) - 1) & ~((1 << l2_b) - 1)
    hashes = ncch.read(ncch.romfs_off + lvl2_off, l2_hsize)
    nblocks = (l3_size + block - 1) // block
    bad = 0
    ncch.f.seek(ncch.base + ncch.romfs_off + lvl3_off)
    for i in range(nblocks):
        data = ncch.f.read(block)
        if len(data) < block:
            data = data + b"\0" * (block - len(data))
        if hashlib.sha256(data).digest() != hashes[32 * i: 32 * i + 32]:
            bad += 1
    return nblocks, bad


def inspect_cia(path, log):
    with open(path, "rb") as f:
        d = f.read()
    hdr_size, _typ, _ver, cert, tik, tmd, meta = struct.unpack_from("<IHHIIII", d, 0)
    content_size = struct.unpack_from("<Q", d, 0x18)[0]
    align = lambda x: (x + 63) & ~63
    tmd_off = align(align(align(hdr_size) + cert) + tik)
    content_off = align(tmd_off + tmd)
    sig = struct.unpack_from(">I", d, tmd_off)[0]
    sig_len = {0x10003: 0x200 + 0x3C, 0x10004: 0x100 + 0x3C, 0x10005: 0x3C + 0x40}.get(sig)
    if sig_len is None:
        raise ValueError("assinatura do TMD desconhecida: %#x" % sig)
    body = tmd_off + 4 + sig_len
    title_id = struct.unpack_from(">Q", d, body + 0x4C)[0]
    version = struct.unpack_from(">H", d, body + 0x9C)[0]
    count = struct.unpack_from(">H", d, body + 0x9E)[0]
    log("CIA: titulo %016X versao %d (v%d.%d.%d), %d conteudos, %d bytes de conteudo"
        % (title_id, version, version >> 10, (version >> 4) & 0x3F, version & 0xF, count, content_size))
    chunks = body + 0xC4 + 64 * 36
    pos = content_off
    encrypted_any = False
    for k in range(count):
        cid, idx, ctype, csize = struct.unpack_from(">IHHQ", d, chunks + 48 * k)
        ncch = d[pos + 0x100: pos + 0x200]
        nocrypto = bool(ncch[0x8F] & 0x04) if ncch[0:4] == b"NCCH" else None
        title_layer = bool(ctype & 1)
        encrypted_any |= title_layer or nocrypto is False
        log("  conteudo %08X indice %2d tamanho %7d  camada-de-titulo=%s  NCCH=%s"
            % (cid, idx, csize, "sim" if title_layer else "nao",
               "sem criptografia" if nocrypto else ("CRIPTOGRAFADO" if nocrypto is False else "?")))
        pos += csize
    if encrypted_any:
        log("DLC ainda criptografado: descriptografe no proprio 3DS (GodMode9: 'Decrypt file' no .cia) ou use a chave"
            " do seu proprio console. Nenhuma chave e distribuida por este projeto.")
    return encrypted_any


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cart", nargs="?", help="cartucho .3ds (NCSD) do usuario")
    ap.add_argument("--out", default=os.path.join("GameData", "NSMB2-EUR"))
    ap.add_argument("--verify-romfs", action="store_true", help="confere os hashes de todos os blocos do RomFS")
    ap.add_argument("--no-cxi", action="store_true", help="nao grava a particao .cxi (356 MB)")
    ap.add_argument("--force", action="store_true", help="continua mesmo com SHA-256 diferente")
    ap.add_argument("--dlc", help="inspeciona um .cia de DLC")
    args = ap.parse_args()

    lines = []

    def log(msg):
        print(msg)
        lines.append(msg)

    if args.dlc:
        inspect_cia(args.dlc, log)
        if not args.cart:
            return 0
    if not args.cart:
        ap.error("informe o cartucho .3ds")

    os.makedirs(os.path.join(args.out, "exefs"), exist_ok=True)
    digest = sha256_file(args.cart)
    ok_cart = digest == EXPECTED_3DS_SHA256
    log("cartucho: %s" % args.cart)
    log("SHA-256 %s  %s" % (digest, "CONFERE com a revisao europeia suportada" if ok_cart else "DIFERENTE do esperado"))
    if not ok_cart and not args.force:
        log("Pare: este projeto suporta so CTR-P-ABEP rev. 0 (%s). Use --force para inspecionar outro." % EXPECTED_3DS_SHA256)
        return 2

    with open(args.cart, "rb") as f:
        f.seek(0x100)
        ncsd = f.read(0x100)
        if ncsd[0:4] != b"NCSD":
            raise SystemExit("nao e uma imagem NCSD (.3ds)")
        p0_off, p0_size = (x * MEDIA for x in struct.unpack_from("<II", ncsd, 0x20))
        ncch = Ncch(f, p0_off)
        log("particao 0: offset %#x tamanho %#x (%.1f MiB), NCCH v%d, produto %s, titulo %016X"
            % (p0_off, p0_size, p0_size / 1048576, ncch.version, ncch.product, ncch.program_id))
        if ncch.program_id != EXPECTED_TITLE:
            log("titulo diferente de %016X" % EXPECTED_TITLE)
        if not ncch.no_crypto:
            raise SystemExit("particao criptografada: use um dump descriptografado (GodMode9 'Decrypt file')")

        exh = ncch.read(0x200, 0x800)
        exh_ok = hashlib.sha256(exh[: ncch.exheader_size]).digest() == ncch.exheader_hash
        log("exheader: hash %s" % ("CONFERE" if exh_ok else "FALHOU"))
        sci = parse_exheader(exh)
        with open(os.path.join(args.out, "exheader.bin"), "wb") as o:
            o.write(exh)
        t, r, dt = sci["text"], sci["ro"], sci["data"]
        log("processo %s: text %08X+%X ro %08X+%X data %08X+%X bss %X pilha %X prioridade %d"
            % (sci["name"], t[0], t[2], r[0], r[2], dt[0], dt[2], sci["bss"], sci["stack"], sci["priority"]))
        log("servicos autorizados: " + ", ".join(sci["services"]))

        exefs_hdr, files = read_exefs(ncch)
        super_ok = hashlib.sha256(ncch.read(ncch.exefs_off, ncch.exefs_hash_size)).digest() == ncch.exefs_super_hash
        log("ExeFS: superbloco %s, %d arquivos" % ("CONFERE" if super_ok else "FALHOU", len(files)))
        code = None
        for name, off, size, digest_ref in files:
            blob = ncch.read(ncch.exefs_off + 0x200 + off, size)
            fok = hashlib.sha256(blob).digest() == digest_ref
            log("  %-8s %8d bytes  hash %s" % (name, size, "CONFERE" if fok else "FALHOU"))
            if name == ".code":
                code = blob
            else:
                with open(os.path.join(args.out, "exefs", name.strip(".") + ".bin"), "wb") as o:
                    o.write(blob)
        if code is None:
            raise SystemExit("ExeFS sem .code")
        if sci["flags"] & 1:
            code = blz_decompress(code)
        code_sha = hashlib.sha256(code).hexdigest().upper()
        code_ok = len(code) == EXPECTED_CODE_SIZE and code_sha == EXPECTED_CODE_SHA256
        log("code.bin: %d bytes (%#x), SHA-256 %s  %s" % (len(code), len(code), code_sha,
                                                         "CONFERE" if code_ok else "DIFERENTE do esperado"))
        with open(os.path.join(args.out, "code.bin"), "wb") as o:
            o.write(code)

        romfs_super_ok = hashlib.sha256(ncch.read(ncch.romfs_off, ncch.romfs_hash_size)).digest() == ncch.romfs_super_hash
        entries, info = walk_romfs(ncch)
        total = sum(e[2] for e in entries)
        log("RomFS: superbloco %s, %d arquivos em %d pastas, %.1f MiB de dados"
            % ("CONFERE" if romfs_super_ok else "FALHOU", len(entries), info["dirs"], total / 1048576))
        long_names = [e[0] for e in entries if any(len(p) > FATX_NAME_MAX for p in e[0].split("/"))]
        log("nomes acima de %d caracteres (limite do FATX): %d" % (FATX_NAME_MAX, len(long_names)))
        for n in long_names[:10]:
            log("  " + n)
        top = {}
        for path, _off, size in entries:
            key = path.split("/")[1] if path.count("/") > 1 else "(raiz)"
            c, s = top.get(key, (0, 0))
            top[key] = (c + 1, s + size)
        log("pastas do RomFS (arquivos, MiB):")
        for key in sorted(top):
            log("  %-24s %5d  %8.2f" % (key, top[key][0], top[key][1] / 1048576))
        with open(os.path.join(args.out, "romfs_index.tsv"), "w", encoding="utf-8", newline="\n") as o:
            o.write("caminho\toffset_na_cxi\ttamanho\n")
            for path, off, size in entries:
                o.write("%s\t%d\t%d\n" % (path, off, size))
        if args.verify_romfs:
            nblocks, bad = verify_romfs_level3(ncch, info)
            log("RomFS nivel 3: %d blocos, %d com hash errado" % (nblocks, bad))

        if not args.no_cxi:
            cxi = os.path.join(args.out, "NSMB2-EUR.cxi")
            f.seek(p0_off)
            left = ncch.size
            with open(cxi, "wb") as o:
                while left:
                    chunk = f.read(min(1 << 22, left))
                    o.write(chunk)
                    left -= len(chunk)
            log("particao gravada: %s (%d bytes), SHA-256 %s" % (cxi, ncch.size, sha256_file(cxi)))

    with open(os.path.join(args.out, "info.txt"), "w", encoding="utf-8", newline="\n") as o:
        o.write("\n".join(lines) + "\n")
    good = ok_cart and exh_ok and super_ok and code_ok and romfs_super_ok
    print("RESULTADO: %s" % ("tudo confere" if good else "ha falhas, veja acima"))
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
