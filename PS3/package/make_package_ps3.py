import struct, zlib, os, shutil, subprocess, random

ROOT = r'C:\Users\Usuario\Downloads\NewSuperMarioBros2-X360'
TITLE_ID = 'NPEB90002'
CONTENT_ID = 'UP0002-NPEB90002_00-NSMB2PS3PORT0001'
assert len(CONTENT_ID) == 36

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
    data_table = b''
    data_off = {}
    for k, fmt, val, mx in entries:
        while len(data_table) % 4:
            data_table += b'\x00'
        data_off[k] = len(data_table)
        data_table += val
    while len(data_table) % 4:
        data_table += b'\x00'
    sfo = struct.pack('<4sIIII', b'\x00PSF', 0x101, key_ofs, data_ofs, len(entries))
    for k, fmt, val, mx in entries:
        sfo += struct.pack('<HHIII', key_off[k], fmt, len(val), mx, data_off[k])
    sfo += key_table + data_table
    open(path, 'wb').write(sfo)
    print('SFO', path, len(sfo))

def write_png(path):
    W, H = 320, 176
    def px(x, y):
        if y > 140:
            return (62, 172, 40)
        r = min(255, 40 + (140 - y) * 190 // 140)
        g = min(255, 110 + (140 - y) * 60 // 140)
        for bx in (24, 96, 200, 264):
            if bx <= x < bx + 36 and 96 <= y < 128:
                return (196, 110, 40) if bx % 48 == 24 else (240, 178, 40)
        return (r, g, 235)
    raw = b''.join(b'\x00' + b''.join(bytes(px(x, y)) for x in range(W)) for y in range(H))
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)
    png = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0))
           + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b''))
    open(path, 'wb').write(png)

random.seed(20261210)
klic = '0x%016x' % random.getrandbits(64)
conf = ('Content_ID = %s\nK_licensee = %s\nDRMType = Free\nContentType = GameExec\nPackageVersion = 01.00\n' % (CONTENT_ID, klic))

elf = os.path.join(ROOT, r'PS3\build\NSMB2_PS3.elf')
cxi = os.path.join(ROOT, r'GameData\NSMB2-EUR\NSMB2-EUR.cxi')

# ---- Variante A: carpeta PS3_GAME con EBOOT debug (USB / multiMAN / webMAN) ----
game = os.path.join(ROOT, r'PS3\package\PS3_GAME')
os.makedirs(os.path.join(game, 'USRDIR'), exist_ok=True)
write_sfo(os.path.join(game, 'PARAM.SFO'))
write_png(os.path.join(game, 'ICON0.PNG'))
shutil.copy2(os.path.join(ROOT, r'PS3\build\package\USRDIR\EBOOT.BIN'), os.path.join(game, 'USRDIR', 'EBOOT.BIN'))
if not os.path.exists(os.path.join(game, 'USRDIR', 'NSMB2-EUR.cxi')):
    shutil.copy2(cxi, os.path.join(game, 'USRDIR', 'NSMB2-EUR.cxi'))
print('PS3_GAME (debug EBOOT) listo:', game)

# ---- Variante B: PKG NPDRM oficial ----
pkgroot = os.path.join(ROOT, r'PS3\package\pkg_root')
os.makedirs(os.path.join(pkgroot, 'USRDIR'), exist_ok=True)
write_sfo(os.path.join(pkgroot, 'PARAM.SFO'))
write_png(os.path.join(pkgroot, 'ICON0.PNG'))
shutil.copy2(cxi, os.path.join(pkgroot, 'USRDIR', 'NSMB2-EUR.cxi'))
npdrm_tool = r'C:\usr\local\cell\host-win32\bin\make_fself_npdrm.exe'
r = subprocess.run([npdrm_tool, elf, os.path.join(pkgroot, 'USRDIR', 'EBOOT.BIN')], capture_output=True, text=True)
print('make_fself_npdrm rc=', r.returncode, (r.stdout + r.stderr)[:800])
open(os.path.join(pkgroot, 'package.conf'), 'w').write(conf)
tool = r'C:\usr\local\cell\host-win32\bin\make_package_npdrm.exe'
r = subprocess.run([tool, 'package.conf', pkgroot], cwd=pkgroot, capture_output=True, text=True)
print('make_package rc=', r.returncode)
print((r.stdout + r.stderr)[:3000])
pkg = os.path.join(pkgroot, CONTENT_ID + '.pkg')
if os.path.exists(pkg):
    print('PKG OK:', pkg, os.path.getsize(pkg), 'magic:', open(pkg, 'rb').read(4))
    shutil.copy2(pkg, os.path.join(ROOT, r'PS3\package\NSMB2-PS3.pkg'))
    print('copia -> PS3\\package\\NSMB2-PS3.pkg')
