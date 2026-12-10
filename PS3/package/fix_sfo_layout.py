import struct, os, subprocess, shutil

ROOT = r'C:\Users\Usuario\Downloads\NewSuperMarioBros2-X360'
TITLE_ID = 'NPEB90002'
CONTENT_ID = 'UP0002-NPEB90002_00-NSMB2PS3PORT0001'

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
    # cada valor ocupa align4(max_len) en la tabla (formato del sample hddgame)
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
    print('SFO', path, len(sfo))

for d in [r'PS3\package\PS3_GAME', r'PS3\package\pkg_root']:
    write_sfo(os.path.join(ROOT, d, 'PARAM.SFO'))

pkgroot = os.path.join(ROOT, r'PS3\package\pkg_root')
tool = r'C:\usr\local\cell\host-win32\bin\make_package_npdrm.exe'
r = subprocess.run([tool, 'package.conf', pkgroot], cwd=pkgroot, capture_output=True, text=True)
print('make_package rc=', r.returncode)
print((r.stdout + r.stderr)[:3000])
pkg = os.path.join(pkgroot, CONTENT_ID + '.pkg')
if os.path.exists(pkg):
    print('PKG OK:', os.path.getsize(pkg), 'magic:', open(pkg, 'rb').read(4))
    shutil.copy2(pkg, os.path.join(ROOT, r'PS3\package\NSMB2-PS3.pkg'))
    print('copia -> PS3\\package\\NSMB2-PS3.pkg')
