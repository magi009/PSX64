"""Para las pruebas automáticas: crea una BIOS mínima (enciende la pantalla y pinta
la mitad de arriba verde y la de abajo roja) y un disco vacío en la carpeta actual.
No es una BIOS de verdad: sólo sirve para comprobar que el núcleo dibuja."""
import struct


def lui(rt, imm): return 0x3C000000 | rt << 16 | imm
def ori(rt, rs, imm): return 0x34000000 | rs << 21 | rt << 16 | imm
def sw(rt, off, base): return 0xAC000000 | base << 21 | rt << 16 | off


code = [lui(8, 0x1F80)]


def put(val, reg_off):
    code.extend([lui(9, val >> 16), ori(9, 9, val & 0xFFFF), sw(9, reg_off, 8)])


for v in (0x00000000, 0x03000000, 0x08000001, 0x06C60260, 0x07042018, 0x05000000):
    put(v, 0x1814)                                   # GP1
for v in (0xE3000000, 0xE403C140, 0x020000FF, 0x00000000, 0x00F00140,
          0x0200FF00, 0x00000000, 0x00780140):       # GP0
    put(v, 0x1810)
code += [0x0BF00000 + len(code), 0]                  # j aquí ; nop
bios = bytearray(524288)
for i, w in enumerate(code):
    bios[i * 4:i * 4 + 4] = struct.pack("<I", w)
bios[0x108:0x108 + 27] = b"Sony Computer Entertainment"
for n in ("scph5501.bin", "scph1001.bin", "SCPH1001.BIN", "scph5500.bin", "scph5502.bin"):
    open(n, "wb").write(bios)
open("disco.bin", "wb").write(bytes(2352 * 600))
open("disco.cue", "w").write('FILE "disco.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')
print("BIOS y disco de prueba creados")
