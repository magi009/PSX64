#!/usr/bin/env python3
"""Genera frames.bin: 8 cuadros de 320x240 en RGBA5551 big-endian (formato
de framebuffer de 16 bits de la N64), con un patrón en movimiento para ver
a simple vista que la imagen llega completa y en orden."""
import math
import struct
import sys

W, H, N = 320, 240, 8

def rgb(r, g, b):
    return ((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | 1

out = bytearray()
for f in range(N):
    cx = 60 + f * 28
    cy = 150 + int(40 * math.sin(f * math.pi / 4))
    row_cache = {}
    for y in range(H):
        for x in range(W):
            # fondo: degradado diagonal que se desplaza con el cuadro
            t = (x + y + f * 20) & 255
            r, g, b = t, 255 - t, (x * 255) // W
            # barras de color arriba (referencia de colores)
            if y >= 200:
                band = x * 8 // W
                r = 255 if band & 1 else 0
                g = 255 if band & 2 else 0
                b = 255 if band & 4 else 0
            # pelota blanca en movimiento
            if (x - cx) ** 2 + (y - cy) ** 2 < 18 ** 2:
                r = g = b = 255
            # indicador de cuadro: f+1 cuadritos amarillos abajo a la derecha
            if 186 <= y < 196 and x >= 200 and (x - 200) % 14 < 10 and (x - 200) // 14 <= f:
                r, g, b = 255, 220, 0
            out += struct.pack(">H", rgb(r, g, b))

with open(sys.argv[1], "wb") as fp:
    fp.write(out)
