#!/usr/bin/env python3
r"""
puente_pc - Lado PC del puente PSX64. Un emulador de PS1 (núcleo libretro:
Beetle PSX o PCSX ReARMed) corre en el PC; la imagen y el sonido van a la
Analogue 3D por el USB del SummerCart64 y el mando de la consola vuelve al PC.

Uso:
  puente_pc                     menú con los juegos de la carpeta actual
  puente_pc "C:\juegos\Crash.cue" arranca ese juego (L+R+START: menú)
  puente_pc C:\juegos            menú con los juegos de esa carpeta
  puente_pc --prueba            animación de prueba
  puente_pc --puerto COM5 / --listar / --diag

En el menú, START abre las opciones de imagen (se guardan en
puente_config.json). Las partidas se guardan solas en guardados/.
En la consola debe estar abierta la ROM puente.z64.
"""
import argparse
import struct
import sys
import threading
import time

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    print("Falta pyserial: pip install pyserial")
    sys.exit(1)

W, H = 320, 240
FRAME_BYTES = W * H * 2
HDR = 0x01000000
SLOT0 = 0x01001000
SLOT_SIZE = 0xA0000
AUD_RING_ADDR = 0x01800000
AUD_RING = 0x10000
NSLOTS = 6
MAGIC = 0x50535842  # 'PSXB'

FTDI_VID = 0x0403


def wait_dsr(s, level, limit=1.0):
    t = time.time()
    while s.dsr != level:
        if time.time() - t > limit:
            return False
        time.sleep(0.001)
    return True


def open_port(port, strategy, log=None):
    """Abre el puerto y deja el SC64 listo para comandos según la estrategia."""
    s = serial.Serial(port, baudrate=115200, timeout=0.2, write_timeout=5, rtscts=False, dsrdtr=False)
    if log:
        log(f"  abierto; DTR={s.dtr} RTS={s.rts} DSR={s.dsr}")
    if strategy in ("reset", "reset_rts", "reset_lento"):
        if strategy == "reset_rts":
            s.rts = False
        if strategy == "reset_lento":
            s.dtr = False
            time.sleep(0.1)
        s.dtr = True
        ok1 = wait_dsr(s, True)
        if strategy == "reset_lento":
            time.sleep(0.1)
        s.reset_input_buffer()
        s.reset_output_buffer()
        s.dtr = False
        ok2 = wait_dsr(s, False)
        if strategy == "reset_lento":
            time.sleep(0.1)
        if log:
            log(f"  reinicio: DSR alto {'si' if ok1 else 'NO'}, DSR bajo {'si' if ok2 else 'NO'}")
    else:
        s.reset_input_buffer()
    return s


STRATEGIES = ("reset", "reset_rts", "reset_lento", "sin_reset")


RX_GRACE = 0.25     # sin estado de la consola en este tiempo, no se escribe en el cartucho


class SC64:
    def __init__(self, port, strategy="reset"):
        self.ser = open_port(port, strategy)
        self.ser.timeout = 0.5
        self.lock = threading.Lock()
        self.responses = []
        self.resp_cv = threading.Condition()
        self.on_data = None
        self.write_ok = True
        self.last_rx = 0.0                  # última noticia de la consola
        self.running = True
        self.reader = threading.Thread(target=self._read_loop, daemon=True)
        self.reader.start()

    def _reset(self):
        s = self.ser
        s.dtr = True
        t = time.time()
        while not s.dsr:
            if time.time() - t > 2:
                break
            time.sleep(0.001)
        s.reset_input_buffer()
        s.reset_output_buffer()
        s.dtr = False
        t = time.time()
        while s.dsr:
            if time.time() - t > 2:
                break
            time.sleep(0.001)

    def _read_exact(self, n):
        buf = bytearray()
        while len(buf) < n and self.running:
            chunk = self.ser.read(n - len(buf))
            if chunk:
                buf += chunk
        return bytes(buf)

    def _read_loop(self):
        try:
            self._read_loop2()
        except Exception as e:           # puerto cerrado o cable quitado: el vigilante se encarga
            if self.running:
                print(f"(USB: {e})")

    def _read_loop2(self):
        while self.running:
            head = self._read_exact(8)
            if len(head) < 8:
                continue
            ident, cid = head[:3], head[3:4]
            (length,) = struct.unpack(">I", head[4:8])
            data = self._read_exact(length) if length else b""
            if ident in (b"CMP", b"RSP", b"ERR"):
                with self.resp_cv:
                    self.responses.append((ident != b"ERR", cid, data))
                    self.resp_cv.notify_all()
            elif ident == b"PKT" and cid == b"U" and len(data) >= 4:
                dtype = data[0]
                size = int.from_bytes(data[1:4], "big")
                if dtype == 0x02:
                    self.last_rx = time.time()
                if self.on_data:
                    self.on_data(dtype, data[4:4 + size])

    def send(self, cid, a0=0, a1=0, data=b""):
        if cid == b"M" and (not self.write_ok or time.time() - self.last_rx > RX_GRACE):
            return False  # la consola no está en el puente: no tocar la memoria del cartucho
        pkt = b"CMD" + cid + struct.pack(">II", a0, a1)
        with self.lock:
            self.ser.write(pkt + data if len(data) < 65536 else pkt)
            if len(data) >= 65536:
                self.ser.write(data)
        return True

    def call(self, cid, a0=0, a1=0, data=b"", timeout=2.0):
        self.send(cid, a0, a1, data)
        t = time.time()
        with self.resp_cv:
            while True:
                for i, (ok, rid, d) in enumerate(self.responses):
                    if rid == cid:
                        del self.responses[i]
                        return ok, d
                left = timeout - (time.time() - t)
                if left <= 0:
                    return None, b""
                self.resp_cv.wait(left)

    def drop_responses(self):
        with self.resp_cv:
            self.responses.clear()

    def close(self):
        self.running = False
        try:
            self.ser.close()
        except Exception:
            pass


def probe(dev, verbose=False):
    """Prueba varias formas de conectar; devuelve (sc, mensaje)."""
    log = print if verbose else None
    errors = []
    for strat in STRATEGIES:
        if log:
            log(f"{dev}, estrategia '{strat}':")
        try:
            s = open_port(dev, strat, log)
        except Exception as e:
            return None, f"no se pudo abrir: {e}"
        try:
            s.write(b"CMDv" + bytes(8))
            raw = bytearray()
            found = None
            skipped = 0
            t = time.time()
            while time.time() - t < 1.5 and found is None:
                raw += s.read(64)
                # recorrer paquetes completos: RSP/ERR/PKT + id + longitud + datos
                while len(raw) >= 8:
                    ident, cid = bytes(raw[:3]), bytes(raw[3:4])
                    if ident not in (b"CMP", b"RSP", b"ERR", b"PKT"):
                        break
                    ln = int.from_bytes(raw[4:8], "big")
                    if ln > 1 << 20 or len(raw) < 8 + ln:
                        break
                    pkt, raw = bytes(raw[:8 + ln]), raw[8 + ln:]
                    if ident == b"PKT":
                        skipped += 1
                        continue
                    found = pkt
                    break
                if raw and raw[:3] not in (b"CMP", b"RSP", b"ERR", b"PKT"):
                    break   # basura: no es el protocolo
        finally:
            s.close()
        if log:
            shown = found if found is not None else bytes(raw)
            log(f"  respuesta: {shown[:24].hex(' ') or '(nada)'}  (avisos de la consola saltados: {skipped})")
        if found and found[:3] in (b"CMP", b"RSP") and found[3:4] == b"v" and found[8:12] == b"SCv2":
            try:
                return SC64(dev, strat), "OK"
            except Exception as e:
                return None, f"se identificó, pero no se pudo reabrir: {e}"
        raw = found if found is not None else raw
        errors.append(f"{strat}: {bytes(raw).hex(' ') or 'nada'}")
        time.sleep(0.2)
    return None, "no respondió con ninguna estrategia (" + "; ".join(errors) + "). Usa --diag y mándame la salida"


def find_port(verbose=False, quiet=False):
    cands = []
    for p in serial.tools.list_ports.comports():
        desc = f"{p.description} {p.serial_number or ''} {p.product or ''}"
        if p.vid == FTDI_VID or "SC64" in desc.upper():
            cands.append(p.device)
    for dev in cands:
        sc, msg = probe(dev, verbose)
        if sc:
            return sc, dev
        if not quiet:
            print(f"{dev}: {msg}")
    return None, None


BUTTONS = [  # bits de joypad_buttons_t.raw (16 bits, el primer campo es el bit 15)
    (15, "A"), (14, "B"), (13, "Z"), (12, "START"), (11, "ARRIBA"), (10, "ABAJO"),
    (9, "IZQ"), (8, "DER"), (5, "L"), (4, "R"),
    (3, "C-ARR"), (2, "C-ABA"), (1, "C-IZQ"), (0, "C-DER"),
]


def describe_buttons(raw):
    names = [n for bit, n in BUTTONS if (raw >> bit) & 1]
    return " ".join(names) if names else "-"



# ---------------------------------------------------------------------------
# Configuración (se guarda junto al programa)
# ---------------------------------------------------------------------------
import ctypes
import json
import os

import numpy as np

NUCLEOS = {
    "swan": ("swanstation_libretro.dll", "SwanStation (tarjeta gráfica, como DuckStation)"),
    "beetle": ("mednafen_psx_libretro.dll", "Beetle PSX (mejor imagen)"),
    "pcsx": ("pcsx_rearmed_libretro.dll", "PCSX ReARMed (más rápido)"),
}
NUCLEO_URL = "https://buildbot.libretro.com/nightly/windows/x86_64/latest/{}.zip"

# (clave, título, valores, textos, se aplica al reiniciar el juego)
OPCIONES = [
    ("nucleo", "Emulador", ["swan", "beetle", "pcsx"],
     ["SwanStation (tarjeta gráfica)", "Beetle PSX (procesador)", "PCSX ReARMed (rápido)"], True),
    ("res3d", "Resolución 3D interna", [1, 2, 3, 4, 6, 8], ["1x (original)", "2x", "3x", "4x", "6x", "8x"], True),
    ("texfiltro", "Filtro de texturas", ["nearest", "bilinear", "jinc2", "xbr"],
     ["Ninguno (píxeles)", "Bilineal (suave)", "JINC2 (suave y nítido)", "xBR (dibujos)"], True),
    ("truecolor", "Color verdadero (24 bits)", [True, False], ["Sí (sin puntitos)", "No (original)"], True),
    ("pgxp", "3D sin temblores (PGXP)", [False, True], ["No", "Sí"], True),
    ("msaa", "Antialiasing MSAA", [1, 2, 4, 8], ["No", "2x", "4x", "8x"], True),
    ("tramado", "Tramado de la PS1", [True, False], ["Sí (original)", "No (más limpio)"], True),
    ("salida", "Imagen enviada", ["auto", "320x16", "640x8", "320x8", "640x16"],
     ["Automática (320x240 16 bits)", "320x240 16 bits", "640x240 8 bits (más detalle, menos color)",
      "320x240 8 bits (más fluido, menos color)", "640x240 16 bits (lento)"], False),
    ("envio", "Envío a la consola", ["rapido", "exacto", "clasico"],
     ["60 fps (auto: sólo lo que cambia)", "Sin pérdidas (sólo lo que cambia)", "Clásico (imagen entera)"], False),
    ("escalado", "Escalado en el PC", ["lanczos", "box", "bilinear"],
     ["Lanczos (nítido)", "Promedio (suave)", "Bilineal"], False),
    ("fxaa", "Suavizar bordes (FXAA)", [False, True], ["No", "Sí"], False),
    ("nitidez", "Nitidez extra", [0, 1, 2], ["No", "Poca", "Mucha"], False),
    ("filtro", "Filtro en la consola", [1, 0], ["Suave (bilineal)", "Nítido (píxeles)"], False),
    ("salida_audio", "Sonido: por dónde sale", ["consola", "pc", "ambos"],
     ["Consola (tele, su bocina o lo que tenga conectado)", "PC (bocinas o audífonos de la PC)",
      "Consola y PC a la vez (la PC suena un poco antes)"], False),
    ("dispositivo", "Sonido en la PC: aparato", ["defecto"], ["Predeterminado de Windows"], False),
    ("sonido", "Sonido: canales", ["estereo", "mono", "amplio", "invertido"],
     ["Estéreo (original)", "Mono", "Estéreo amplio (más envolvente)", "Estéreo invertido (izq./der.)"], False),
    ("tono", "Sonido: tono", ["digital", "calido", "graves", "claro"],
     ["Digital (tal cual)", "Cálido (como una tele CRT)", "Graves extra", "Voces claras"], False),
    ("volumen", "Sonido: volumen", [100, 125, 150, 50, 75], ["100%", "125%", "150%", "50%", "75%"], False),
    ("colchon", "Fluidez / retraso", [1, 2, 3], ["1 (menos retraso)", "2 (equilibrado)", "3 (más fluido)"], False),
]
CONFIG_DEFECTO = {"nucleo": "swan", "res3d": 4, "texfiltro": "bilinear", "truecolor": True, "pgxp": True,
                  "msaa": 1, "tramado": False, "salida": "auto", "escalado": "lanczos", "fxaa": False,
                  "nitidez": 1, "filtro": 1, "colchon": 2, "envio": "rapido",
                  "sonido": "estereo", "tono": "digital", "volumen": 100,
                  "salida_audio": "consola", "dispositivo": "defecto"}


def base_dir():
    if getattr(sys, "frozen", False):
        return os.path.dirname(sys.executable)
    return os.path.dirname(os.path.abspath(__file__))


def config_path():
    return os.path.join(base_dir(), "puente_config.json")


def load_config():
    cfg = dict(CONFIG_DEFECTO)
    try:
        with open(config_path(), "r", encoding="utf-8") as f:
            cfg.update(json.load(f))
    except (OSError, ValueError):
        pass
    return cfg


def save_config(cfg):
    try:
        with open(config_path(), "w", encoding="utf-8") as f:
            json.dump(cfg, f, indent=2)
    except OSError:
        pass


# ---------------------------------------------------------------------------
# BIOS: cualquier archivo de 512 KB que sea una BIOS de PS1, se llame como se llame
# ---------------------------------------------------------------------------
BIOS_NOMBRES = ["scph1001.bin", "scph5500.bin", "scph5501.bin", "scph5502.bin",
                "scph7001.bin", "scph101.bin", "scph7502.bin", "SCPH1001.BIN"]


def find_bios(dirs):
    best = None
    for d in dirs:
        try:
            names = os.listdir(d)
        except OSError:
            continue
        for n in names:
            p = os.path.join(d, n)
            try:
                if not os.path.isfile(p) or os.path.getsize(p) != 524288:
                    continue
                with open(p, "rb") as f:
                    data = f.read()
            except OSError:
                continue
            if b"Sony Computer Entertainment" not in data:
                continue
            us = any(k in n.lower() for k in ("1001", "5501", "7001", "7501", "101"))
            if best is None or (us and not best[1]):
                best = (p, us)
    return best[0] if best else None


def prepare_system_dir(bios):
    """Carpeta 'sistema' con la BIOS copiada con los nombres que buscan los núcleos."""
    sysd = os.path.join(base_dir(), "sistema")
    os.makedirs(sysd, exist_ok=True)
    if bios:
        with open(bios, "rb") as f:
            data = f.read()
        for n in BIOS_NOMBRES:
            p = os.path.join(sysd, n)
            try:
                if not os.path.exists(p) or os.path.getsize(p) != len(data):
                    with open(p, "wb") as f:
                        f.write(data)
            except OSError:
                pass
    return sysd


def ensure_core(name):
    path = os.path.join(base_dir(), name)
    if os.path.exists(path):
        return path
    url = NUCLEO_URL.format(name)
    print(f"No encuentro el núcleo {name}. Lo descargo de libretro:\n  {url}")
    import io
    import urllib.request
    import zipfile
    data = urllib.request.urlopen(url, timeout=120).read()
    with zipfile.ZipFile(io.BytesIO(data)) as z:
        dll = [n for n in z.namelist() if n.lower().endswith((".dll", ".so"))][0]
        with open(path, "wb") as f:
            f.write(z.read(dll))
    print("  listo.")
    return path


# ---------------------------------------------------------------------------
# libretro
# ---------------------------------------------------------------------------
class RetroGameInfo(ctypes.Structure):
    _fields_ = [("path", ctypes.c_char_p), ("data", ctypes.c_void_p),
                ("size", ctypes.c_size_t), ("meta", ctypes.c_char_p)]


class RetroSystemInfo(ctypes.Structure):
    _fields_ = [("library_name", ctypes.c_char_p), ("library_version", ctypes.c_char_p),
                ("valid_extensions", ctypes.c_char_p), ("need_fullpath", ctypes.c_bool),
                ("block_extract", ctypes.c_bool)]


class RetroGeometry(ctypes.Structure):
    _fields_ = [("base_width", ctypes.c_uint), ("base_height", ctypes.c_uint),
                ("max_width", ctypes.c_uint), ("max_height", ctypes.c_uint),
                ("aspect_ratio", ctypes.c_float)]


class RetroTiming(ctypes.Structure):
    _fields_ = [("fps", ctypes.c_double), ("sample_rate", ctypes.c_double)]


class RetroAVInfo(ctypes.Structure):
    _fields_ = [("geometry", RetroGeometry), ("timing", RetroTiming)]


class RetroVariable(ctypes.Structure):
    _fields_ = [("key", ctypes.c_char_p), ("value", ctypes.c_void_p)]


class RetroOptionValue(ctypes.Structure):
    _fields_ = [("value", ctypes.c_char_p), ("label", ctypes.c_char_p)]


class RetroOptionDefV1(ctypes.Structure):
    _fields_ = [("key", ctypes.c_char_p), ("desc", ctypes.c_char_p), ("info", ctypes.c_char_p),
                ("values", RetroOptionValue * 128), ("default_value", ctypes.c_char_p)]


class RetroOptionDefV2(ctypes.Structure):
    _fields_ = [("key", ctypes.c_char_p), ("desc", ctypes.c_char_p), ("desc_categorized", ctypes.c_char_p),
                ("info", ctypes.c_char_p), ("info_categorized", ctypes.c_char_p),
                ("category_key", ctypes.c_char_p),
                ("values", RetroOptionValue * 128), ("default_value", ctypes.c_char_p)]


class RetroOptionsV2(ctypes.Structure):
    _fields_ = [("categories", ctypes.c_void_p), ("definitions", ctypes.POINTER(RetroOptionDefV2))]


class RetroOptionsIntl(ctypes.Structure):
    _fields_ = [("us", ctypes.c_void_p), ("local", ctypes.c_void_p)]


ENV_CB = ctypes.CFUNCTYPE(ctypes.c_bool, ctypes.c_uint, ctypes.c_void_p)
VIDEO_CB = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint, ctypes.c_uint, ctypes.c_size_t)
AUDIO_CB = ctypes.CFUNCTYPE(None, ctypes.c_int16, ctypes.c_int16)
# printf del núcleo: los primeros argumentos variables llegan en registros como
# si fueran normales (x86-64 en Windows y Linux), así que leemos hasta 4.
LOG_CB = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p,
                          ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p)


def _fmt_log(fmt, args):
    import re
    out, k = [], 0

    def sub(m):
        nonlocal k
        spec = m.group(0)
        if spec == "%%":
            return "%"
        conv = spec[-1]
        if k >= len(args) or conv in "fFeEgGaA":
            return spec
        v = args[k] or 0
        k += 1
        try:
            if conv == "s":
                return ctypes.string_at(v).decode(errors="replace") if v else "(null)"
            if conv in "di":
                v &= 0xFFFFFFFF
                return str(v - (1 << 32) if v >= 1 << 31 else v)
            if conv in "uxXc":
                v &= 0xFFFFFFFF
                return chr(v) if conv == "c" else (format(v, conv) if conv != "u" else str(v))
        except Exception:
            pass
        return spec
    return re.sub(r"%[-+ #0-9.]*(?:hh|h|ll|l|z|j|t)?[%sdiuxXcfFeEgGaAp]", sub, fmt)
DEBUG = bool(os.environ.get("PUENTE_DEBUG"))
AUDIO_BATCH_CB = ctypes.CFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t)
POLL_CB = ctypes.CFUNCTYPE(None)
STATE_CB = ctypes.CFUNCTYPE(ctypes.c_int16, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint)

# N64 (bit de joypad_buttons_t.raw) -> RetroPad (PS1)
#   A=X(cruz)  B=cuadrado  C-der=circulo  C-arr=triangulo  L=L1  R=R1  Z=L2  C-aba=R2
#   C-izq=SELECT  START=START  cruceta=cruceta
N64_TO_RETRO = [(15, 0), (14, 1), (0, 8), (3, 9), (5, 10), (4, 11), (13, 12), (2, 13),
                (1, 2), (12, 3), (11, 4), (10, 5), (9, 6), (8, 7)]


def _enc(s):
    return s.encode("mbcs" if os.name == "nt" else "utf-8")


# ---------------------------------------------------------------------------
# OpenGL para núcleos que dibujan con la tarjeta gráfica (SwanStation...)
# ---------------------------------------------------------------------------
class RetroHWRender(ctypes.Structure):
    _fields_ = [("context_type", ctypes.c_int), ("context_reset", ctypes.c_void_p),
                ("get_current_framebuffer", ctypes.c_void_p), ("get_proc_address", ctypes.c_void_p),
                ("depth", ctypes.c_bool), ("stencil", ctypes.c_bool), ("bottom_left_origin", ctypes.c_bool),
                ("version_major", ctypes.c_uint), ("version_minor", ctypes.c_uint),
                ("cache_context", ctypes.c_bool), ("context_destroy", ctypes.c_void_p),
                ("debug_context", ctypes.c_bool)]


FB_CB = ctypes.CFUNCTYPE(ctypes.c_size_t)
PROC_CB = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_char_p)
VOID_CB = ctypes.CFUNCTYPE(None)
HW_FRAME_VALID = ctypes.c_void_p(-1).value

GL_FRAMEBUFFER, GL_READ_FRAMEBUFFER, GL_RENDERBUFFER = 0x8D40, 0x8CA8, 0x8D41
GL_COLOR_ATTACHMENT0, GL_DEPTH_ATTACHMENT, GL_DEPTH_STENCIL_ATTACHMENT = 0x8CE0, 0x8D00, 0x821A
GL_DEPTH24_STENCIL8, GL_DEPTH_COMPONENT24 = 0x88F0, 0x81A6
GL_TEXTURE_2D, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE = 0x0DE1, 0x8058, 0x1908, 0x1401
GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_LINEAR = 0x2801, 0x2800, 0x2601
GL_PACK_ALIGNMENT, GL_FRAMEBUFFER_COMPLETE = 0x0D05, 0x8CD5


class GLContext:
    """Contexto OpenGL invisible: GLFW (Windows) o EGL sin pantalla (Linux)."""

    def __init__(self, major, minor, core):
        self.backend = None
        try:
            import glfw
            if not glfw.init():
                raise RuntimeError("glfw.init")
            glfw.window_hint(glfw.VISIBLE, False)
            if major:
                glfw.window_hint(glfw.CONTEXT_VERSION_MAJOR, major)
                glfw.window_hint(glfw.CONTEXT_VERSION_MINOR, minor)
            if core:
                glfw.window_hint(glfw.OPENGL_PROFILE, glfw.OPENGL_CORE_PROFILE)
            self.win = glfw.create_window(64, 64, "PSX64", None, None)
            if not self.win:
                raise RuntimeError("no se pudo crear la ventana OpenGL")
            glfw.make_context_current(self.win)
            self.glfw = glfw
            self.backend = "glfw"
        except ImportError:
            self._egl(major, minor, core)

    def _egl(self, major, minor, core):
        egl = ctypes.CDLL("libEGL.so.1")
        egl.eglGetProcAddress.restype = ctypes.c_void_p
        egl.eglGetProcAddress.argtypes = [ctypes.c_char_p]
        egl.eglGetPlatformDisplay = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_uint, ctypes.c_void_p, ctypes.c_void_p)(
            egl.eglGetProcAddress(b"eglGetPlatformDisplay"))
        dpy = egl.eglGetPlatformDisplay(0x31DD, None, None)          # EGL_PLATFORM_SURFACELESS_MESA
        egl.eglInitialize.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
        if not egl.eglInitialize(dpy, None, None):
            raise RuntimeError("EGL no disponible")
        egl.eglBindAPI(0x30A2)                                       # EGL_OPENGL_API
        attrs = (ctypes.c_int * 5)(0x3040, 0x0008, 0x3038, 0, 0)     # RENDERABLE_TYPE=OPENGL_BIT
        cfg = ctypes.c_void_p()
        n = ctypes.c_int()
        egl.eglChooseConfig.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]
        egl.eglChooseConfig(dpy, attrs, ctypes.byref(cfg), 1, ctypes.byref(n))
        ca = [0x3098, major or 2, 0x30FB, minor or 1]
        if core:
            ca += [0x30FD, 1]                                        # PROFILE_MASK = CORE
        ca += [0x3038]
        cattrs = (ctypes.c_int * len(ca))(*ca)
        egl.eglCreateContext.restype = ctypes.c_void_p
        egl.eglCreateContext.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
        ctx = egl.eglCreateContext(dpy, cfg, None, cattrs)
        if not ctx:
            raise RuntimeError("no se pudo crear el contexto OpenGL")
        egl.eglMakeCurrent.argtypes = [ctypes.c_void_p] * 4
        egl.eglMakeCurrent(dpy, None, None, ctx)
        self.egl, self.dpy, self.ctx = egl, dpy, ctx
        self.backend = "egl"

    def get_proc(self, name):
        if self.backend == "glfw":
            p = self.glfw.get_proc_address(name.decode() if isinstance(name, bytes) else name)
            return ctypes.cast(p, ctypes.c_void_p).value if p else 0
        return self.egl.eglGetProcAddress(name if isinstance(name, bytes) else name.encode()) or 0

    def fn(self, name, restype, *argtypes):
        addr = self.get_proc(name.encode())
        if not addr:
            raise RuntimeError(f"falta la función OpenGL {name}")
        return ctypes.CFUNCTYPE(restype, *argtypes)(addr)

    def destroy(self):
        try:
            if self.backend == "glfw":
                self.glfw.destroy_window(self.win)
            elif self.backend == "egl":
                self.egl.eglMakeCurrent(self.dpy, None, None, None)
                self.egl.eglDestroyContext(self.dpy, self.ctx)
        except Exception:
            pass


class HWRenderer:
    """Framebuffer donde dibuja el núcleo y lectura de cada imagen."""

    def __init__(self, cb, width, height):
        self.cb = cb
        core = cb.context_type == 3
        self.gl = GLContext(cb.version_major, cb.version_minor, core)
        g = self.gl
        u, i, p = ctypes.c_uint, ctypes.c_int, ctypes.c_void_p
        self.glGenFramebuffers = g.fn("glGenFramebuffers", None, i, p)
        self.glBindFramebuffer = g.fn("glBindFramebuffer", None, u, u)
        self.glGenTextures = g.fn("glGenTextures", None, i, p)
        self.glBindTexture = g.fn("glBindTexture", None, u, u)
        self.glTexImage2D = g.fn("glTexImage2D", None, u, i, i, i, i, i, u, u, p)
        self.glTexParameteri = g.fn("glTexParameteri", None, u, u, i)
        self.glFramebufferTexture2D = g.fn("glFramebufferTexture2D", None, u, u, u, u, i)
        self.glGenRenderbuffers = g.fn("glGenRenderbuffers", None, i, p)
        self.glBindRenderbuffer = g.fn("glBindRenderbuffer", None, u, u)
        self.glRenderbufferStorage = g.fn("glRenderbufferStorage", None, u, u, i, i)
        self.glFramebufferRenderbuffer = g.fn("glFramebufferRenderbuffer", None, u, u, u, u)
        self.glCheckFramebufferStatus = g.fn("glCheckFramebufferStatus", u, u)
        self.glReadPixels = g.fn("glReadPixels", None, i, i, i, i, u, u, p)
        self.glPixelStorei = g.fn("glPixelStorei", None, u, i)
        self.glBindBuffer = g.fn("glBindBuffer", None, u, u)
        self.glBlitFramebuffer = g.fn("glBlitFramebuffer", None, i, i, i, i, i, i, i, i, u, u)
        self.glIsEnabled = g.fn("glIsEnabled", ctypes.c_ubyte, u)
        self.glDisable = g.fn("glDisable", None, u)
        self.glEnable = g.fn("glEnable", None, u)
        self.small = {}                     # framebuffers pequeños para reducir en la GPU
        self.fbo = 0
        self.size = (0, 0)
        self.ensure(width, height)
        # devolver al núcleo nuestro framebuffer y las funciones de OpenGL
        self.fb_cb = FB_CB(lambda: self.fbo)
        self.proc_cb = PROC_CB(lambda name: self.gl.get_proc(name))
        self.buf = None

    def ensure(self, w, h):
        """Framebuffer al menos de w x h (se rehace si el núcleo sube la resolución)."""
        if w <= self.size[0] and h <= self.size[1]:
            return
        w, h = max(w, 1024, self.size[0]), max(h, 1024, self.size[1])
        self._make_fbo(w, h)
        self.size = (w, h)

    def _make_fbo(self, w, h, color_only=False, keep=True):
        fbo, tex, rb = ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint()
        self.glGenFramebuffers(1, ctypes.byref(fbo))
        self.glBindFramebuffer(GL_FRAMEBUFFER, fbo.value)
        self.glGenTextures(1, ctypes.byref(tex))
        self.glBindTexture(GL_TEXTURE_2D, tex.value)
        self.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, None)
        self.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR)
        self.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR)
        self.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex.value, 0)
        if self.cb.depth and not color_only:
            self.glGenRenderbuffers(1, ctypes.byref(rb))
            self.glBindRenderbuffer(GL_RENDERBUFFER, rb.value)
            if self.cb.stencil:
                self.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h)
                self.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb.value)
            else:
                self.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h)
                self.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb.value)
        st = self.glCheckFramebufferStatus(GL_FRAMEBUFFER)
        if st != GL_FRAMEBUFFER_COMPLETE:
            raise RuntimeError(f"framebuffer OpenGL incompleto ({st:#x})")
        if keep:
            self.fbo = fbo.value
        return fbo.value

    def _small_fbo(self, w, h, tag=""):
        if (w, h, tag) not in self.small:
            self.small[(w, h, tag)] = self._make_fbo(w, h, color_only=True, keep=False)
        return self.small[(w, h, tag)]

    def read(self, w, h, max_w=640, max_h=480):
        """Reduce la imagen en la GPU (mitades sucesivas = promedio exacto, o sea
        supermuestreo), la pone del derecho y la lee. Devuelve como mucho max_w x max_h."""
        scissor = self.glIsEnabled(0x0C11)
        if scissor:
            self.glDisable(0x0C11)
        self.glBindBuffer(0x88EB, 0)                    # sin GL_PIXEL_PACK_BUFFER del núcleo
        src, cw, ch = self.fbo, w, h
        while cw > 2 * max_w or ch > 2 * max_h:         # mitades mientras sobre mucho
            nw, nh = max(1, (cw + 1) // 2), max(1, (ch + 1) // 2)
            dst = self._small_fbo(nw, nh)
            self.glBindFramebuffer(GL_READ_FRAMEBUFFER, src)
            self.glBindFramebuffer(0x8CA9, dst)
            self.glBlitFramebuffer(0, 0, cw, ch, 0, 0, nw, nh, 0x4000, GL_LINEAR)
            src, cw, ch = dst, nw, nh
        fw, fh = min(cw, max_w * 2), min(ch, max_h * 2)
        if (fw, fh) != (cw, ch):
            fw, fh = max(1, fw), max(1, fh)
        dst = self._small_fbo(fw, fh, "final")         # distinto del origen: nunca sobre sí mismo
        self.glBindFramebuffer(GL_READ_FRAMEBUFFER, src)
        self.glBindFramebuffer(0x8CA9, dst)
        if self.cb.bottom_left_origin:                  # dar la vuelta: filas de arriba abajo
            self.glBlitFramebuffer(0, 0, cw, ch, 0, fh, fw, 0, 0x4000, GL_LINEAR)
        else:
            self.glBlitFramebuffer(0, 0, cw, ch, 0, 0, fw, fh, 0x4000, GL_LINEAR)
        n = fw * fh * 4
        if self.buf is None or len(self.buf) < n:
            self.buf = ctypes.create_string_buffer(n)
        self.glBindFramebuffer(GL_READ_FRAMEBUFFER, dst)
        self.glPixelStorei(GL_PACK_ALIGNMENT, 1)
        self.glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, self.buf)
        self.glBindFramebuffer(GL_FRAMEBUFFER, self.fbo)
        if scissor:
            self.glEnable(0x0C11)
        return (self.buf.raw[:n], fw, fh, fw * 4, "gl")

    def destroy(self):
        self.gl.destroy()


class Juego:
    def __init__(self, core_path, game_path, pad, cfg, sysdir, audio_out):
        self.lib = None
        self.inited = self.loaded = False
        self.hw = None
        self.hw_destroy = None
        try:
            self._start(core_path, game_path, pad, cfg, sysdir, audio_out)
        except BaseException:
            self.close()                      # dejar el núcleo descargado para el plan B
            raise

    def _start(self, core_path, game_path, pad, cfg, sysdir, audio_out):
        self.pad = pad
        self.cfg = cfg
        self.audio_out = audio_out           # función(bytes big-endian estéreo 44100)
        self.fmt = 0                         # 0RGB1555 por defecto
        self.raw = None                      # (bytes, w, h, pitch, fmt) del último cuadro
        self.new_frame = False
        self.keep = []
        self.last_log = []                   # últimos avisos del núcleo
        self.mask = 0                        # botones que el juego no ve (atajos)
        self.fx = AudioFX(cfg)                # opciones de sonido
        self.declared = {}                   # opciones que anuncia el núcleo: clave -> (valores, defecto)
        self.values = {}                     # clave -> valor elegido (bytes)
        self.rate = 44100.0
        self.hw = None                       # HWRenderer si el núcleo dibuja con OpenGL
        self.hw_cb = None                    # copia de su retro_hw_render_callback
        self.hw_reset = self.hw_destroy = None
        self.fb_cb = FB_CB(lambda: self.hw.fbo if self.hw else 0)
        self.proc_cb = PROC_CB(lambda name: (self.hw.gl.get_proc(name) if self.hw else 0))
        self.sysdir_b = ctypes.create_string_buffer(_enc(sysdir))
        savedir = os.path.join(base_dir(), "guardados")
        os.makedirs(savedir, exist_ok=True)
        self.savedir_b = ctypes.create_string_buffer(_enc(savedir))
        self.state_path = os.path.join(savedir, os.path.splitext(os.path.basename(game_path))[0] + ".estado")
        self.quick_path = os.path.join(savedir, os.path.splitext(os.path.basename(game_path))[0] + ".rapido")
        self.fps = 60.0

        self.lib = ctypes.CDLL(core_path)
        L = self.lib
        self.cb_env = ENV_CB(self._env)
        self.cb_log = LOG_CB(self._log)
        self.cb_video = VIDEO_CB(self._video)
        self.cb_audio = AUDIO_CB(self._audio1)
        self.cb_batch = AUDIO_BATCH_CB(self._audio)
        self.cb_poll = POLL_CB(lambda: None)
        self.cb_state = STATE_CB(self._state)
        L.retro_set_environment(self.cb_env)
        L.retro_set_video_refresh(self.cb_video)
        L.retro_set_audio_sample(self.cb_audio)
        L.retro_set_audio_sample_batch(self.cb_batch)
        L.retro_set_input_poll(self.cb_poll)
        L.retro_set_input_state(self.cb_state)
        L.retro_init()
        self.inited = True

        info = RetroSystemInfo()
        L.retro_get_system_info(ctypes.byref(info))
        print(f"Núcleo: {info.library_name.decode()} {info.library_version.decode()}")
        gpath = os.path.abspath(game_path)
        gi = RetroGameInfo()
        gi.path = _enc(gpath)
        if not info.need_fullpath:
            with open(gpath, "rb") as f:
                blob = f.read()
            buf = ctypes.create_string_buffer(blob, len(blob))
            self.keep.append(buf)
            gi.data = ctypes.cast(buf, ctypes.c_void_p)
            gi.size = len(blob)
        L.retro_load_game.restype = ctypes.c_bool
        if not L.retro_load_game(ctypes.byref(gi)):
            extra = ("\n  El núcleo dijo: " + "\n  ".join(self.last_log[-5:])) if self.last_log else ""
            raise RuntimeError("el núcleo no pudo cargar el juego (¿falta la BIOS? ¿formato?)" + extra)
        self.loaded = True
        av = RetroAVInfo()
        L.retro_get_system_av_info(ctypes.byref(av))
        self.fps = av.timing.fps or 60.0
        self.rate = av.timing.sample_rate or 44100.0
        if self.hw_cb is not None:
            try:
                self.hw = HWRenderer(self.hw_cb, av.geometry.max_width, av.geometry.max_height)
            except Exception as e:
                raise RuntimeError(f"OpenGL no disponible ({e}); elige Beetle PSX en Opciones")
            print(f"Dibujando con la tarjeta gráfica (OpenGL {self.hw_cb.version_major}.{self.hw_cb.version_minor})")
            if self.hw_reset:
                self.hw_reset()
        try:
            L.retro_set_controller_port_device(0, 1)
        except Exception:
            pass
        self._dump_options()
        print(f"Juego cargado: {os.path.basename(gpath)}  ({self.fps:.2f} cuadros/s)")

    # -- opciones del núcleo --------------------------------------------
    def _declare(self, key, values, default):
        if key:
            self.declared[key] = (values, default)

    def _pick(self, key):
        """Valor que queremos para una opción del núcleo según la configuración."""
        values, default = self.declared.get(key, ([], None))
        k = key.lower()

        def first(pred):
            for v in values:
                if pred(v.lower()):
                    return v
            return None
        cfg = self.cfg
        import re

        def num(n):        # "4", "4x", "4x(native)"... pero no "16" para el 1
            return first(lambda v: re.match(rf"^{n}(?!\d)", v) is not None)

        def onoff(on):     # true/false, enabled/disabled, on/off
            if on:
                return first(lambda v: v in ("true", "enabled", "on", "yes"))
            return first(lambda v: v in ("false", "disabled", "off", "no"))

        def pick(v):
            return v if v is not None else default

        k2 = k.replace("_", "").replace(".", "")
        if "renderer" in k2 and cfg.get("_software"):         # plan B: sin OpenGL
            return pick(first(lambda v: "software" in v))
        if "renderer" in k2:                                   # dibujar con OpenGL
            return pick(first(lambda v: "opengl" in v or v.endswith("_gl")) or first(lambda v: v == "hardware"))
        if "resolutionscale" in k2 or "internalresolution" in k2:
            return pick(num(cfg["res3d"]))
        if "texturefilter" in k2 or k.endswith("_hw_filter") or k2.endswith("filter") and "texture" in k2:
            want = {"nearest": ("nearest", "none", "disabled"), "bilinear": ("bilinear",),
                    "jinc2": ("jinc2", "jinc"), "xbr": ("xbr",)}[cfg["texfiltro"]]
            return pick(first(lambda v: any(v == w for w in want)) or
                        first(lambda v: any(v.startswith(w) and "binalpha" not in v for w in want)))
        if "truecolor" in k2 or k.endswith("_hw_depth"):
            if "depth" in k2:
                return pick(first(lambda v: v.startswith("32") if cfg["truecolor"] else v.startswith("16")))
            return pick(onoff(cfg["truecolor"]))
        if "msaa" in k2:
            return pick(num(cfg["msaa"]) if cfg["msaa"] > 1 else (num(1) or onoff(False)))
        if "pgxpmode" in k2:     # "memoria" a secas: el modo CPU rompe juegos (p. ej. Castlevania SOTN)
            return pick(first(lambda v: "memory" in v and "cpu" not in v) if cfg["pgxp"]
                        else first(lambda v: v == "disabled"))
        if "pgxpcpu" in k2:
            return pick(onoff(False))
        if "pgxpenable" in k2 or "pgxptexture" in k2 or "pgxpvertex" in k2:
            return pick(onoff(cfg["pgxp"]))
        if "dither" in k2:
            if "scaled" in k2:                                  # tramado escalado: sólo si se quiere tramado
                return pick(onoff(cfg["tramado"]))
            if cfg["tramado"]:
                return pick(first(lambda v: "native" in v or v in ("enabled", "true") or v.startswith("1x")))
            return pick(first(lambda v: v in ("disabled", "false", "off")))
        return default

    def _dump_options(self):
        try:
            with open(os.path.join(base_dir(), "opciones_nucleo.txt"), "w", encoding="utf-8") as f:
                for k, (vals, d) in sorted(self.declared.items()):
                    v = self.values[k].value.decode() if k in self.values else d
                    f.write(f"{k} = {v}   (posibles: {' | '.join(vals)})\n")
        except OSError:
            pass

    def _env(self, cmd, data):
        r = self._env2(cmd, data)
        if DEBUG:
            print(f"  env {cmd & 0xFFFF:3d} -> {r}")
        return r

    def _env2(self, cmd, data):
        cmd &= 0xFFFF
        try:
            if cmd == 27:                                    # GET_LOG_INTERFACE
                ctypes.cast(data, ctypes.POINTER(ctypes.c_void_p))[0] = ctypes.cast(self.cb_log, ctypes.c_void_p).value
                return True
            if cmd == 10:                                    # SET_PIXEL_FORMAT
                fmt = ctypes.cast(data, ctypes.POINTER(ctypes.c_int))[0]
                if fmt in (0, 1, 2):
                    self.fmt = fmt
                    return True
                return False
            if cmd == 3:                                     # GET_CAN_DUPE
                ctypes.cast(data, ctypes.POINTER(ctypes.c_bool))[0] = True
                return True
            if cmd == 9:                                     # GET_SYSTEM_DIRECTORY (BIOS)
                ctypes.cast(data, ctypes.POINTER(ctypes.c_void_p))[0] = ctypes.addressof(self.sysdir_b)
                return True
            if cmd == 31:                                    # GET_SAVE_DIRECTORY
                ctypes.cast(data, ctypes.POINTER(ctypes.c_void_p))[0] = ctypes.addressof(self.savedir_b)
                return True
            if cmd == 32:                                    # SET_SYSTEM_AV_INFO
                av = ctypes.cast(data, ctypes.POINTER(RetroAVInfo))[0]
                if self.hw:
                    self.hw.ensure(av.geometry.max_width, av.geometry.max_height)
                if av.timing.fps > 0:
                    self.fps = av.timing.fps
                if av.timing.sample_rate > 0:
                    self.rate = av.timing.sample_rate
                return True
            if cmd == 14:                                    # SET_HW_RENDER
                cb = ctypes.cast(data, ctypes.POINTER(RetroHWRender))[0]
                if cb.context_type not in (1, 3):            # sólo OpenGL / OpenGL core
                    return False
                cb.get_current_framebuffer = ctypes.cast(self.fb_cb, ctypes.c_void_p).value
                cb.get_proc_address = ctypes.cast(self.proc_cb, ctypes.c_void_p).value
                self.hw_cb = RetroHWRender.from_buffer_copy(cb)
                self.hw_reset = VOID_CB(cb.context_reset) if cb.context_reset else None
                self.hw_destroy = VOID_CB(cb.context_destroy) if cb.context_destroy else None
                return True
            if cmd == 56:                                    # GET_PREFERRED_HW_RENDER
                ctypes.cast(data, ctypes.POINTER(ctypes.c_uint))[0] = 3      # OpenGL core
                return True
            if cmd == 44:                                    # SET_HW_SHARED_CONTEXT
                return True
            if cmd == 52:                                    # GET_CORE_OPTIONS_VERSION
                ctypes.cast(data, ctypes.POINTER(ctypes.c_uint))[0] = 2
                return True
            if cmd == 16:                                    # SET_VARIABLES (formato antiguo)
                arr = ctypes.cast(data, ctypes.POINTER(RetroVariable))
                i = 0
                while arr[i].key:
                    desc = ctypes.cast(arr[i].value, ctypes.c_char_p).value or b""
                    vals = desc.decode(errors="ignore").split(";", 1)[-1].strip().split("|")
                    self._declare(arr[i].key.decode(), vals, vals[0] if vals else None)
                    i += 1
                return True
            if cmd in (53, 54):                              # SET_CORE_OPTIONS (v1) / INTL
                ptr = data
                if cmd == 54:
                    ptr = ctypes.cast(data, ctypes.POINTER(RetroOptionsIntl))[0].us
                arr = ctypes.cast(ptr, ctypes.POINTER(RetroOptionDefV1))
                i = 0
                while arr[i].key:
                    d = arr[i]
                    vals = [v.value.decode() for v in d.values if v.value]
                    self._declare(d.key.decode(), vals, d.default_value.decode() if d.default_value else None)
                    i += 1
                return True
            if cmd in (67, 68):                              # SET_CORE_OPTIONS_V2 / INTL
                ptr = data
                if cmd == 68:
                    ptr = ctypes.cast(data, ctypes.POINTER(RetroOptionsIntl))[0].us
                opts = ctypes.cast(ptr, ctypes.POINTER(RetroOptionsV2))[0]
                arr = opts.definitions
                i = 0
                while arr[i].key:
                    d = arr[i]
                    vals = [v.value.decode() for v in d.values if v.value]
                    self._declare(d.key.decode(), vals, d.default_value.decode() if d.default_value else None)
                    i += 1
                return True
            if cmd == 15:                                    # GET_VARIABLE
                var = ctypes.cast(data, ctypes.POINTER(RetroVariable))[0]
                key = var.key.decode() if var.key else ""
                if key not in self.values:
                    v = self._pick(key)
                    if v is None:
                        return False
                    self.values[key] = ctypes.create_string_buffer(v.encode())
                ctypes.cast(data, ctypes.POINTER(RetroVariable))[0].value = ctypes.addressof(self.values[key])
                return True
            if cmd == 17:                                    # GET_VARIABLE_UPDATE
                ctypes.cast(data, ctypes.POINTER(ctypes.c_bool))[0] = False
                return True
            if cmd == 37:                                    # SET_GEOMETRY
                if self.hw:
                    g = ctypes.cast(data, ctypes.POINTER(RetroGeometry))[0]
                    self.hw.ensure(g.max_width, g.max_height)
                return True
            if cmd in (8, 11, 35, 55, 69):                   # rendimiento, descriptores, mandos...
                return True
        except Exception as e:
            print(f"(aviso del frontend: {e})")
        return False

    def _log(self, level, fmt, a1, a2, a3, a4):
        if level >= 2 or DEBUG:
            txt = _fmt_log((fmt or b"").decode(errors="replace"), [a1, a2, a3, a4]).rstrip()
            if txt:
                self.last_log.append(txt)
                del self.last_log[:-20]
                if DEBUG or level >= 3:
                    print(f"  núcleo: {txt}")

    # -- imagen, sonido, mando --------------------------------------------
    def _video(self, data, w, h, pitch):
        if not data:                                         # imagen repetida
            self.new_frame = self.raw is not None
            return
        if data == HW_FRAME_VALID:                           # imagen en el framebuffer OpenGL
            if self.hw:
                ow, oh, _ = out_size(self.cfg, w, h)
                self.raw = self.hw.read(w, h, ow, oh)
                self.new_frame = True
            return
        self.raw = (ctypes.string_at(data, pitch * h), w, h, pitch, self.fmt)
        self.new_frame = True

    def _audio(self, data, frames):
        if frames:
            b = np.frombuffer(ctypes.string_at(data, frames * 4), dtype="<i2")
            if abs(self.rate - 44100.0) > 1:
                n_out = int(round(frames * 44100.0 / self.rate))
                src = b.reshape(-1, 2).astype(np.float32)
                x = np.linspace(0, frames - 1, n_out)
                b = np.stack([np.interp(x, np.arange(frames), src[:, c]) for c in (0, 1)], 1).astype(np.int16).ravel()
            b = self.fx.process(b.reshape(-1, 2)).ravel()
            self.audio_out(b.astype(">i2").tobytes())
        return frames

    def _audio1(self, l, r):
        b = self.fx.process(np.array([[l, r]], dtype=np.int16))
        self.audio_out(b.astype(">i2").tobytes())

    def _state(self, port, device, index, id_):
        if port != 0:
            return 0
        device &= 0xFF
        raw = self.pad.get("buttons", 0) & ~self.mask
        sx, sy = self.pad.get("sx", 0), self.pad.get("sy", 0)
        if device == 1:                                      # JOYPAD
            pressed = 0
            for bit, rid in N64_TO_RETRO:
                if (raw >> bit) & 1:
                    pressed |= 1 << rid
            if sy > 40: pressed |= 1 << 4
            if sy < -40: pressed |= 1 << 5
            if sx < -40: pressed |= 1 << 6
            if sx > 40: pressed |= 1 << 7
            if id_ == 256:
                return pressed
            return 1 if (pressed >> id_) & 1 else 0
        if device == 5 and index == 0:                       # ANALOG, stick izquierdo
            v = sx if id_ == 0 else -sy
            return max(-32767, min(32767, v * 400))
        return 0

    # -- partidas guardadas ---------------------------------------------
    def save_state(self, path=None):
        path = path or self.state_path
        try:
            self.lib.retro_serialize_size.restype = ctypes.c_size_t
            self.lib.retro_serialize.restype = ctypes.c_bool
            n = self.lib.retro_serialize_size()
            if not n:
                return False
            buf = ctypes.create_string_buffer(n)
            if not self.lib.retro_serialize(buf, ctypes.c_size_t(n)):
                return False
            tmp = path + ".tmp"
            with open(tmp, "wb") as f:
                f.write(buf.raw)
            os.replace(tmp, path)
            return True
        except Exception as e:
            print(f"No se pudo guardar la partida: {e}")
            return False

    def load_state(self, path=None):
        try:
            with open(path or self.state_path, "rb") as f:
                blob = f.read()
            self.lib.retro_unserialize.restype = ctypes.c_bool
            buf = ctypes.create_string_buffer(blob, len(blob))
            return bool(self.lib.retro_unserialize(buf, ctypes.c_size_t(len(blob))))
        except OSError:
            return False

    def run_frame(self):
        self.lib.retro_run()

    def close(self):
        if self.lib is None:
            return
        try:
            if self.hw and self.hw_destroy:
                self.hw_destroy()
            if self.loaded:
                self.lib.retro_unload_game()
            if self.inited:
                self.lib.retro_deinit()
        except Exception:
            pass
        self.loaded = self.inited = False
        if self.hw:
            self.hw.destroy()
            self.hw = None
        try:   # descargar la DLL para arrancar otro juego desde cero
            import _ctypes
            if os.name == "nt":
                _ctypes.FreeLibrary(self.lib._handle)
            else:
                _ctypes.dlclose(self.lib._handle)
        except Exception:
            pass
        self.lib = None


def state_path_for(game_path):
    return os.path.join(base_dir(), "guardados", os.path.splitext(os.path.basename(game_path))[0] + ".estado")

# ---------------------------------------------------------------------------
# Imagen: cuadro del núcleo -> filtros -> formato de la consola
# ---------------------------------------------------------------------------
from PIL import Image, ImageDraw, ImageFilter, ImageFont

RAW_MODES = {1: "BGRX", 2: "BGR;16", 0: "BGR;15"}
RESAMPLE = {"lanczos": Image.LANCZOS, "box": Image.BOX, "bilinear": Image.BILINEAR}


def out_size(cfg, w, h):
    """Tamaño y bits de la imagen que va a la consola."""
    mode = cfg["salida"]
    if mode == "auto":
        mode = "320x16"     # color idéntico al de la PS1 (15 bits); 8 bits pierde precisión
    ow = 640 if mode.startswith("640") else 320
    bits = 8 if mode.endswith("x8") else 16
    return ow, 240, bits


def raw_to_image(raw):
    data, w, h, pitch, fmt = raw
    if fmt in ("gl", "gl_flip"):                             # leído de OpenGL (RGBA)
        img = Image.frombuffer("RGB", (w, h), data, "raw", "RGBX", pitch, -1 if fmt == "gl_flip" else 1)
    else:
        img = Image.frombuffer("RGB", (w, h), data, "raw", RAW_MODES.get(fmt, "BGRX"), pitch, 1)
    return img if img.mode == "RGB" else img.convert("RGB")


def edge_smooth(img):
    """Suavizado de bordes tipo FXAA: mezcla sólo donde hay un borde con contraste."""
    a = np.asarray(img, dtype=np.float32)
    lum = a @ np.array([0.299, 0.587, 0.114], dtype=np.float32)
    p = np.pad(lum, 1, mode="edge")
    n, s, w_, e = p[:-2, 1:-1], p[2:, 1:-1], p[1:-1, :-2], p[1:-1, 2:]
    lmax = np.maximum.reduce([lum, n, s, w_, e])
    lmin = np.minimum.reduce([lum, n, s, w_, e])
    edge = (lmax - lmin) > np.maximum(24.0, lmax * 0.12)
    ap = np.pad(a, ((1, 1), (1, 1), (0, 0)), mode="edge")
    avg = (ap[:-2, 1:-1] + ap[2:, 1:-1] + ap[1:-1, :-2] + ap[1:-1, 2:]) * 0.25
    out = np.where(edge[..., None], a * 0.5 + avg * 0.5, a)
    return Image.fromarray(out.clip(0, 255).astype(np.uint8), "RGB")


def process(raw, cfg):
    img = raw_to_image(raw)
    ow, oh, bits = out_size(cfg, img.width, img.height)
    if img.size != (ow, oh):
        # supermuestreo: promediar bloques enteros (rápido) y terminar con el filtro elegido
        k = min(img.width // ow, img.height // oh)
        if k >= 2:
            img = img.reduce(k)
        if img.size != (ow, oh):
            img = img.resize((ow, oh), RESAMPLE.get(cfg["escalado"], Image.LANCZOS))
    if cfg["fxaa"]:
        img = edge_smooth(img)
    if cfg["nitidez"]:
        img = img.filter(ImageFilter.UnsharpMask(radius=1.0, percent=60 * cfg["nitidez"], threshold=2))
    return img, bits


def encode(img, bits):
    """Devuelve (formato, ancho, alto, bytes) para la consola."""
    w, h = img.size
    if bits == 16:
        c = np.asarray(img, dtype=np.uint16)
        px = ((c[..., 0] >> 3) << 11) | ((c[..., 1] >> 3) << 6) | ((c[..., 2] >> 3) << 1) | 1
        return 0, w, h, px.astype(">u2").tobytes()
    q = img.quantize(colors=256, method=Image.Quantize.FASTOCTREE)
    pal = (q.getpalette() or [])[:768]
    pal += [0] * (768 - len(pal))
    p = np.array(pal, dtype=np.uint16).reshape(256, 3)
    tl = ((p[:, 0] >> 3) << 11) | ((p[:, 1] >> 3) << 6) | ((p[:, 2] >> 3) << 1) | 1
    return 1, w, h, tl.astype(">u2").tobytes() + q.tobytes()


BAND_H = 8
KEYFRAME = 0xFFFFFFFF
BUDGET_60 = 95_000          # bytes por imagen que caben en 1/60 s (cable + cartucho)


def to5551(img):
    c = np.asarray(img, dtype=np.uint16)
    return (((c[..., 0] >> 3) << 11) | ((c[..., 1] >> 3) << 6) | ((c[..., 2] >> 3) << 1) | 1).astype(np.uint16)


def _pal_bytes(pal, n):
    p = np.zeros(n, dtype=">u2")
    p[:len(pal)] = pal
    return p.tobytes()


def _pad_idx(idx):
    return idx.astype(np.uint8).tobytes()


# Bits que se quitan a (rojo, verde, azul) hasta que la franja tenga <= 256 colores.
# El color de cada grupo es la MEDIA de sus puntos, así el error medio es pequeño.
_STEPS = [(1, 0, 1), (1, 1, 1), (2, 1, 2), (2, 2, 2), (3, 2, 3), (3, 3, 3), (4, 3, 4)]


def reduce_band(blk):
    """256 colores para una franja de 16 bits, rápido (sin cuantizador lento)."""
    r = ((blk >> 11) & 31).ravel()
    g = ((blk >> 6) & 31).ravel()
    bl = ((blk >> 1) & 31).ravel()
    for sr, sg, sb in _STEPS:
        key = ((r >> sr) << 10) | ((g >> sg) << 5) | (bl >> sb)
        occ = np.bincount(key, minlength=32768)
        if np.count_nonzero(occ) <= 256:
            break
    lut = np.cumsum(occ > 0) - 1
    inv = lut[key]
    nu = int(lut[-1]) + 1
    n = np.bincount(inv, minlength=nu).astype(np.float64)
    mr = np.bincount(inv, weights=r, minlength=nu) / n
    mg = np.bincount(inv, weights=g, minlength=nu) / n
    mb = np.bincount(inv, weights=bl, minlength=nu) / n
    tl = np.zeros(256, dtype=np.uint16)
    tl[:nu] = ((np.rint(mr).astype(np.uint16) << 11) | (np.rint(mg).astype(np.uint16) << 6)
               | (np.rint(mb).astype(np.uint16) << 1) | 1)
    return tl, inv.reshape(blk.shape)


def _lowpass_fir(fc, taps):
    """Filtro paso bajo (sinc con ventana) normalizado a ganancia 1."""
    n = np.arange(taps) - (taps - 1) / 2
    h = np.sinc(2 * fc / 44100.0 * n) * np.hamming(taps)
    return (h / h.sum()).astype(np.float32)


class AudioFX:
    """Opciones de sonido, aplicadas en el PC antes de enviar (44100 Hz estéreo).
    Todos los filtros tienen el mismo retraso (200 muestras, 4,5 ms) para que
    se puedan mezclar con el sonido original sin que se anulen."""
    TAPS = 401
    FIRS = {"calido": _lowpass_fir(6500, TAPS), "bajo": _lowpass_fir(180, TAPS), "medio": _lowpass_fir(900, TAPS)}

    def __init__(self, cfg):
        self.cfg = cfg
        self.hist = np.zeros((self.TAPS - 1, 2), dtype=np.float32)

    def process(self, st):              # st: (n, 2) int16
        cfg = self.cfg
        ch, tono, vol = cfg.get("sonido", "estereo"), cfg.get("tono", "digital"), cfg.get("volumen", 100)
        if ch == "estereo" and tono == "digital" and vol == 100:
            self.hist[:] = 0
            return st
        x = st.astype(np.float32)
        y = x
        if tono != "digital":
            ext = np.concatenate([self.hist, x])
            self.hist = ext[-(self.TAPS - 1):]
            d = (self.TAPS - 1) // 2
            dry = ext[d:d + len(x)]

            def f(key):
                h = self.FIRS[key]
                return np.stack([np.convolve(ext[:, c], h, mode="valid") for c in (0, 1)], 1)
            if tono == "calido":
                y = f("calido")
            elif tono == "graves":
                y = dry + 0.8 * f("bajo")
            elif tono == "claro":
                y = 0.85 * (dry + 0.6 * (f("medio") - f("bajo")))
        if ch == "mono":
            m = y.mean(1, keepdims=True)
            y = np.concatenate([m, m], 1)
        elif ch == "amplio":
            mid, side = (y[:, 0] + y[:, 1]) / 2, (y[:, 0] - y[:, 1]) / 2 * 1.8
            y = 0.75 * np.stack([mid + side, mid - side], 1)
        elif ch == "invertido":
            y = y[:, ::-1]
        y = y * (vol / 100.0)
        return np.clip(np.rint(y), -32768, 32767).astype(np.int16)


class PCAudio:
    """Reproduce el sonido en un aparato de la PC (bocinas, audífonos, HDMI...)."""

    def __init__(self, cfg):
        self.cfg = cfg
        self.lock = threading.Lock()
        self.buf = bytearray()
        self.stream = None
        self.dev = None
        self.error = None

    @staticmethod
    def devices():
        """Nombres de los aparatos de salida de sonido de la PC."""
        try:
            import sounddevice as sd
            api = sd.query_hostapis(sd.default.hostapi)
            names = []
            for i in api["devices"]:
                d = sd.query_devices(i)
                if d["max_output_channels"] >= 2 and d["name"] not in names:
                    names.append(d["name"])
            return names
        except Exception:
            return []

    def _callback(self, outdata, frames, t, status):
        n = frames * 4
        with self.lock:
            chunk = bytes(self.buf[:n])
            del self.buf[:n]
        outdata[:len(chunk)] = chunk
        if len(chunk) < n:
            outdata[len(chunk):] = b"\0" * (n - len(chunk))

    def _ensure(self):
        want = self.cfg.get("dispositivo", "defecto")
        if self.stream is not None and self.dev == want:
            return True
        self.close()
        try:
            import sounddevice as sd
            device = None
            if want != "defecto":
                api = sd.query_hostapis(sd.default.hostapi)
                for i in api["devices"]:
                    if sd.query_devices(i)["name"] == want:
                        device = i
            self.stream = sd.RawOutputStream(samplerate=44100, channels=2, dtype="int16", device=device,
                                             latency="low", callback=self._callback)
            self.stream.start()
            self.dev = want
            print(f"Sonido en la PC: {want if want != 'defecto' else 'aparato predeterminado de Windows'}")
            return True
        except Exception as e:
            if self.error != str(e):
                print(f"No se pudo abrir el sonido en la PC: {e}")
                self.error = str(e)
            self.stream = None
            return False

    def feed(self, data_be):
        if not self._ensure():
            return
        le = np.frombuffer(data_be, dtype=">i2").astype("<i2").tobytes()
        with self.lock:
            self.buf += le
            if len(self.buf) > 44100 * 4 // 5:            # más de 200 ms: quitar lo viejo
                del self.buf[:len(self.buf) - 44100 * 4 // 15]

    def close(self):
        if self.stream is not None:
            try:
                self.stream.stop()
                self.stream.close()
            except Exception:
                pass
        self.stream = None
        with self.lock:
            self.buf.clear()


def setup_audio_devices():
    """Pone en el menú de opciones los aparatos de sonido que tiene la PC."""
    names = PCAudio.devices()
    for i, o in enumerate(OPCIONES):
        if o[0] == "dispositivo":
            OPCIONES[i] = ("dispositivo", o[1], ["defecto"] + names,
                           ["Predeterminado de Windows"] + [n[:40] for n in names], False)


class BandEncoder:
    """Formato 2: franjas de 8 líneas; sólo se mandan las que cambiaron y cada
    una de la forma más corta (16 colores, 256 colores o 16 bits). En modo
    '60 fps', si una imagen no cabe en el presupuesto, las franjas de 16 bits
    con más colores pasan a 256 colores (con pérdida leve) hasta que quepa."""

    def __init__(self):
        self.prev = None
        self.count = 0
        self.lossy = 0

    def reset(self):
        self.prev = None

    def encode(self, img, budget=None):
        cur = to5551(img)
        h, w = cur.shape
        key = self.prev is None or self.prev.shape != cur.shape or self.count % 600 == 0
        self.count += 1
        nb = (h + BAND_H - 1) // BAND_H
        bands = []                            # [kind, data, rows]
        out = cur.copy()
        for b in range(nb):
            y = b * BAND_H
            blk = cur[y:y + BAND_H]
            if not key and np.array_equal(blk, self.prev[y:y + BAND_H]):
                bands.append([0, b"", blk.shape[0]])
                continue
            u, inv = np.unique(blk, return_inverse=True)
            inv = inv.reshape(blk.shape)
            if len(u) <= 16:
                idx = inv.astype(np.uint8)
                packed = (idx[:, 0::2] << 4) | idx[:, 1::2]
                bands.append([3, _pal_bytes(u, 16) + packed.tobytes(), blk.shape[0]])
            elif len(u) <= 256:
                bands.append([2, _pal_bytes(u, 256) + inv.astype(np.uint8).tobytes(), blk.shape[0]])
            else:
                bands.append([1, blk.astype(">u2").tobytes(), blk.shape[0]])
        if budget:
            total = sum(len(d) for _, d, _ in bands)
            raw = [b for b in range(nb) if bands[b][0] == 1]
            self.lossy = 0
            for b in raw:                     # de arriba abajo: igual de malas todas
                if total <= budget:
                    break
                y = b * BAND_H
                blk = cur[y:y + BAND_H]
                tl, idx = reduce_band(blk)
                data = tl.astype(">u2").tobytes() + _pad_idx(idx)
                total += len(data) - len(bands[b][1])
                bands[b] = [2, data, blk.shape[0]]
                out[y:y + BAND_H] = tl[idx]                        # lo que verá la consola
                self.lossy += 1
        desc = bytearray()
        body = bytearray()
        dlen = (nb * 4 + 7) & ~7
        for kind, data, rows in bands:
            off = dlen + len(body)
            desc += struct.pack(">I", (kind << 24) | ((off >> 3) if kind else 0))
            body += data
            body += b"\0" * (-len(body) % 8)
        desc += b"\0" * (dlen - len(desc))
        self.prev = out
        return 2, w, h, bytes(desc + body), KEYFRAME if key else None


class Streamer:
    """Manda a la consola la imagen más reciente (sin pisar casillas que aún
    no ha leído; las viejas se descartan) y el sonido, de forma continua."""

    def __init__(self, sc, state, cfg):
        self.sc, self.state, self.cfg = sc, state, cfg
        self.cv = threading.Condition()
        self.latest = None                   # ("raw", tupla) o ("img", PIL.Image)
        self.audio = bytearray()
        self.aud_wp = 0
        self.stop = False
        self.n = 0
        self.last_hdr = (0, W, H, 0)
        self.sent = self.bytes = self.dropped = 0
        self.sent_at = {}
        self.osd_text, self.osd_until = "", 0.0
        self.benc = BandEncoder()
        self.pc = PCAudio(cfg)               # sonido por la PC (si se elige)
        self.ready = None                    # imagen ya preparada, lista para enviar
        self.key_seq = None                  # número de la última imagen completa enviada
        self.th = threading.Thread(target=self._run, daemon=True)
        self.th.start()
        self.th2 = threading.Thread(target=self._encode_loop, daemon=True)
        self.th2.start()

    def submit_raw(self, raw):
        self._submit(("raw", raw))

    def osd(self, text, secs=2.0):
        """Mensaje corto encima del juego (por ejemplo 'Guardado')."""
        import unicodedata
        text = unicodedata.normalize("NFKD", text).encode("ascii", "ignore").decode()
        self.osd_text, self.osd_until = text, time.time() + secs

    def _draw_osd(self, img):
        if not self.osd_text or time.time() > self.osd_until:
            return img
        img = img.copy()
        d = ImageDraw.Draw(img)
        f = ImageFont.load_default()
        tw = int(d.textlength(self.osd_text, font=f))
        d.rectangle([6, 6, 18 + tw, 24], fill=(0, 0, 0))
        d.text((12, 9), self.osd_text, font=f, fill=(255, 255, 120))
        return img

    def submit_img(self, img):
        self._submit(("img", img))

    def _submit(self, item):
        with self.cv:
            if self.latest is not None:
                self.dropped += 1
            self.latest = item
            self.cv.notify_all()

    def add_audio(self, data):
        where = self.cfg.get("salida_audio", "consola")
        if where != "consola":
            self.pc.feed(data)
            if where == "pc":
                data = bytes(len(data))       # la consola recibe silencio (sin cortes)
        elif self.pc.stream is not None:
            self.pc.close()
        with self.cv:
            self.audio += data
            if len(self.audio) > 44100:      # más de 250 ms pendientes: descartar lo viejo
                del self.audio[:len(self.audio) - 17640]
            self.cv.notify()

    def clear_audio(self):
        with self.cv:
            self.audio.clear()

    def _flush_audio(self):
        with self.cv:
            data = bytes(self.audio[:len(self.audio) & ~3])
            del self.audio[:len(data)]
        if not data:
            return False
        off = self.aud_wp % AUD_RING
        first = min(len(data), AUD_RING - off)
        ok = self.sc.send(b"M", AUD_RING_ADDR + off, first, data[:first])
        if first < len(data):
            ok = self.sc.send(b"M", AUD_RING_ADDR, len(data) - first, data[first:]) and ok
        if not ok:              # no llegó: no avanzar, para que la consola no lea basura
            self.sc.drop_responses()
            return True
        self.aud_wp = (self.aud_wp + len(data)) & 0xFFFFFFFF
        self.sc.send(b"M", HDR + 24, 4, struct.pack(">I", self.aud_wp))
        self.sc.drop_responses()
        return True

    def _encode_loop(self):
        """Prepara la siguiente imagen mientras la anterior viaja a la consola."""
        while True:
            with self.cv:
                while (self.latest is None or self.ready is not None) and not self.stop:
                    self.cv.wait(0.01)
                if self.stop:
                    return
                item, self.latest = self.latest, None
            t_prep = time.perf_counter()
            try:
                if item[0] == "raw":
                    img, bits = process(item[1], self.cfg)
                    img = self._draw_osd(img)
                else:
                    img, bits = item[1], 16
                bands = self.cfg.get("envio", "rapido") != "clasico"
                if bands:
                    # la consola pide una imagen completa: mandarla, salvo que ya
                    # vaya una de camino que la consola todavía no ha visto
                    if self.state.get("need_key") and (self.key_seq is None or self.state["shown"] >= self.key_seq):
                        self.benc.reset()
                        self.key_seq = float("inf")       # hasta que salga
                    budget = BUDGET_60 if self.cfg.get("envio", "rapido") == "rapido" else None
                    fmt, w, h, payload, key = self.benc.encode(img, budget)
                    res = (fmt, w, h, payload, key is not None, True)
                else:
                    self.benc.reset()
                    fmt, w, h, payload = encode(img, bits)
                    res = (fmt, w, h, payload, False, False)
            except Exception as e:
                self.bad = getattr(self, "bad", 0) + 1
                if self.bad in (1, 10) or self.bad % 600 == 0:
                    print(f"(imagen descartada x{self.bad}: {e})")
                continue
            self.bad = 0
            self.prep_t = getattr(self, "prep_t", 0.0) + time.perf_counter() - t_prep
            self.prep_n = getattr(self, "prep_n", 0) + 1
            with self.cv:
                self.ready = res
                self.cv.notify_all()

    def _run(self):
        warned = 0.0
        while True:
            with self.cv:
                while self.ready is None and len(self.audio) < 2940 and not self.stop:
                    self.cv.wait(0.01)
                if self.stop:
                    return
            if len(self.audio) >= 4:
                self._flush_audio()
            if self.ready is None:
                continue
            bands = self.ready[5]
            ahead = 1 if bands else self.cfg["colchon"]     # por bandas: nunca saltarse una
            t0 = time.time()
            while self.n - self.state["shown"] > ahead and not self.stop:
                if len(self.audio) >= 2940:
                    self._flush_audio()      # el sonido no espera a la imagen
                if time.time() - t0 > 3 and time.time() - warned > 3:
                    print("La consola no responde: ¿está abierta puente.z64?")
                    warned = time.time()
                time.sleep(0.0005)
            with self.cv:
                res, self.ready = self.ready, None
                self.cv.notify_all()
            if res is None:
                continue
            fmt, w, h, payload, is_key, bands = res
            n = self.n
            if is_key:
                self.key_seq = n
            base = (KEYFRAME if is_key else (n - 1) & 0xFFFFFFFF) if bands else 0
            t_send = time.perf_counter()
            self.sc.send(b"M", SLOT0 + (n % NSLOTS) * SLOT_SIZE, len(payload), payload)
            self.sc.send(b"M", HDR, 32, struct.pack(">IIIIIIII", MAGIC, n, w, h, fmt,
                                                     int(self.cfg["filtro"]), self.aud_wp, base))
            self.sc.drop_responses()
            self.send_t = getattr(self, "send_t", 0.0) + time.perf_counter() - t_send
            self.sent_at[n] = time.perf_counter()
            self.sent_at.pop(n - 64, None)
            self.sent += 1
            self.bytes += len(payload)
            self.n += 1

    def take_stats(self):
        s = (self.sent, self.bytes, self.dropped)
        self.sent = self.bytes = self.dropped = 0
        return s

    def close(self):
        with self.cv:
            self.stop = True
            self.cv.notify_all()
        self.pc.close()


# ---------------------------------------------------------------------------
# Mando (bits de joypad_buttons_t.raw)
# ---------------------------------------------------------------------------
B_A, B_B, B_Z, B_START, B_UP, B_DOWN, B_LEFT, B_RIGHT = 15, 14, 13, 12, 11, 10, 9, 8
B_L, B_R = 5, 4


def pad_bits(state):
    raw = state.get("buttons", 0)
    sx, sy = state.get("sx", 0), state.get("sy", 0)
    if sy > 40: raw |= 1 << B_UP
    if sy < -40: raw |= 1 << B_DOWN
    if sx < -40: raw |= 1 << B_LEFT
    if sx > 40: raw |= 1 << B_RIGHT
    return raw


def hotkey_menu(state):
    raw = state.get("buttons", 0)
    return all((raw >> b) & 1 for b in (B_L, B_R, B_START))


B_CUP, B_CDOWN, B_CLEFT, B_CRIGHT = 3, 2, 1, 0
HOTKEY_SAVE = (B_L, B_R, B_CLEFT)        # L + R + C-izquierda: guardado rápido
HOTKEY_LOAD = (B_L, B_R, B_CRIGHT)       # L + R + C-derecha: cargar el guardado rápido


def held(raw, keys):
    return all((raw >> b) & 1 for b in keys)


class PadReader:
    """Pulsaciones nuevas, con repetición al mantener arriba/abajo/izq/der."""

    def __init__(self, state):
        self.state = state
        self.prev = pad_bits(state)
        self.hold = {}

    def poll(self):
        cur = pad_bits(self.state)
        now = time.time()
        pressed = cur & ~self.prev
        for b in (B_UP, B_DOWN, B_LEFT, B_RIGHT):
            if (cur >> b) & 1:
                if (pressed >> b) & 1:
                    self.hold[b] = now + 0.35
                elif now >= self.hold.get(b, now + 1):
                    pressed |= 1 << b
                    self.hold[b] = now + 0.08
        self.prev = cur
        return pressed

    def wait_release(self):
        t0 = time.time()
        while pad_bits(self.state) & ((1 << B_A) | (1 << B_B) | (1 << B_START)) and time.time() - t0 < 3:
            time.sleep(0.01)
        self.prev = pad_bits(self.state)


# ---------------------------------------------------------------------------
# Menú (lo dibuja el PC; la consola lo muestra como una imagen más)
# ---------------------------------------------------------------------------
EXTS = (".cue", ".chd", ".pbp", ".iso", ".m3u", ".img", ".ccd", ".mds", ".bin")


SKIP_DIRS = {"guardados", "sistema", "nucleos", "_internal", "mesa", "__pycache__", "dist", "build"}


def _games_in(folder):
    """Juegos de UNA carpeta (sin subcarpetas)."""
    try:
        names = sorted(os.listdir(folder), key=str.lower)
    except OSError:
        return []
    files = [n for n in names if os.path.isfile(os.path.join(folder, n))]
    referenced = set()
    for n in files:   # los .bin de un .cue no se listan aparte
        if n.lower().endswith(".cue"):
            try:
                with open(os.path.join(folder, n), "r", errors="ignore") as f:
                    for line in f:
                        line = line.strip()
                        if line.upper().startswith("FILE"):
                            q = line.split('"')
                            ref = q[1] if len(q) >= 3 else line.split()[1]
                            referenced.add(os.path.basename(ref).lower())
            except (OSError, IndexError):
                pass
    out = []
    for n in files:
        low = n.lower()
        if not low.endswith(EXTS) or low in referenced:
            continue
        try:
            if low.endswith(".bin") and os.path.getsize(os.path.join(folder, n)) < 2 * 1024 * 1024:
                continue      # BIOS y otros .bin pequeños no son juegos
        except OSError:
            continue
        out.append(n)
    return out


def list_games(folder, depth=2):
    """Juegos de la carpeta y de sus subcarpetas (hasta 2 niveles), como rutas
    relativas: así vale tanto 'juego.cue' como 'Crash Bandicoot/juego.cue'."""
    out = list(_games_in(folder))
    if depth > 0:
        try:
            subs = sorted((d for d in os.listdir(folder)
                           if os.path.isdir(os.path.join(folder, d))
                           and d.lower() not in SKIP_DIRS and not d.startswith(".")), key=str.lower)
        except OSError:
            subs = []
        for d in subs:
            out += [os.path.join(d, g) for g in list_games(os.path.join(folder, d), depth - 1)]
    return out


def find_games_folder(explicit=None):
    """La carpeta de juegos: la indicada; si no, donde está el puente (puente_pc.exe);
    si ahí no hay juegos, la carpeta desde la que se abrió."""
    if explicit:
        return os.path.abspath(explicit)
    for cand in (base_dir(), os.getcwd()):
        if list_games(cand):
            return os.path.abspath(cand)
    return os.path.abspath(base_dir())


def _font(size):
    try:
        return ImageFont.load_default(size=size)
    except TypeError:
        return ImageFont.load_default()


MW, MH = 640, 240     # el menú se dibuja a la resolución de la pantalla de la consola


class Menu:
    VISIBLE = 11

    def __init__(self, folder, cfg, bios):
        self.folder, self.cfg, self.bios = folder, cfg, bios
        self.font = _font(14)
        self.big = _font(18)
        self.small = _font(12)
        self.sel = self.top = 0
        self.opt_sel = 0
        self.error, self.error_until = "", 0.0

    def _frame(self, title):
        img = Image.new("RGB", (MW, MH), (12, 16, 48))
        d = ImageDraw.Draw(img)
        d.rectangle([0, 11, MW, 34], fill=(30, 40, 110))
        d.text((10, 13), title, font=self.big, fill=(255, 255, 255))
        return img, d

    def render_list(self, games):
        img, d = self._frame("PSX64 - Elige un juego")
        if not games:
            d.text((14, 50), "No hay juegos en esta carpeta:", font=self.font, fill=(255, 220, 120))
            d.text((14, 70), self.folder[-80:], font=self.small, fill=(200, 200, 200))
            d.text((14, 95), "Pon los .cue/.bin, .chd o .pbp junto a puente_pc.exe (o en subcarpetas).",
                   font=self.font, fill=(200, 200, 200))
        y0 = 40
        for i in range(self.top, min(len(games), self.top + self.VISIBLE)):
            y = y0 + (i - self.top) * 15
            name = os.path.splitext(os.path.basename(games[i]))[0]
            saved = os.path.exists(state_path_for(games[i]))
            label = ("> " if saved else "  ") + (name if len(name) <= 70 else name[:69] + "...")
            if i == self.sel:
                d.rectangle([6, y - 1, MW - 7, y + 14], fill=(240, 200, 40))
                d.text((10, y), label, font=self.font, fill=(0, 0, 0))
            else:
                d.text((10, y), label, font=self.font, fill=(230, 230, 230))
        if len(games) > self.VISIBLE:
            d.text((MW - 70, 15), f"{self.sel + 1}/{len(games)}", font=self.font, fill=(180, 180, 255))
        bios = f"BIOS: {os.path.basename(self.bios)}" if self.bios else "BIOS: no encontrada"
        d.rectangle([0, MH - 32, MW, MH], fill=(20, 24, 70))
        d.text((8, MH - 31), "A: jugar (continua la partida)   B: desde el inicio   START: opciones   L/R: página",
               font=self.small, fill=(255, 255, 255))
        if self.error and time.time() < self.error_until:
            d.rectangle([0, MH - 62, MW, MH - 34], fill=(120, 20, 20))
            d.text((8, MH - 60), self.error[:95], font=self.small, fill=(255, 255, 255))
            d.text((8, MH - 47), "Detalle en puente_error.txt (junto a puente_pc.exe)", font=self.small,
                   fill=(255, 200, 200))
        d.text((8, MH - 16), f"{bios}  >: partida guardada  Juego: L+R+START menu, L+R+C< guardar, L+R+C> cargar",
               font=self.small, fill=(170, 170, 220))
        return img

    OPT_VISIBLE = 10

    def render_options(self):
        img, d = self._frame("Opciones de imagen")
        y0 = 40
        top = min(max(0, self.opt_sel - self.OPT_VISIBLE + 1), len(OPCIONES) - self.OPT_VISIBLE)
        top = max(0, min(top, self.opt_sel))
        if len(OPCIONES) > self.OPT_VISIBLE:
            d.text((MW - 70, 15), f"{self.opt_sel + 1}/{len(OPCIONES)}", font=self.font, fill=(180, 180, 255))
        for i, (key, title, vals, texts, restart) in enumerate(OPCIONES):
            if not (top <= i < top + self.OPT_VISIBLE):
                continue
            y = y0 + (i - top) * 16
            v = self.cfg.get(key)
            txt = texts[vals.index(v)] if v in vals else str(v)
            if i == self.opt_sel:
                d.rectangle([6, y - 1, MW - 7, y + 14], fill=(240, 200, 40))
                col = (0, 0, 0)
            else:
                col = (230, 230, 230)
            d.text((12, y), title + ("*" if restart else ""), font=self.font, fill=col)
            d.text((330, y), f"<  {txt}  >", font=self.font, fill=col)
        d.rectangle([0, MH - 32, MW, MH], fill=(20, 24, 70))
        d.text((8, MH - 31), "Arriba/Abajo: elegir   Izq/Der: cambiar   B o START: volver",
               font=self.small, fill=(255, 255, 255))
        d.text((8, MH - 16), "* se aplica al arrancar el juego.  SwanStation y Beetle necesitan la BIOS.",
               font=self.small, fill=(170, 170, 220))
        return img

    def run(self, streamer, state, quit_ev):
        """Devuelve (ruta, continuar) o None si hay que salir."""
        games = list_games(self.folder)
        pad = PadReader(state)
        pad.wait_release()
        streamer.clear_audio()
        in_opts = False
        last_send = 0.0
        dirty = True
        while not quit_ev.is_set():
            p = pad.poll()
            if in_opts:
                n = len(OPCIONES)
                if (p >> B_UP) & 1: self.opt_sel = (self.opt_sel - 1) % n; dirty = True
                if (p >> B_DOWN) & 1: self.opt_sel = (self.opt_sel + 1) % n; dirty = True
                step = (1 if (p >> B_RIGHT) & 1 or (p >> B_A) & 1 else 0) - (1 if (p >> B_LEFT) & 1 else 0)
                if step:
                    key, _, vals, _, _ = OPCIONES[self.opt_sel]
                    cur = self.cfg.get(key)
                    i = vals.index(cur) if cur in vals else 0
                    self.cfg[key] = vals[(i + step) % len(vals)]
                    save_config(self.cfg)
                    dirty = True
                if (p >> B_B) & 1 or (p >> B_START) & 1:
                    in_opts = False
                    dirty = True
            else:
                if games:
                    old = self.sel
                    if (p >> B_UP) & 1: self.sel = (self.sel - 1) % len(games)
                    if (p >> B_DOWN) & 1: self.sel = (self.sel + 1) % len(games)
                    if (p >> B_L) & 1 or (p >> B_LEFT) & 1: self.sel = max(0, self.sel - self.VISIBLE)
                    if (p >> B_R) & 1 or (p >> B_RIGHT) & 1: self.sel = min(len(games) - 1, self.sel + self.VISIBLE)
                    if self.sel < self.top: self.top = self.sel
                    if self.sel >= self.top + self.VISIBLE: self.top = self.sel - self.VISIBLE + 1
                    if self.sel != old: dirty = True
                    if (p >> B_A) & 1:
                        return os.path.join(self.folder, games[self.sel]), True
                    if (p >> B_B) & 1:
                        return os.path.join(self.folder, games[self.sel]), False
                if (p >> B_START) & 1:
                    in_opts = True
                    dirty = True
            now = time.time()
            if dirty or now - last_send > 0.5:   # reenviar para que la consola no se quede esperando
                streamer.submit_img(self.render_options() if in_opts else self.render_list(games))
                last_send = now
                dirty = False
            time.sleep(1 / 60)
        return None


# ---------------------------------------------------------------------------
# Partida
# ---------------------------------------------------------------------------
def log_error(text):
    """Guarda el detalle de un fallo en puente_error.txt (junto al programa)."""
    try:
        with open(os.path.join(base_dir(), "puente_error.txt"), "a", encoding="utf-8") as f:
            f.write(time.strftime("[%Y-%m-%d %H:%M:%S] ") + text.rstrip() + "\n\n")
    except OSError:
        pass


def open_game(core, nucleo, path, state, cfg, sysdir, streamer, bios):
    """Arranca el juego; si el núcleo elegido falla, prueba planes B automáticamente:
    SwanStation sin tarjeta gráfica y, si tampoco, Beetle PSX."""
    import traceback
    tries = [(core, cfg, None)]
    if nucleo == "swan":
        tries.append((core, dict(cfg, _software=True), "SwanStation sin OpenGL"))
        tries.append((None, cfg, "Beetle PSX"))
    last = None
    for c, cf, label in tries:
        if c is None:
            c = ensure_core(NUCLEOS["beetle"][0])
        try:
            j = Juego(c, path, state, cf, sysdir, streamer.add_audio)
            if label:
                msg = f"Falló el núcleo elegido; uso {label}"
                print(msg + " (detalle en puente_error.txt)")
                streamer.osd(msg, 6)
            return j
        except Exception as e:
            last = e
            detail = traceback.format_exc()
            print(f"No arrancó ({os.path.basename(c)}): {e}")
            log_error(f"{os.path.basename(c)} con {os.path.basename(path)}:\n{detail}")
    raise last


def play(path, resume, cfg, streamer, state, quit_ev, done_ev, bios, args):
    nucleo = cfg["nucleo"]
    if nucleo in ("beetle", "swan") and not bios:
        print("Este emulador necesita una BIOS de PS1 y no encontré ninguna: uso PCSX ReARMed.")
        nucleo = "pcsx"
    core = args.nucleo or ensure_core(NUCLEOS.get(nucleo, NUCLEOS["beetle"])[0])
    sysdir = prepare_system_dir(bios)
    juego = open_game(core, nucleo, path, state, cfg, sysdir, streamer, bios)
    if resume and os.path.exists(juego.state_path):
        juego.run_frame()
        print("Partida guardada cargada." if juego.load_state() else "No se pudo cargar la partida guardada.")
    print("Jugando. En el mando: L+R+START = menú, L+R+C-izq = guardar, L+R+C-der = cargar. "
          "Ctrl+C aquí para salir.\n")
    combo_prev = 0
    period = 1.0 / juego.fps
    next_t = time.perf_counter()
    emu = 0
    t_stat = time.time()
    t_autosave = time.time()
    try:
        while True:
            if hotkey_menu(state):
                juego.save_state()
                print("Partida guardada. Volviendo al menú...")
                return True
            if quit_ev.is_set():
                juego.save_state()
                print("Partida guardada.")
                return False
            raw = state.get("buttons", 0)
            combo = 1 if held(raw, HOTKEY_SAVE) else 2 if held(raw, HOTKEY_LOAD) else 0
            if combo:                         # el juego no ve los botones del atajo
                juego.mask = (1 << B_L) | (1 << B_R) | (1 << B_CLEFT) | (1 << B_CRIGHT)
            elif not raw & juego.mask:
                juego.mask = 0                # hasta que se suelten todos
            if combo and combo != combo_prev:
                if combo == 1:
                    ok = juego.save_state(juego.quick_path)
                    msg = "Guardado rapido hecho" if ok else "No se pudo guardar"
                else:
                    ok = os.path.exists(juego.quick_path) and juego.load_state(juego.quick_path)
                    msg = "Guardado rapido cargado" if ok else "No hay guardado rapido"
                    streamer.clear_audio()
                print(msg)
                streamer.osd(msg)
            combo_prev = combo
            now = time.perf_counter()
            if now < next_t:
                time.sleep(max(0.0, next_t - now - 0.001))
                while time.perf_counter() < next_t:
                    pass
            next_t = max(next_t + period, time.perf_counter() - period)
            juego.run_frame()
            emu += 1
            if juego.new_frame:
                juego.new_frame = False
                streamer.submit_raw(juego.raw)
            t = time.time()
            if t - t_autosave >= 60:
                juego.save_state()
                t_autosave = t
            if t - t_stat >= 1.0:
                dt = t - t_stat
                sent, nbytes, dropped = streamer.take_stats()
                lat = (state["lat_sum"] / state["lat_n"] * 1000) if state["lat_n"] else 0
                state["lat_sum"], state["lat_n"] = 0.0, 0
                pn = max(1, getattr(streamer, "prep_n", 0))
                prep = getattr(streamer, "prep_t", 0.0) / pn * 1000
                usb = getattr(streamer, "send_t", 0.0) / pn * 1000
                streamer.prep_t = streamer.send_t = 0.0
                streamer.prep_n = 0
                print(f"juego {emu / dt:5.1f}/s | enviadas {sent / dt:5.1f}/s | consola {state['fps']:3d}/s | "
                      f"USB {nbytes / dt / 1e6:4.1f} MB/s | preparar {prep:4.1f} ms | enviar {usb:4.1f} ms | "
                      f"saltadas {dropped:3d} | retraso {lat:5.1f} ms | mando: {describe_buttons(state['buttons'])}")
                emu = 0
                t_stat = t
    except KeyboardInterrupt:
        juego.save_state()
        print("Partida guardada.")
        raise
    finally:
        juego.close()
        done_ev.set()


def test_animation(streamer, state):
    """Animación de prueba (sin juego): degradado y barra que se mueve."""
    yy, xx = np.mgrid[0:240, 0:320]
    base = np.dstack((xx * 255 // 320, yy * 255 // 240, np.full_like(xx, 128))).astype(np.uint8)
    f = 0
    t_stat = time.time()
    while True:
        a = base.copy()
        bx = (f * 5) % (320 - 16)
        a[:, bx:bx + 16] = 255
        streamer.submit_img(Image.fromarray(a, "RGB"))
        f += 1
        time.sleep(1 / 60)
        t = time.time()
        if t - t_stat >= 1.0:
            sent, nbytes, dropped = streamer.take_stats()
            print(f"enviadas {sent / (t - t_stat):5.1f}/s | consola {state['fps']:3d}/s | "
                  f"USB {nbytes / (t - t_stat) / 1e6:4.1f} MB/s | mando: {describe_buttons(state['buttons'])}")
            t_stat = t


def install_close_handler(quit_ev, done_ev):
    """Al cerrar la ventana (o apagar/cerrar sesión) se guarda la partida antes de salir."""
    if os.name != "nt":
        return None
    HANDLER = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_uint)

    def handler(evt):
        if evt in (2, 5, 6):                 # CLOSE, LOGOFF, SHUTDOWN
            quit_ev.set()
            done_ev.wait(4.0)
        return False
    h = HANDLER(handler)
    ctypes.windll.kernel32.SetConsoleCtrlHandler(h, True)
    return h


# ---------------------------------------------------------------------------
def probar_nucleo(core, game, sysdir=None, frames=300):
    """Arranca un núcleo sin consola e informa (para diagnosticar)."""
    P = sys.modules[__name__]
    sysdir = sysdir or os.path.dirname(os.path.abspath(game))
    cfg = dict(P.CONFIG_DEFECTO)
    cfg.update(load_config())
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



def main():
    ap = argparse.ArgumentParser(description="Puente PSX64: juegos de PS1 en la consola")
    ap.add_argument("juego", nargs="?", help="juego de PS1 o carpeta de juegos (por defecto, la carpeta actual)")
    ap.add_argument("--prueba", action="store_true", help="animación de prueba en vez de juegos")
    ap.add_argument("--nucleo", help="ruta a otro núcleo libretro (.dll)")
    ap.add_argument("--puerto", help="puerto serie del SummerCart64 (p. ej. COM5)")
    ap.add_argument("--listar", action="store_true", help="mostrar puertos serie")
    ap.add_argument("--diag", action="store_true", help="mostrar el detalle de la conexión con el SC64")
    ap.add_argument("--probar", nargs=2, metavar=("NUCLEO", "JUEGO"),
                    help="arrancar un núcleo sin consola y decir qué pasa (diagnóstico)")
    ap.add_argument("--servicio", action="store_true",
                    help="en segundo plano, sin ventana: se conecta solo cuando la consola abre el puente")
    ap.add_argument("--instalar-servicio", action="store_true",
                    help="arrancar el puente solo (escondido) al entrar a Windows")
    ap.add_argument("--quitar-servicio", action="store_true", help="quitar el arranque automático")
    ap.add_argument("--parar", action="store_true", help="parar el puente que está en segundo plano")
    ap.add_argument("--ventana", action="store_true",
                    help="usar el puente en esta ventana (con estadísticas) en vez de en segundo plano")
    ap.add_argument("--listar-sonido", action="store_true", help="ver los aparatos de sonido de la PC")
    args = ap.parse_args()
    if args.listar_sonido:
        try:
            import sounddevice as sd
            print("PortAudio", sd.get_portaudio_version()[1])
        except Exception as e:
            print("sounddevice no disponible:", e)
        print("Aparatos:", PCAudio.devices() or "(ninguno)")
        return
    if args.probar:
        core = args.probar[0]
        if core in NUCLEOS:
            core = ensure_core(NUCLEOS[core][0])
        bios = find_bios([os.path.dirname(os.path.abspath(args.probar[1])), base_dir(), os.getcwd()])
        try:
            probar_nucleo(core, args.probar[1], prepare_system_dir(bios) if bios else None)
        except Exception:
            import traceback
            traceback.print_exc()
            sys.exit(1)
        return

    if args.listar:
        for p in serial.tools.list_ports.comports():
            print(f"{p.device}: {p.description}  VID={p.vid} PID={p.pid} SN={p.serial_number}")
        return

    if args.instalar_servicio:
        install_service()
        return
    if args.quitar_servicio:
        uninstall_service()
        return
    if args.parar:
        print("Parando el puente en segundo plano..." if stop_service() else "No estaba funcionando.")
        return

    if args.servicio or sys.stdout is None:          # puente_segundo_plano.exe (sin ventana)
        start_service_mode()
    elif (os.name == "nt" and getattr(sys, "frozen", False) and not args.ventana and not args.juego
          and not args.prueba and not args.nucleo and not args.puerto):
        # Doble clic en puente_pc.exe: dejarlo funcionando solo para siempre.
        auto_setup()
        return
    restart_bg = False
    if args.ventana and is_running():                # dejar sitio a la ventana; luego se vuelve a poner
        print("Pausando el puente en segundo plano mientras usas esta ventana...")
        stop_service()
        for _ in range(50):
            if not is_running():
                break
            time.sleep(0.1)
        restart_bg = True
    try:
        _main_loop(args)
    finally:
        if restart_bg:
            launch_background()
            print("Puente en segundo plano otra vez en marcha.")


def _main_loop(args):
    if not single_instance():
        print("El puente ya está funcionando (en segundo plano o en otra ventana).")
        print("Para pararlo: puente_pc --parar")
        return

    cfg = load_config()
    global_quit, done_ev = threading.Event(), threading.Event()
    done_ev.set()
    keep_handler = install_close_handler(global_quit, done_ev)   # noqa: F841 (debe seguir vivo)
    stop_listener(global_quit)
    import signal
    signal.signal(signal.SIGINT, lambda *a: global_quit.set())    # Ctrl+C: guardar y salir
    if not args.servicio:
        print("Esperando a la consola: enciéndela con 'PSX64 Puente PC' y se conectará sola.")
        print("(Ctrl+C para salir)\n")
    try:
        while not global_quit.is_set():
            sc, dev = wait_for_console(global_quit, args)
            if not sc:
                break
            lost = run_session(sc, dev, args, cfg, global_quit, done_ev)
            if args.prueba or not lost:
                break
            print("\nLa consola dejó el puente (apagada o en otro juego). Partida guardada.")
            print("Esperando a que vuelva...\n")
    except KeyboardInterrupt:
        pass
    finally:
        done_ev.set()


# ---------------------------------------------------------------------------
# Conexión automática ("como un driver")
# ---------------------------------------------------------------------------
LINK_TIMEOUT = 2.5          # segundos sin noticias de la consola = ya no está en el puente
_keep_handles = []


def is_running():
    if os.name != "nt":
        return False
    k = ctypes.windll.kernel32
    k.OpenMutexW.restype = ctypes.c_void_p
    h = k.OpenMutexW(0x00100000, False, "Local\\PSX64Puente")     # SYNCHRONIZE
    if h:
        k.CloseHandle(ctypes.c_void_p(h))
        return True
    return False


def autostart_installed():
    if os.name != "nt":
        return False
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY) as key:
            winreg.QueryValueEx(key, RUN_NAME)
        return True
    except OSError:
        return False


def launch_background():
    import subprocess
    # Muy importante: el programa empaquetado se descomprime en una carpeta temporal
    # que se borra al cerrarse. Si el de fondo hereda estas variables, usaría la
    # carpeta de ESTE proceso y, al cerrarse éste, se quedaría sin sus archivos
    # (el fallo "base_library.zip: No such file" de puente_registro.txt).
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("_MEI", "_PYI", "_PYIBoot")) and k not in ("TCL_LIBRARY", "TK_LIBRARY")}
    env["PYINSTALLER_RESET_ENVIRONMENT"] = "1"
    subprocess.Popen(service_command(), creationflags=0x00000008 | 0x00000200,   # sin ventana
                     close_fds=True, cwd=base_dir(), env=env)


def auto_setup():
    """Lo que pasa al abrir puente_pc.exe con doble clic."""
    print("PSX64 - Puente con el PC\n")
    folder = find_games_folder()
    n = len(list_games(folder))
    if not autostart_installed():
        install_service(quiet=True)
        print("Instalado: desde ahora el puente se abre solo, escondido, al encender Windows.")
    if not is_running():
        launch_background()
        time.sleep(1.5)
    print("El puente ya está funcionando en segundo plano.\n")
    print(f"  Juegos: {folder}  ({n} juegos)")
    print("  En la consola abre 'PSX64 Puente PC': se conecta sola, no hace falta abrir nada más.\n")
    print("Ya puedes cerrar esta ventana.")
    print("(Para verlo con estadísticas: puente_pc.exe --ventana · Para quitarlo: puente_automatico_quitar.bat)")


def single_instance():
    """Sólo un puente a la vez (si no, se pelearían por el USB)."""
    if os.name != "nt":
        return True
    k = ctypes.windll.kernel32
    h = k.CreateMutexW(None, False, "Local\\PSX64Puente")
    if k.GetLastError() == 183:                       # ERROR_ALREADY_EXISTS
        return False
    _keep_handles.append(h)
    return True


STOP_EVENT = "Local\\PSX64PuenteParar"


def stop_listener(global_quit):
    """Permite parar el puente en segundo plano desde fuera (puente_pc --parar)."""
    if os.name != "nt":
        return
    k = ctypes.windll.kernel32
    k.CreateEventW.restype = ctypes.c_void_p
    h = k.CreateEventW(None, True, False, STOP_EVENT)
    if not h:
        return
    _keep_handles.append(h)

    def wait():
        k.WaitForSingleObject(ctypes.c_void_p(h), 0xFFFFFFFF)
        global_quit.set()
    threading.Thread(target=wait, daemon=True).start()


def stop_service():
    if os.name != "nt":
        return False
    k = ctypes.windll.kernel32
    k.OpenEventW.restype = ctypes.c_void_p
    h = k.OpenEventW(0x0002, False, STOP_EVENT)       # EVENT_MODIFY_STATE
    if not h:
        return False
    k.SetEvent(ctypes.c_void_p(h))
    k.CloseHandle(ctypes.c_void_p(h))
    return True


RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
RUN_NAME = "PSX64 Puente"


def service_command():
    if getattr(sys, "frozen", False):
        bg = os.path.join(os.path.dirname(sys.executable), "puente_segundo_plano.exe")
        if os.path.exists(bg):                       # versión sin ventana: nada aparece al arrancar
            return [bg, "--servicio"]
        return [sys.executable, "--servicio"]
    return [sys.executable, os.path.abspath(__file__), "--servicio"]


def install_service(quiet=False):
    if os.name != "nt":
        print("Esto sólo funciona en Windows.")
        return
    import subprocess
    import winreg
    cmd = subprocess.list2cmdline(service_command())
    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE) as key:
        winreg.SetValueEx(key, RUN_NAME, 0, winreg.REG_SZ, cmd)
    if quiet:
        return
    print("Listo: el puente arrancará solo, escondido, cada vez que entres a Windows.")
    print(f"Juegos: {find_games_folder()}")
    stop_service()
    time.sleep(1.0)
    launch_background()
    print("Y ya está funcionando: enciende la consola con 'PSX64 Puente PC'.")


def uninstall_service():
    if os.name != "nt":
        print("Esto sólo funciona en Windows.")
        return
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE) as key:
            winreg.DeleteValue(key, RUN_NAME)
        print("Quitado el arranque automático.")
    except OSError:
        print("No estaba puesto el arranque automático.")
    if stop_service():
        print("Puente en segundo plano parado (partida guardada).")


def start_service_mode():
    """Modo 'driver': sin ventana; lo que se imprime va a puente_registro.txt."""
    global SERVICE_MODE
    SERVICE_MODE = True
    if os.name == "nt":
        try:
            hwnd = ctypes.windll.kernel32.GetConsoleWindow()
            if hwnd:
                ctypes.windll.user32.ShowWindow(hwnd, 0)       # esconder la ventana
        except Exception:
            pass
    path = os.path.join(base_dir(), "puente_registro.txt")
    try:
        if os.path.exists(path) and os.path.getsize(path) > 1 << 20:
            os.replace(path, path + ".viejo")
        f = open(path, "a", encoding="utf-8", buffering=1)
        sys.stdout = sys.stderr = sys.__stdout__ = sys.__stderr__ = f
    except OSError:
        pass
    print(time.strftime("\n=== Puente en segundo plano: %Y-%m-%d %H:%M:%S ==="))

    def selftest():                  # comprobar que se puede preparar una imagen
        time.sleep(8)
        try:
            img = Image.new("RGB", (640, 480), (10, 120, 200))
            out, bits = process((img.tobytes("raw", "RGBX"), 640, 480, 640 * 4, "gl"), dict(CONFIG_DEFECTO))
            encode(out, bits)
            print("Autocomprobación de imagen: OK")
        except Exception as e:
            print(f"Autocomprobación de imagen FALLÓ: {e}")
    threading.Thread(target=selftest, daemon=True).start()


SERVICE_MODE = False


def wait_for_console(global_quit, args):
    """Espera (sin escribir nada en el cartucho) a que la consola esté en la ROM
    del puente: ésta manda su estado por USB varias veces por segundo."""
    said = None

    def say(msg):
        nonlocal said
        if msg != said:
            print(msg)
            said = msg
    sc = None
    while not global_quit.is_set():
        if sc is None or not sc.reader.is_alive():
            if sc is not None:
                sc.close()
            if args.puerto:
                sc, _ = probe(args.puerto, args.diag)
                dev = args.puerto
            else:
                sc, dev = find_port(args.diag, quiet=True)
            if not sc:
                say("Esperando al SummerCart64 (cable USB y driver; ver sc64_drivers.bat)...")
                global_quit.wait(2.0)
                continue
            say(f"SummerCart64 en {dev}. Esperando a que la consola abra 'PSX64 Puente PC'...")
        got = threading.Event()
        sc.on_data = lambda dt, p: got.set() if dt == 0x02 and len(p) >= 16 else None
        if got.wait(1.0):
            print("Consola conectada.")
            return sc, dev
    if sc:
        sc.close()
    return None, None


def run_session(sc, dev, args, cfg, global_quit, done_ev):
    """Una sesión con la consola. Devuelve True si terminó porque la consola se fue."""
    ok, ver = sc.call(b"V")
    if ok and len(ver) >= 8:
        major, minor, rev = struct.unpack(">HHI", ver[:8])
        print(f"SummerCart64 en {dev}, firmware {major}.{minor}.{rev}")
    state = {"shown": -1, "buttons": 0, "sx": 0, "sy": 0, "fps": 0, "msgs": 0, "lat_sum": 0.0, "lat_n": 0}
    last = {"t": time.time()}
    sc.write_ok = True
    streamer = Streamer(sc, state, cfg)

    def on_data(dtype, payload):
        if dtype == 0x02 and len(payload) >= 16:
            last["t"] = time.time()
            shown, buttons, stick, fps = struct.unpack(">IIII", payload[:16])
            shown = -1 if shown == 0xFFFFFFFF else shown
            if shown > state["shown"] and shown in streamer.sent_at:
                state["lat_sum"] += time.perf_counter() - streamer.sent_at[shown]
                state["lat_n"] += 1
            state["shown"] = shown
            state["buttons"] = buttons
            sx, sy = (stick >> 8) & 0xFF, stick & 0xFF
            state["sx"] = sx - 256 if sx & 0x80 else sx
            state["sy"] = sy - 256 if sy & 0x80 else sy
            state["need_key"] = bool(fps & 0x80000000)
            state["fps"] = fps & 0x7FFFFFFF
            state["msgs"] += 1

    sc.on_data = on_data
    quit_ev = threading.Event()
    lost = threading.Event()

    def watchdog():
        while not quit_ev.is_set():
            if global_quit.is_set():
                quit_ev.set()
                break
            if time.time() - last["t"] > LINK_TIMEOUT or not sc.reader.is_alive():
                sc.write_ok = False             # dejar de escribir en el cartucho YA
                lost.set()
                quit_ev.set()
                break
            time.sleep(0.1)
    threading.Thread(target=watchdog, daemon=True).start()
    done_ev.clear()
    try:
        if args.prueba:
            print("Animación de prueba. Ctrl+C para terminar.\n")
            test_animation(streamer, state)
            return False
        first = None
        if args.juego and not os.path.isdir(args.juego):
            first = (os.path.abspath(args.juego), True)
            folder = os.path.dirname(first[0])
        else:
            folder = find_games_folder(args.juego)
        print(f"Carpeta de juegos: {folder}  ({len(list_games(folder))} juegos)")
        dirs = [base_dir(), folder, os.getcwd(), os.path.join(base_dir(), "bios"), os.path.join(folder, "bios"),
                os.path.join(folder, "BIOS")]
        dirs += [os.path.join(folder, os.path.dirname(g)) for g in list_games(folder)]
        bios = find_bios(list(dict.fromkeys(dirs))[:60])
        print(f"BIOS: {bios}" if bios else "BIOS: no encontrada (pon un .bin de BIOS de PS1 en la carpeta)")
        setup_audio_devices()
        menu = Menu(folder, cfg, bios)
        while not quit_ev.is_set():
            choice = first or menu.run(streamer, state, quit_ev)
            first = None
            if not choice:
                break
            path, resume = choice
            print(f"\nArrancando {os.path.basename(path)}")
            done_ev.clear()
            try:
                if not play(path, resume, cfg, streamer, state, quit_ev, done_ev, bios, args):
                    break
            except KeyboardInterrupt:
                raise
            except Exception as e:
                print(f"Error con el juego: {e}")
                menu.error = f"No se pudo arrancar: {str(e).splitlines()[0]}"
                menu.error_until = time.time() + 20
    finally:
        quit_ev.set()
        streamer.close()
        sc.close()
        done_ev.set()
    return lost.is_set()

if __name__ == "__main__":
    try:
        main()
    finally:
        # al abrirlo con doble clic, que la ventana no se cierre sin leer el mensaje
        if getattr(sys, "frozen", False) and not SERVICE_MODE:
            try:
                input("\nPulsa Enter para cerrar...")
            except EOFError:
                pass
