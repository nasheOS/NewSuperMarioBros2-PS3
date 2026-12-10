#!/usr/bin/env python3
"""Baixa o Rust 1.90.0 (rustc + rust-std, x86_64-pc-windows-msvc) dos servidores oficiais, confere o SHA-256
(os mesmos valores fixados pelo port de PC em scripts/prepare.ps1) e monta um compilador local em
Tools/upstream/rust-1.90.0. So ferramenta de PC: nada disso vai para o Xbox 360.

Uso: python -I Tools/fetch_rust.py
"""

import hashlib
import os
import shutil
import sys
import tarfile
import urllib.request

VERSION = "1.90.0-x86_64-pc-windows-msvc"
ARCHIVES = {
    "rustc": ("https://static.rust-lang.org/dist/rustc-%s.tar.xz" % VERSION,
              "A18B3912905F154C34A7572954DDA9E9849AC6411A1E02FA390BF742F918FBCB"),
    "rust-std": ("https://static.rust-lang.org/dist/rust-std-%s.tar.xz" % VERSION,
                 "3B8C22F81C93C7E914369433430792BD6C06403806AE25B0B95F3CFC540A8B48"),
}
ROOT = os.path.dirname(os.path.abspath(__file__))
UP = os.path.join(ROOT, "upstream")
DEST = os.path.join(UP, "rust-1.90.0")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def fetch(name, url, digest):
    path = os.path.join(UP, os.path.basename(url))
    if not os.path.exists(path) or sha256(path) != digest:
        req = urllib.request.Request(url, method="HEAD")
        with urllib.request.urlopen(req, timeout=60) as r:
            print("%s: %s (%.1f MB)" % (name, url, int(r.headers.get("Content-Length", "0")) / 1e6))
        part = path + ".partial"
        with urllib.request.urlopen(url, timeout=600) as r, open(part, "wb") as o:
            shutil.copyfileobj(r, o, 1 << 20)
        got = sha256(part)
        if got != digest:
            os.remove(part)
            raise SystemExit("SHA-256 diferente para %s: %s" % (name, got))
        os.replace(part, path)
    print("%s: SHA-256 confere" % name)
    return path


def safe_extract(archive, dest):
    with tarfile.open(archive, "r:xz") as t:
        base = os.path.realpath(dest)
        for m in t.getmembers():
            target = os.path.realpath(os.path.join(dest, m.name))
            if not target.startswith(base + os.sep) and target != base:
                raise SystemExit("caminho suspeito no arquivo: %s" % m.name)
            if m.issym() or m.islnk():
                raise SystemExit("link no arquivo: %s" % m.name)
        t.extractall(dest)


def main():
    os.makedirs(UP, exist_ok=True)
    paths = {k: fetch(k, *v) for k, v in ARCHIVES.items()}
    stage = os.path.join(UP, "extract-rust")
    if os.path.isdir(stage):
        shutil.rmtree(stage)
    os.makedirs(stage)
    for p in paths.values():
        safe_extract(p, stage)
    rustc_dir = os.path.join(stage, "rustc-%s" % VERSION, "rustc")
    std_lib = os.path.join(stage, "rust-std-%s" % VERSION, "rust-std-x86_64-pc-windows-msvc",
                           "lib", "rustlib", "x86_64-pc-windows-msvc", "lib")
    if os.path.isdir(DEST):
        shutil.rmtree(DEST)
    shutil.copytree(rustc_dir, DEST)
    target = os.path.join(DEST, "lib", "rustlib", "x86_64-pc-windows-msvc", "lib")
    os.makedirs(target, exist_ok=True)
    for name in os.listdir(std_lib):
        src = os.path.join(std_lib, name)
        if os.path.isfile(src):
            shutil.copy2(src, target)
    shutil.rmtree(stage)
    print("rustc pronto em %s" % os.path.join(DEST, "bin", "rustc.exe"))


if __name__ == "__main__":
    sys.exit(main())
