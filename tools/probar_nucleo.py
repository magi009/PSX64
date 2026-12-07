"""Prueba un núcleo libretro con el frontend del puente, sin consola.

    python probar_nucleo.py NUCLEO JUEGO [SISTEMA] [CUADROS]

Imprime lo que pasa (arranque, OpenGL, tiempos) y guarda la última imagen
procesada en prueba_salida.png. Útil para ver por qué un núcleo no arranca.
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import puente_pc as P  # noqa: E402


def main():
    core, game = sys.argv[1], sys.argv[2]
    sysdir = sys.argv[3] if len(sys.argv) > 3 else os.path.dirname(os.path.abspath(game))
    frames = int(sys.argv[4]) if len(sys.argv) > 4 else 300
    cfg = dict(P.CONFIG_DEFECTO)
    audio = bytearray()
    j = P.Juego(core, game, {"buttons": 0, "sx": 0, "sy": 0}, cfg, sysdir, audio.extend)
    t = time.perf_counter()
    got = 0
    calls = {"n": 0}
    orig = j._video

    def video(data, w, h, pitch):
        calls["n"] += 1
        if calls["n"] in (1, 60, 300):
            print(f"  video: data={'GL' if data == P.HW_FRAME_VALID else ('nada' if not data else 'memoria')} {w}x{h}")
        return orig(data, w, h, pitch)
    j._video = video
    j.cb_video = P.VIDEO_CB(video)
    j.lib.retro_set_video_refresh(j.cb_video)
    for _ in range(frames):
        j.new_frame = False
        j.run_frame()
        got += j.new_frame
    dt = time.perf_counter() - t
    print(f"{frames} cuadros en {dt:.2f} s = {frames / dt:.1f}/s, imágenes nuevas {got}, "
          f"sonido {len(audio) / 4 / dt:.0f} muestras/s")
    if j.raw:
        img, bits = P.process(j.raw, cfg)
        P.encode(img, bits)
        img.save("prueba_salida.png")
        print("pixel arriba", img.getpixel((10, 10)), "abajo", img.getpixel((10, 230)))
        print("imagen", j.raw[1:3], j.raw[4], "->", img.size, bits, "bits")
    else:
        print("ninguna imagen")
    j.close()
    print("OK")


if __name__ == "__main__":
    main()
