"""Prueba un núcleo libretro con el frontend del puente, sin consola.

    python probar_nucleo.py NUCLEO JUEGO [SISTEMA] [CUADROS]
(igual que: puente_pc --probar NUCLEO JUEGO)
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import puente_pc as P  # noqa: E402

if __name__ == "__main__":
    a = sys.argv
    P.probar_nucleo(a[1], a[2], a[3] if len(a) > 3 else None, int(a[4]) if len(a) > 4 else 300)
