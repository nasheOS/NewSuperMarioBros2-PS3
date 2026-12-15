# PKG oficial NPDRM (solo este) desde la salida de VS2012.
# Lo invoca el PostBuildEvent del proyecto VS2012 despues de copiar el .self:
#   VS2012 .self (debug) -> unfself -> ELF -> make_fself_npdrm -> make_package_npdrm
# Salida: PS3\package\NSMB2-PS3.pkg
import os, shutil, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
CELL = os.environ.get('CELL_SDK') or r'C:\usr\local\cell'
if not os.path.exists(os.path.join(CELL, 'host-win32', 'bin', 'make_fself_npdrm.exe')):
    CELL = r'C:\usr\local\cell'
UNFSELF = os.path.join(CELL, 'host-win32', 'bin', 'unfself.exe')
MF_NPDRM = os.path.join(CELL, 'host-win32', 'bin', 'make_fself_npdrm.exe')
PACKAGER = os.path.join(CELL, 'host-win32', 'bin', 'make_package_npdrm.exe')

CONTENT_ID = 'UP0002-NPEB90002_00-NSMB2PS3PORT0001'
TITLE_ID = 'NPEB90002'
KLIC = '0x8dd08eaed5044876'

def align4(n):
    return (n + 3) & ~3

def write_sfo(path):
    lic = b'Unofficial fan port of New Super Mario Bros. 2 for PlayStation 3. For testing on your own console.\x00'
    entries = [
        ('APP_VER', 0x0204, b'01.00\x00', 8),
        ('BOOTABLE', 0x0404, struct.pack('<I', 1), 4),
        ('CATEGORY', 0x0204, b'HG\x00', 4),
        ('LICENSE', 0x0204, lic, 512),
        ('PARENTAL_LEVEL', 0x0404, struct.pack('<I', 1), 4),
        ('PS3_SYSTEM_VER', 0x0204, b'04.7500\x00', 8),
        ('RESOLUTION', 0x0404, struct.pack('<I', 63), 4),
        ('SOUND_FORMAT', 0x0404, struct.pack('<I', 1), 4),
        ('TITLE', 0x0204, 'New Super Mario Bros. 2 (PS3 Port)\x00'.encode(), 128),
        ('TITLE_ID', 0x0204, (TITLE_ID + '\x00').encode(), 16),
        ('VERSION', 0x0204, b'01.00\x00', 8),
    ]
    key_table = b''
    key_off = {}
    for k, fmt, val, mx in entries:
        key_off[k] = len(key_table)
        key_table += k.encode() + b'\x00'
    while len(key_table) % 4:
        key_table += b'\x00'
    key_ofs = 20 + 16 * len(entries)
    data_ofs = key_ofs + len(key_table)
    data_table = bytearray()
    data_off = {}
    for k, fmt, val, mx in entries:
        slot = align4(mx)
        data_off[k] = len(data_table)
        data_table += val + b'\x00' * (slot - len(val))
    sfo = struct.pack('<4sIIII', b'\x00PSF', 0x101, key_ofs, data_ofs, len(entries))
    for k, fmt, val, mx in entries:
        sfo += struct.pack('<HHIII', key_off[k], fmt, len(val), mx, data_off[k])
    sfo += key_table + bytes(data_table)
    open(path, 'wb').write(sfo)

src_self = os.path.join(ROOT, r'PS3\build\package\USRDIR\EBOOT.BIN')
if not os.path.exists(src_self):
    print('Falta el .self de VS2012 en', src_self)
    sys.exit(1)
tmp_elf = os.path.join(HERE, 'official_tmp.elf')
r = subprocess.run([UNFSELF, src_self, tmp_elf], capture_output=True, text=True)
print('unfself rc=', r.returncode)
assert r.returncode == 0

pkgroot = os.path.join(HERE, 'pkg_root')
if os.path.isdir(pkgroot):
    shutil.rmtree(pkgroot)
os.makedirs(os.path.join(pkgroot, 'USRDIR'))
write_sfo(os.path.join(pkgroot, 'PARAM.SFO'))
for f in ('ICON0.PNG', 'PIC1.PNG'):
    shutil.copy2(os.path.join(HERE, 'art', f), os.path.join(pkgroot, f))
shutil.copy2(os.path.join(ROOT, r'GameData\NSMB2-EUR\NSMB2-EUR.cxi'), os.path.join(pkgroot, 'USRDIR', 'NSMB2-EUR.cxi'))
r = subprocess.run([MF_NPDRM, tmp_elf, os.path.join(pkgroot, 'USRDIR', 'EBOOT.BIN')], capture_output=True, text=True)
print('make_fself_npdrm rc=', r.returncode)
assert r.returncode == 0
os.remove(tmp_elf)

conf = 'Content_ID = %s\nK_licensee = %s\nDRMType = Free\nContentType = GameExec\nPackageVersion = 01.00\n' % (CONTENT_ID, KLIC)
open(os.path.join(pkgroot, 'package.conf'), 'w').write(conf)
r = subprocess.run([PACKAGER, 'package.conf', pkgroot], cwd=pkgroot, capture_output=True, text=True)
print('make_package rc=', r.returncode)
for line in (r.stdout + r.stderr).splitlines():
    if any(k in line for k in ('ContentID', 'PackageSize', 'QA_Digest', 'Entry list', 'ERROR', 'Illegal', 'raw data', 'NPDRM SELF', 'directory:')):
        print(line)
pkg = os.path.join(pkgroot, CONTENT_ID + '.pkg')
assert os.path.exists(pkg)
dest = os.path.join(HERE, 'NSMB2-PS3.pkg')
shutil.copy2(pkg, dest)
print('PKG oficial:', dest, os.path.getsize(dest))
