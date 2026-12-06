#!/usr/bin/env python3
"""
mkdisc.py - Fabrica un disco de PlayStation de prueba (imagen .bin cruda de
2352 bytes por sector, modo 2 forma 1) con un sistema de archivos ISO9660 que
contiene SYSTEM.CNF y un ejecutable PS-X EXE.

Uso:  python3 tools/mkdisc.py programa.exe disco.bin

La BIOS lee SYSTEM.CNF, encuentra BOOT=cdrom:\\PSX.EXE;1 y arranca el
programa, exactamente como con un juego. No contiene nada de Sony.
"""
import struct
import sys
import time

SECTOR = 2048


def both16(v):
    return struct.pack('<H', v) + struct.pack('>H', v)


def both32(v):
    return struct.pack('<I', v) + struct.pack('>I', v)


def dir_record(name, lba, size, is_dir):
    date = bytes([126, 12, 6, 12, 0, 0, 0])           # 2026-12-06
    rec = bytes([0, 0]) + both32(lba) + both32(size) + date
    rec += bytes([2 if is_dir else 0, 0, 0]) + both16(1)
    rec += bytes([len(name)]) + name
    if len(rec) % 2:
        rec += b'\0'
    return bytes([len(rec)]) + rec[1:]


def pad(data, n=SECTOR):
    return data + b'\0' * ((-len(data)) % n)


def build_iso(files):
    """files: lista de (nombre, datos). Devuelve la imagen de 2048 bytes/sector."""
    root_lba = 20
    next_lba = 21
    placed = []
    for name, data in sorted(files):
        placed.append((name, data, next_lba))
        next_lba += max(1, (len(data) + SECTOR - 1) // SECTOR)
    total = next_lba

    root = dir_record(b'\x00', root_lba, SECTOR, True)
    root += dir_record(b'\x01', root_lba, SECTOR, True)
    for name, data, lba in placed:
        root += dir_record(name.encode() + b';1', lba, len(data), False)
    root = pad(root)

    path_l = bytes([1, 0]) + struct.pack('<I', root_lba) + struct.pack('<H', 1) + b'\0\0'
    path_m = bytes([1, 0]) + struct.pack('>I', root_lba) + struct.pack('>H', 1) + b'\0\0'

    pvd = bytearray(SECTOR)
    pvd[0] = 1
    pvd[1:6] = b'CD001'
    pvd[6] = 1
    pvd[8:40] = b'PLAYSTATION'.ljust(32)
    pvd[40:72] = b'PSX64_PRUEBA'.ljust(32)
    pvd[80:88] = both32(total)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(SECTOR)
    pvd[132:140] = both32(len(path_l))
    pvd[140:144] = struct.pack('<I', 18)
    pvd[148:152] = struct.pack('>I', 19)
    rootrec = dir_record(b'\x00', root_lba, SECTOR, True)
    pvd[156:156 + len(rootrec)] = rootrec
    for off, ln in ((190, 128), (318, 128), (446, 128), (574, 128), (702, 37), (739, 37), (776, 37)):
        pvd[off:off + ln] = b' ' * ln
    stamp = time.strftime('%Y%m%d%H%M%S', time.gmtime()).encode() + b'00\0'
    for off in (813, 830):
        pvd[off:off + 17] = stamp
    for off in (847, 864):
        pvd[off:off + 17] = b'0' * 16 + b'\0'
    pvd[881] = 1

    term = bytearray(SECTOR)
    term[0] = 255
    term[1:6] = b'CD001'
    term[6] = 1

    img = bytearray(SECTOR * 16)                          # área de sistema vacía
    img += pvd + term + pad(path_l) + pad(path_m) + root
    for name, data, lba in placed:
        assert len(img) == lba * SECTOR
        img += pad(data if data else b'\0')
    return bytes(img)


def bcd(v):
    return ((v // 10) << 4) | (v % 10)


def to_raw(iso):
    out = bytearray()
    n = len(iso) // SECTOR
    for lba in range(n):
        a = lba + 150
        hdr = bytes([0]) + b'\xff' * 10 + bytes([0])
        hdr += bytes([bcd(a // 4500), bcd((a // 75) % 60), bcd(a % 75), 2])
        submode = 0x89 if lba == n - 1 else 0x08
        sub = bytes([0, 0, submode, 0]) * 2
        out += hdr + sub + iso[lba * SECTOR:(lba + 1) * SECTOR] + b'\0' * 280
    return bytes(out)


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(1)
    exe = open(sys.argv[1], 'rb').read()
    if exe[:8] != b'PS-X EXE':
        sys.exit('el archivo no es un PS-X EXE')
    cnf = b'BOOT=cdrom:\\PSX.EXE;1\r\nTCB=4\r\nEVENT=10\r\nSTACK=801FFFF0\r\n'
    iso = build_iso([('SYSTEM.CNF', cnf), ('PSX.EXE', exe)])
    open(sys.argv[2], 'wb').write(to_raw(iso))
    print(f'{sys.argv[2]}: {len(iso) // SECTOR} sectores')


if __name__ == '__main__':
    main()
