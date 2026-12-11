# Build con GCC (PSL1GHT / ppu-lv2-g++): python PS3\build_gcc.py
# Por defecto usa el GCC oficial del SDK (C:\usr\local\cell); con PSL1GHT moderno:
#   set PSL1GHT_CXX=C:\ps3dev\bin\ppu-lv2-g++.exe  (y PSL1GHT_CC analogo)
import os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SDK = r'C:\usr\local\cell'
CXX = os.environ.get('PSL1GHT_CXX', os.path.join(SDK, r'host-win32\ppu\bin\ppu-lv2-g++.exe'))
CC = os.environ.get('PSL1GHT_CC', os.path.join(SDK, r'host-win32\ppu\bin\ppu-lv2-gcc.exe'))
LD = CXX
FSELF = os.path.join(SDK, r'host-win32\bin\make_fself.exe')
OUT = os.path.join(ROOT, r'PS3\build_gcc')
OBJ = os.path.join(OUT, 'obj')
os.makedirs(OBJ, exist_ok=True)

INC = [
    '-I' + os.path.join(SDK, r'target\ppu\include'),
    '-I' + os.path.join(SDK, r'target\common\include'),
    '-I' + os.path.join(ROOT, r'Source\runtime'),
    '-I' + os.path.join(ROOT, r'Source\runtime\core'),
    '-I' + os.path.join(ROOT, r'Source\runtime\include'),
    '-I' + os.path.join(ROOT, r'PS3\Port\include'),
    '-I' + os.path.join(ROOT, r'Generated\nsmb2-eur-pc'),
]
DEFS = ['-D_PS3', '-D__CELLOS_LV2__', '-DSN_TARGET_PS3']

srcs = [l.strip() for l in open(os.path.join(ROOT, r'PS3\ps3_sources.txt')) if l.strip()]
cpp_files = [os.path.join(ROOT, s) for s in srcs]
c_files = [os.path.join(ROOT, r'PS3\Port\src\ps3_process_param.c')]
gen = os.path.join(ROOT, r'Generated\nsmb2-eur-pc')
c_files += [os.path.join(gen, f) for f in sorted(os.listdir(gen)) if f.endswith('.c')]

def compile_one(args):
    src, is_c = args
    name = os.path.splitext(os.path.basename(src))[0] + '.o'
    obj = os.path.join(OBJ, name)
    if os.path.exists(obj):
        return (src, 0, '')
    if is_c:
        cmd = [CC, '-O2', '-std=gnu99'] + INC + DEFS + ['-c', src, '-o', obj]
    else:
        cmd = [CXX, '-O2'] + INC + DEFS + ['-c', src, '-o', obj]
    r = subprocess.run(cmd, capture_output=True, text=True)
    err = (r.stdout + r.stderr)
    errs = [l for l in err.splitlines() if 'error' in l.lower()]
    return (src, r.returncode, '\n'.join(errs[:4]))

jobs = [(f, False) for f in cpp_files] + [(f, True) for f in c_files]
print('archivos:', len(jobs), flush=True)
fails = []
with ThreadPoolExecutor(max_workers=4) as ex:
    for src, rc, errs in ex.map(compile_one, jobs):
        tag = 'OK  ' if rc == 0 else 'FAIL'
        print(tag, os.path.basename(src), flush=True)
        if rc != 0:
            fails.append(src)
            for e in errs.splitlines():
                print('    ', e[:220], flush=True)

print('fallos:', len(fails))
if fails:
    for f in fails:
        print('  FAIL', f)
    sys.exit(1)

objs = [os.path.join(OBJ, f) for f in sorted(os.listdir(OBJ)) if f.endswith('.o')]
lib = os.path.join(SDK, r'target\ppu\lib')
libs = ['libgcm_cmd.a', 'libgcm_sys_stub.a', 'libsysmodule_stub.a', 'libaudio_stub.a',
        'libfs_stub.a', 'libio_stub.a', 'libsysutil_stub.a', 'libsyscall.a']
elf = os.path.join(OUT, 'NSMB2_PS3_GCC.elf')
cmd = [LD, '-O2', '-o', elf] + objs + [os.path.join(lib, l) for l in libs]
print('link...', flush=True)
r = subprocess.run(cmd, capture_output=True, text=True)
print('link rc=', r.returncode)
print((r.stdout + r.stderr)[:3000])
if r.returncode != 0:
    sys.exit(1)
self_out = os.path.join(OUT, 'EBOOT.BIN')
r = subprocess.run([FSELF, elf, self_out], capture_output=True, text=True)
print('make_fself rc=', r.returncode, (r.stdout + r.stderr)[:500])
print('ELF:', os.path.getsize(elf), 'SELF:', os.path.getsize(self_out), open(self_out, 'rb').read(4))
