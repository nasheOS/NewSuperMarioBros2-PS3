import os, shutil, subprocess, zipfile

ROOT = r'C:\Users\Usuario\Downloads\NewSuperMarioBros2-X360'
CONTENT_ID = 'UP0002-NPEB90002_00-NSMB2PS3PORT0001'
KLIC = '00000000000000000000000000000000'  # FREE: el kernel descifra con klicensee cero (pkg.py)
SCETOOL = r'C:\PSDK3v2\ps3dev\bin\scetool.exe'
PY2 = r'C:\PSDK3v2\MinGW\Python27\python.exe'
PSDKBIN = r'C:\PSDK3v2\ps3dev\bin'
elf = os.path.join(ROOT, r'PS3\build\NSMB2_PS3.elf')
cxi = os.path.join(ROOT, r'GameData\NSMB2-EUR\NSMB2-EUR.cxi')
art = os.path.join(ROOT, r'PS3\package\art')
pkgdir = os.path.join(ROOT, r'PS3\package\pkg_hfw')
game = os.path.join(ROOT, r'PS3\package\PS3_GAME')
CHUNK = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pkg_chunk.py')

if os.path.isdir(pkgdir):
    shutil.rmtree(pkgdir)
os.makedirs(os.path.join(pkgdir, 'USRDIR'))
shutil.copy2(os.path.join(ROOT, r'PS3\package\pkg_root\PARAM.SFO'), os.path.join(pkgdir, 'PARAM.SFO'))
for f in ('ICON0.PNG', 'PIC1.PNG'):
    shutil.copy2(os.path.join(art, f), os.path.join(pkgdir, f))
shutil.copy2(cxi, os.path.join(pkgdir, 'USRDIR', 'NSMB2-EUR.cxi'))

eb = os.path.join(pkgdir, 'USRDIR', 'EBOOT.BIN')
cmd = [SCETOOL, '-0', 'SELF', '-2', '0A', '-3', '1010000001000003', '-4', '01000002',
       '-5', 'NPDRM', '-6', '0003004100000000', '-7', 'TRUE', '-A', '0001000100000000',
       '-b', 'FREE', '-c', 'EXEC', '-f', CONTENT_ID, '-l', KLIC, '-g', 'EBOOT.BIN', '-j', 'TRUE',
       '-e', elf, eb]
r = subprocess.run(cmd, cwd=PSDKBIN, capture_output=True, text=True)
print('scetool NPDRM rc=', r.returncode, (r.stdout + r.stderr)[:800])
assert r.returncode == 0 and os.path.exists(eb)
print('EBOOT NPDRM fake-signed:', os.path.getsize(eb))

outpkg = os.path.join(ROOT, r'PS3\package\NSMB2-PS3-HFW.pkg')
env = dict(os.environ)
env['PYTHONPATH'] = PSDKBIN
r = subprocess.run([PY2, CHUNK, '-c', CONTENT_ID, 'pkg_hfw/', outpkg],
                   cwd=os.path.join(ROOT, r'PS3\package'), capture_output=True, text=True, env=env)
print('pkg_chunk rc=', r.returncode)
print((r.stdout + r.stderr).decode('cp1252', errors='replace')[:1500] if isinstance(r.stdout, bytes) else (str(r.stdout) + str(r.stderr))[:1500])
if os.path.exists(outpkg):
    print('HFW PKG:', os.path.getsize(outpkg), open(outpkg, 'rb').read(4))

shutil.copy2(eb, os.path.join(game, 'USRDIR', 'EBOOT.BIN'))
out = os.path.join(ROOT, r'PS3\package\NSMB2-PS3-PS3_GAME.zip')
with zipfile.ZipFile(out, 'w', compression=zipfile.ZIP_STORED) as z:
    for dp, dn, fn in os.walk(game):
        for f in fn:
            p = os.path.join(dp, f)
            z.write(p, os.path.join('PS3_GAME', os.path.relpath(p, game)))
print('ZIP actualizado:', os.path.getsize(out))
