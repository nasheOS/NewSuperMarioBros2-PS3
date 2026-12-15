# Build del PKG estilo HAN para HFW/HEN:
#   1. Arma un PKG "debug" (pkg_chunk.py) con el EBOOT debug del SDK (make_fself).
#   2. Lo re-firma a HAN con ps3xploit_rifgen_edatresign (PS3Xploit/etHANol).
# Requiere: Python 2.7 de PSDK3v2 (pkg.py/pkgcrypt) y el resigner clonado en
# %TEMP%\opencode\ethx-resigner (git clone https://github.com/PS3Xploit/PS3xploit-resigner).
# Salida: PS3\package\NSMB2-PS3-HAN.pkg  (instalar con HEN activado)
import os, shutil, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
CONTENT_ID = 'UP0002-NPEB90002_00-NSMB2PS3PORT0001'
PY2 = r'C:\PSDK3v2\MinGW\Python27\python.exe'
PSDKBIN = r'C:\PSDK3v2\ps3dev\bin'
RESIGN_SRC = os.path.join(HERE, 'han_tools')
WORK = r'C:\Users\Usuario\AppData\Local\Temp\opencode\hanwork'

cxi = os.path.join(ROOT, r'GameData\NSMB2-EUR\NSMB2-EUR.cxi')
art = os.path.join(HERE, 'art')
pkgdir = os.path.join(HERE, 'pkg_debug')
CHUNK = os.path.join(HERE, 'pkg_chunk.py')
dbg_eb = os.path.join(ROOT, r'PS3\build\package\USRDIR\EBOOT.BIN')  # salida VS2012 (PostBuild)
if not os.path.exists(dbg_eb):
    dbg_eb = os.path.join(ROOT, r'PS3\build\EBOOT.BIN')

if os.path.isdir(pkgdir):
    shutil.rmtree(pkgdir)
os.makedirs(os.path.join(pkgdir, 'USRDIR'))
shutil.copy2(os.path.join(HERE, 'pkg_root', 'PARAM.SFO'), os.path.join(pkgdir, 'PARAM.SFO'))
for f in ('ICON0.PNG', 'PIC1.PNG'):
    shutil.copy2(os.path.join(art, f), os.path.join(pkgdir, f))
shutil.copy2(cxi, os.path.join(pkgdir, 'USRDIR', 'NSMB2-EUR.cxi'))
shutil.copy2(dbg_eb, os.path.join(pkgdir, 'USRDIR', 'EBOOT.BIN'))

outpkg = os.path.join(HERE, 'NSMB2DBG.pkg')
env = dict(os.environ)
env['PYTHONPATH'] = PSDKBIN
r = subprocess.run([PY2, CHUNK, '-c', CONTENT_ID, 'pkg_debug/', outpkg], cwd=HERE, capture_output=True, env=env)
print('pkg debug rc=', r.returncode)
assert r.returncode == 0

if os.path.isdir(WORK):
    shutil.rmtree(WORK)
os.makedirs(WORK)
for f in os.listdir(RESIGN_SRC):
    shutil.copy2(os.path.join(RESIGN_SRC, f), os.path.join(WORK, f))
shutil.copy2(outpkg, os.path.join(WORK, 'NSMB2DBG.pkg'))
r = subprocess.run([os.path.join(WORK, 'ps3xploit_rifgen_edatresign.exe'), 'NSMB2DBG.pkg'],
                   cwd=WORK, input='y\r\n', capture_output=True, text=True)
print('resigner rc=', r.returncode)
print((r.stdout + r.stderr)[:1500])
signed = os.path.join(WORK, 'NSMB2DBG.pkg_signed.pkg')
assert os.path.exists(signed)
dest = os.path.join(HERE, 'NSMB2-PS3-HAN.pkg')
shutil.copy2(signed, dest)
print('HAN PKG:', dest, os.path.getsize(dest))
