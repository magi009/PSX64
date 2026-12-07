#!/usr/bin/env python3
r"""
puente_pc - Lado PC del puente PSX64. Un emulador de PS1 (núcleo libretro)
corre en el PC; cada imagen va a la Analogue 3D por el USB del SummerCart64 y
el mando de la consola vuelve al PC.

Uso:
  puente_pc                     menú con los juegos de la carpeta actual
  puente_pc "C:\juegos\Crash.cue" arranca ese juego (L+R+START: menú)
  puente_pc C:\juegos            menú con los juegos de esa carpeta
  puente_pc --calidad           imagen de 16 bits (por defecto 8 bits, 60/s)
  puente_pc --prueba            animación de prueba
  puente_pc --puerto COM5 / --listar / --diag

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
SLOT_SIZE = 0x40000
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


class SC64:
    def __init__(self, port, strategy="reset"):
        self.ser = open_port(port, strategy)
        self.ser.timeout = 0.5
        self.lock = threading.Lock()
        self.responses = []
        self.resp_cv = threading.Condition()
        self.on_data = None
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
                if self.on_data:
                    self.on_data(dtype, data[4:4 + size])

    def send(self, cid, a0=0, a1=0, data=b""):
        pkt = b"CMD" + cid + struct.pack(">II", a0, a1)
        with self.lock:
            self.ser.write(pkt + data if len(data) < 65536 else pkt)
            if len(data) >= 65536:
                self.ser.write(data)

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


def find_port(verbose=False):
    cands = []
    for p in serial.tools.list_ports.comports():
        desc = f"{p.description} {p.serial_number or ''} {p.product or ''}"
        if p.vid == FTDI_VID or "SC64" in desc.upper():
            cands.append(p.device)
    for dev in cands:
        sc, msg = probe(dev, verbose)
        if sc:
            return sc, dev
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
# Juegos: frontend libretro mínimo (núcleo de PS1 en el PC)
# ---------------------------------------------------------------------------
import ctypes
import os

NUCLEO_DEFECTO = "pcsx_rearmed_libretro.dll"
NUCLEO_URL = "https://buildbot.libretro.com/nightly/windows/x86_64/latest/pcsx_rearmed_libretro.dll.zip"


def base_dir():
    if getattr(sys, "frozen", False):
        return os.path.dirname(sys.executable)
    return os.path.dirname(os.path.abspath(__file__))


def ensure_core(path):
    if os.path.exists(path):
        return path
    print(f"No encuentro el núcleo {os.path.basename(path)}. Lo descargo de libretro:")
    print(f"  {NUCLEO_URL}")
    import io
    import urllib.request
    import zipfile
    data = urllib.request.urlopen(NUCLEO_URL, timeout=60).read()
    with zipfile.ZipFile(io.BytesIO(data)) as z:
        name = [n for n in z.namelist() if n.lower().endswith(".dll")][0]
        with open(path, "wb") as f:
            f.write(z.read(name))
    print("  listo.")
    return path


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


ENV_CB = ctypes.CFUNCTYPE(ctypes.c_bool, ctypes.c_uint, ctypes.c_void_p)
VIDEO_CB = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint, ctypes.c_uint, ctypes.c_size_t)
AUDIO_CB = ctypes.CFUNCTYPE(None, ctypes.c_int16, ctypes.c_int16)
AUDIO_BATCH_CB = ctypes.CFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t)
POLL_CB = ctypes.CFUNCTYPE(None)
STATE_CB = ctypes.CFUNCTYPE(ctypes.c_int16, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint)

# N64 (bit de joypad_buttons_t.raw) -> RetroPad (PS1)
#   A=X(cruz)  B=cuadrado  C-der=circulo  C-arr=triangulo  L=L1  R=R1  Z=L2  C-aba=R2
#   C-izq=SELECT  START=START  cruceta=cruceta
N64_TO_RETRO = [(15, 0), (14, 1), (0, 8), (3, 9), (5, 10), (4, 11), (13, 12), (2, 13),
                (1, 2), (12, 3), (11, 4), (10, 5), (9, 6), (8, 7)]


class Juego:
    def __init__(self, core_path, game_path, pad):
        import numpy as np
        self.np = np
        self.pad = pad                       # dict con "buttons", "sx", "sy"
        self.fmt = 0                         # 0RGB1555 por defecto
        self.frame = None                    # última imagen convertida (bytes N64)
        self.new_frame = False
        self.maps = {}
        self.keep = []
        sysdir = base_dir().encode("mbcs" if os.name == "nt" else "utf-8")
        savedir = os.path.join(base_dir(), "guardados")
        os.makedirs(savedir, exist_ok=True)
        # bytes que viven tanto como el objeto: el núcleo guarda estos punteros
        self.sysdir_b = ctypes.create_string_buffer(sysdir)
        self.savedir_b = ctypes.create_string_buffer(savedir.encode("mbcs" if os.name == "nt" else "utf-8"))
        self.fps = 60.0

        self.lib = ctypes.CDLL(core_path)
        L = self.lib
        self.cb_env = ENV_CB(self._env)
        self.cb_video = VIDEO_CB(self._video)
        self.cb_audio = AUDIO_CB(lambda l, r: None)
        self.cb_batch = AUDIO_BATCH_CB(lambda data, frames: frames)
        self.cb_poll = POLL_CB(lambda: None)
        self.cb_state = STATE_CB(self._state)
        L.retro_set_environment(self.cb_env)
        L.retro_set_video_refresh(self.cb_video)
        L.retro_set_audio_sample(self.cb_audio)
        L.retro_set_audio_sample_batch(self.cb_batch)
        L.retro_set_input_poll(self.cb_poll)
        L.retro_set_input_state(self.cb_state)
        L.retro_init()

        info = RetroSystemInfo()
        L.retro_get_system_info(ctypes.byref(info))
        print(f"Núcleo: {info.library_name.decode()} {info.library_version.decode()}")
        gpath = os.path.abspath(game_path)
        gi = RetroGameInfo()
        gi.path = gpath.encode("mbcs" if os.name == "nt" else "utf-8")
        if not info.need_fullpath:
            with open(gpath, "rb") as f:
                blob = f.read()
            buf = ctypes.create_string_buffer(blob, len(blob))
            self.keep.append(buf)
            gi.data = ctypes.cast(buf, ctypes.c_void_p)
            gi.size = len(blob)
        L.retro_load_game.restype = ctypes.c_bool
        if not L.retro_load_game(ctypes.byref(gi)):
            raise RuntimeError("el núcleo no pudo cargar el juego (prueba con el .cue, .bin, .chd o .pbp del juego)")
        av = RetroAVInfo()
        L.retro_get_system_av_info(ctypes.byref(av))
        self.fps = av.timing.fps or 60.0
        try:
            L.retro_set_controller_port_device(0, 1)
        except Exception:
            pass
        print(f"Juego cargado: {os.path.basename(gpath)}  ({self.fps:.2f} cuadros/s)")

    def _env(self, cmd, data):
        cmd &= 0xFFFF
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
            if av.timing.fps > 0:
                self.fps = av.timing.fps
            return True
        if cmd in (8, 11, 16, 35, 37):                   # rendimiento, descriptores, opciones, mandos, geometría
            return True
        return False

    def _video(self, data, w, h, pitch):
        if not data:                                     # imagen repetida
            self.new_frame = self.frame is not None
            return
        np = self.np
        key = (w, h)
        if key not in self.maps:
            ys = (np.arange(H) * h // H).astype(np.intp)
            xs = (np.arange(W) * w // W).astype(np.intp)
            self.maps[key] = np.ix_(ys, xs)
        idx = self.maps[key]
        raw = np.ctypeslib.as_array((ctypes.c_uint8 * (pitch * h)).from_address(data)).reshape(h, pitch)
        if self.fmt == 1:
            px = raw.view(np.uint32)[:, :w][idx]
            r = (px >> 16) & 255; g = (px >> 8) & 255; b = px & 255
        elif self.fmt == 2:
            px = raw.view(np.uint16)[:, :w][idx].astype(np.uint32)
            r = (px >> 11) << 3; g = ((px >> 5) & 63) << 2; b = (px & 31) << 3
        else:
            px = raw.view(np.uint16)[:, :w][idx].astype(np.uint32)
            r = ((px >> 10) & 31) << 3; g = ((px >> 5) & 31) << 3; b = (px & 31) << 3
        self.frame = np.dstack((r, g, b)).astype(np.uint8)   # (240, 320, 3)
        self.new_frame = True

    def _state(self, port, device, index, id_):
        if port != 0:
            return 0
        device &= 0xFF
        raw = self.pad.get("buttons", 0)
        sx, sy = self.pad.get("sx", 0), self.pad.get("sy", 0)
        if device == 1:                                  # JOYPAD
            pressed = 0
            for bit, rid in N64_TO_RETRO:
                if (raw >> bit) & 1:
                    pressed |= 1 << rid
            if sy > 40: pressed |= 1 << 4
            if sy < -40: pressed |= 1 << 5
            if sx < -40: pressed |= 1 << 6
            if sx > 40: pressed |= 1 << 7
            if id_ == 256:                               # máscara completa
                return pressed
            return 1 if (pressed >> id_) & 1 else 0
        if device == 5 and index == 0:                   # ANALOG, stick izquierdo
            v = sx if id_ == 0 else -sy
            return max(-32767, min(32767, v * 400))
        return 0

    def run_frame(self):
        self.lib.retro_run()

    def close(self):
        try:
            self.lib.retro_unload_game()
            self.lib.retro_deinit()
        except Exception:
            pass
        # descargar la DLL para poder arrancar otro juego desde cero
        try:
            if os.name == "nt":
                import _ctypes
                _ctypes.FreeLibrary(self.lib._handle)
            else:
                import _ctypes
                _ctypes.dlclose(self.lib._handle)
        except Exception:
            pass



# ---------------------------------------------------------------------------
# Imagen -> formato de la consola
# ---------------------------------------------------------------------------
import numpy as np


def encode(rgb, mode):
    """rgb: (240, 320, 3) uint8. Devuelve (formato, bytes) para la consola.
    mode 8: paleta de 256 colores + índices (la consola la pinta con el RDP)
    mode 16: RGBA5551 directo (más fiel, el doble de datos)"""
    if mode == 16:
        c = rgb.astype(np.uint16)
        px = ((c[..., 0] >> 3) << 11) | ((c[..., 1] >> 3) << 6) | ((c[..., 2] >> 3) << 1) | 1
        return 0, px.astype(">u2").tobytes()
    from PIL import Image
    img = Image.fromarray(rgb, "RGB").quantize(colors=256, method=Image.Quantize.FASTOCTREE)
    idx = img.tobytes()
    pal = (img.getpalette() or [])[:768]
    pal += [0] * (768 - len(pal))
    p = np.array(pal, dtype=np.uint16).reshape(256, 3)
    tl = ((p[:, 0] >> 3) << 11) | ((p[:, 1] >> 3) << 6) | ((p[:, 2] >> 3) << 1) | 1
    return 1, tl.astype(">u2").tobytes() + idx


class Streamer:
    """Manda a la consola siempre la imagen más reciente, sin pisar casillas
    que aún no ha leído. Si la consola va atrasada, las imágenes viejas se
    descartan (el juego no se frena ni acumula retraso)."""

    def __init__(self, sc, state, mode, ahead):
        self.sc, self.state, self.mode, self.ahead = sc, state, mode, ahead
        self.cv = threading.Condition()
        self.latest = None
        self.stop = False
        self.n = 0
        self.sent = self.bytes = self.dropped = 0
        self.sent_at = {}
        self.th = threading.Thread(target=self._run, daemon=True)
        self.th.start()

    def submit(self, rgb):
        with self.cv:
            if self.latest is not None:
                self.dropped += 1
            self.latest = rgb
            self.cv.notify()

    def _run(self):
        warned = time.time()
        while True:
            with self.cv:
                while self.latest is None and not self.stop:
                    self.cv.wait(0.1)
                if self.stop:
                    return
            t0 = time.time()
            while self.n - self.state["shown"] > self.ahead and not self.stop:
                if time.time() - t0 > 3 and time.time() - warned > 3:
                    print("La consola no responde: ¿está abierta puente.z64?")
                    warned = time.time()
                time.sleep(0.0005)
            with self.cv:
                rgb, self.latest = self.latest, None
            if rgb is None:
                continue
            fmt, payload = encode(rgb, self.mode)
            n = self.n
            self.sc.send(b"M", SLOT0 + (n % NSLOTS) * SLOT_SIZE, len(payload), payload)
            self.sc.send(b"M", HDR, 20, struct.pack(">IIIII", MAGIC, n, W, H, fmt))
            self.sc.drop_responses()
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
            self.cv.notify()


# ---------------------------------------------------------------------------
# Mando (bits de joypad_buttons_t.raw)
# ---------------------------------------------------------------------------
B_A, B_B, B_Z, B_START, B_UP, B_DOWN, B_LEFT, B_RIGHT = 15, 14, 13, 12, 11, 10, 9, 8
B_L, B_R = 5, 4


def pad_bits(state):
    """Botones de la N64 con el stick convertido en cruceta."""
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


# ---------------------------------------------------------------------------
# Menú de juegos (lo dibuja el PC; la consola lo muestra como una imagen más)
# ---------------------------------------------------------------------------
EXTS = (".cue", ".chd", ".pbp", ".iso", ".m3u", ".img", ".ccd", ".mds", ".bin")


def list_games(folder):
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
            except OSError:
                pass
    out = []
    for n in files:
        low = n.lower()
        if not low.endswith(EXTS) or low in referenced:
            continue
        if low.endswith(".bin") and os.path.getsize(os.path.join(folder, n)) < 2 * 1024 * 1024:
            continue      # BIOS y otros .bin pequeños no son juegos
        out.append(n)
    return out


class Menu:
    VISIBLE = 13

    def __init__(self, folder):
        from PIL import ImageFont
        self.folder = folder
        try:
            self.font = ImageFont.load_default(size=13)
            self.big = ImageFont.load_default(size=16)
        except TypeError:
            self.font = self.big = ImageFont.load_default()
        self.sel = 0
        self.top = 0

    def render(self, games, msg):
        from PIL import Image, ImageDraw
        img = Image.new("RGB", (W, H), (12, 16, 48))
        d = ImageDraw.Draw(img)
        d.rectangle([0, 12, W, 32], fill=(30, 40, 110))
        d.text((8, 14), "PSX64 - Elige un juego", font=self.big, fill=(255, 255, 255))
        if not games:
            d.text((10, 50), "No hay juegos en esta carpeta:", font=self.font, fill=(255, 220, 120))
            d.text((10, 68), self.folder[-46:], font=self.font, fill=(200, 200, 200))
            d.text((10, 96), "Pon ahí los .cue/.bin, .chd o .pbp", font=self.font, fill=(200, 200, 200))
            d.text((10, 112), "y vuelve a abrir puente_pc.", font=self.font, fill=(200, 200, 200))
        y0 = 38
        for i in range(self.top, min(len(games), self.top + self.VISIBLE)):
            y = y0 + (i - self.top) * 14
            name = os.path.splitext(games[i])[0]
            if len(name) > 44:
                name = name[:43] + "…"
            if i == self.sel:
                d.rectangle([4, y - 1, W - 5, y + 13], fill=(240, 200, 40))
                d.text((10, y), name, font=self.font, fill=(0, 0, 0))
            else:
                d.text((10, y), name, font=self.font, fill=(230, 230, 230))
        if len(games) > self.VISIBLE:
            d.text((W - 60, 22 - 8), f"{self.sel + 1}/{len(games)}", font=self.font, fill=(180, 180, 255))
        bios = "BIOS: SCPH1001" if os.path.exists(os.path.join(base_dir(), "SCPH1001.BIN")) \
            or os.path.exists(os.path.join(base_dir(), "scph1001.bin")) else "BIOS: simulada"
        d.rectangle([0, H - 30, W, H], fill=(20, 24, 70))
        d.text((6, H - 28), msg or "A: jugar   Arriba/Abajo   L/R: página", font=self.font, fill=(255, 255, 255))
        d.text((6, H - 15), f"{bios}   En juego: L+R+START = menu", font=self.font, fill=(170, 170, 220))
        return np.asarray(img, dtype=np.uint8)

    def run(self, streamer, state):
        games = list_games(self.folder)
        prev = pad_bits(state)
        hold_t = {}
        last_send = 0.0
        dirty = True
        msg = ""
        # no arrancar un juego con la A que aún esté pulsada al volver
        while (pad_bits(state) >> B_A) & 1 or hotkey_menu(state):
            time.sleep(0.02)
        prev = pad_bits(state)
        while True:
            cur = pad_bits(state)
            now = time.time()
            pressed = cur & ~prev
            for b in (B_UP, B_DOWN):            # repetición al mantener
                if (cur >> b) & 1:
                    if (pressed >> b) & 1:
                        hold_t[b] = now + 0.35
                    elif now >= hold_t.get(b, now + 1):
                        pressed |= 1 << b
                        hold_t[b] = now + 0.08
            prev = cur
            if games:
                old = self.sel
                if (pressed >> B_UP) & 1: self.sel = (self.sel - 1) % len(games)
                if (pressed >> B_DOWN) & 1: self.sel = (self.sel + 1) % len(games)
                if (pressed >> B_L) & 1: self.sel = max(0, self.sel - self.VISIBLE)
                if (pressed >> B_R) & 1: self.sel = min(len(games) - 1, self.sel + self.VISIBLE)
                if self.sel < self.top: self.top = self.sel
                if self.sel >= self.top + self.VISIBLE: self.top = self.sel - self.VISIBLE + 1
                if self.sel != old: dirty = True
                if (pressed >> B_A) & 1:
                    return os.path.join(self.folder, games[self.sel])
            if dirty or now - last_send > 0.5:   # reenviar para que la consola no se quede esperando
                streamer.submit(self.render(games, msg))
                last_send = now
                dirty = False
            time.sleep(1 / 60)


# ---------------------------------------------------------------------------
# Partida
# ---------------------------------------------------------------------------
def play(path, args, streamer, state):
    core = ensure_core(args.nucleo or os.path.join(base_dir(), NUCLEO_DEFECTO))
    t0 = time.time()
    while (pad_bits(state) >> B_A) & 1 and time.time() - t0 < 2:   # que la A del menú no llegue al juego
        time.sleep(0.01)
    juego = Juego(core, path, state)
    print("Jugando. En el mando, L+R+START vuelve al menú. Ctrl+C aquí para salir.\n")
    period = 1.0 / juego.fps
    next_t = time.perf_counter()
    emu = 0
    t_stat = time.time()
    try:
        while True:
            if hotkey_menu(state):
                print("Volviendo al menú...")
                return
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
                streamer.submit(juego.frame)
            t = time.time()
            if t - t_stat >= 1.0:
                dt = t - t_stat
                sent, nbytes, dropped = streamer.take_stats()
                lat = (state["lat_sum"] / state["lat_n"] * 1000) if state["lat_n"] else 0
                state["lat_sum"], state["lat_n"] = 0.0, 0
                print(f"juego {emu / dt:5.1f}/s | enviadas {sent / dt:5.1f}/s | consola {state['fps']:3d}/s | "
                      f"USB {nbytes / dt / 1e6:4.1f} MB/s | saltadas {dropped:3d} | retraso {lat:5.1f} ms | "
                      f"mando: {describe_buttons(state['buttons'])}")
                emu = 0
                t_stat = t
    finally:
        juego.close()


def test_animation(streamer, state):
    """Animación de prueba (sin juego): degradado y barra que se mueve."""
    yy, xx = np.mgrid[0:H, 0:W]
    base = np.dstack((xx * 255 // W, yy * 255 // H, np.full_like(xx, 128))).astype(np.uint8)
    f = 0
    t_stat = time.time()
    while True:
        img = base.copy()
        bx = (f * 5) % (W - 16)
        img[:, bx:bx + 16] = 255
        streamer.submit(img)
        f += 1
        time.sleep(1 / 60)
        t = time.time()
        if t - t_stat >= 1.0:
            sent, nbytes, dropped = streamer.take_stats()
            lat = (state["lat_sum"] / state["lat_n"] * 1000) if state["lat_n"] else 0
            state["lat_sum"], state["lat_n"] = 0.0, 0
            print(f"enviadas {sent / (t - t_stat):5.1f}/s | consola {state['fps']:3d}/s | "
                  f"USB {nbytes / (t - t_stat) / 1e6:4.1f} MB/s | retraso {lat:5.1f} ms | "
                  f"mando: {describe_buttons(state['buttons'])}")
            t_stat = t


# ---------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description="Puente PSX64: juegos de PS1 en la consola")
    ap.add_argument("juego", nargs="?", help="juego de PS1 o carpeta de juegos (por defecto, la carpeta actual)")
    ap.add_argument("--calidad", action="store_true",
                    help="imagen de 16 bits (más fiel, el doble de datos; por defecto 8 bits a 60/s)")
    ap.add_argument("--colchon", type=int, default=2,
                    help="imágenes que el PC puede ir por delante (1 = menos retraso, 2 = más fluido)")
    ap.add_argument("--prueba", action="store_true", help="animación de prueba en vez de juegos")
    ap.add_argument("--nucleo", help=f"núcleo libretro (por defecto {NUCLEO_DEFECTO}, se descarga solo)")
    ap.add_argument("--puerto", help="puerto serie del SummerCart64 (p. ej. COM5)")
    ap.add_argument("--listar", action="store_true", help="mostrar puertos serie")
    ap.add_argument("--diag", action="store_true", help="mostrar el detalle de la conexión con el SC64")
    args = ap.parse_args()

    if args.listar:
        for p in serial.tools.list_ports.comports():
            print(f"{p.device}: {p.description}  VID={p.vid} PID={p.pid} SN={p.serial_number}")
        return

    if args.puerto:
        sc, msg = probe(args.puerto, args.diag)
        if not sc:
            print(f"{args.puerto}: {msg}")
            return
        dev = args.puerto
    else:
        sc, dev = find_port(args.diag)
        if not sc:
            print("No encontré el SummerCart64.\n")
            ports = list(serial.tools.list_ports.comports())
            if not ports:
                print("Windows no ve NINGÚN puerto serie (COM). Revisa el cable USB (de datos)")
                print("y el driver FTDI (sc64_drivers.bat, opción 1).")
            else:
                print("Puertos que ve Windows:")
                for p in ports:
                    print(f"  {p.device}: {p.description}  VID={p.vid} PID={p.pid} SN={p.serial_number}")
                print("\nSi alguno es el SummerCart64, pruébalo con: puente_pc --puerto COMx")
            return
    ok, ver = sc.call(b"V")
    if ok and len(ver) >= 8:
        major, minor, rev = struct.unpack(">HHI", ver[:8])
        print(f"SummerCart64 en {dev}, firmware {major}.{minor}.{rev}")
    else:
        print(f"SummerCart64 en {dev}")

    state = {"shown": -1, "buttons": 0, "sx": 0, "sy": 0, "fps": 0, "msgs": 0, "lat_sum": 0.0, "lat_n": 0}
    streamer = Streamer(sc, state, 16 if args.calidad else 8, max(1, min(NSLOTS - 1, args.colchon)))

    def on_data(dtype, payload):
        if dtype == 0x02 and len(payload) >= 16:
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
            state["fps"] = fps
            state["msgs"] += 1

    sc.on_data = on_data
    print(f"Imagen: {'16 bits (calidad)' if args.calidad else '8 bits (fluida)'}, "
          f"colchón {streamer.ahead}")

    try:
        if args.prueba:
            print("Animación de prueba. Ctrl+C para terminar.\n")
            test_animation(streamer, state)
            return
        folder = os.getcwd()
        first = None
        if args.juego:
            if os.path.isdir(args.juego):
                folder = os.path.abspath(args.juego)
            else:
                first = os.path.abspath(args.juego)
                folder = os.path.dirname(first)
        menu = Menu(folder)
        while True:
            path = first or menu.run(streamer, state)
            first = None
            print(f"\nArrancando {os.path.basename(path)}")
            try:
                play(path, args, streamer, state)
            except Exception as e:
                print(f"Error con el juego: {e}")
                time.sleep(2)
    except KeyboardInterrupt:
        pass
    finally:
        streamer.close()
        sc.close()


if __name__ == "__main__":
    try:
        main()
    finally:
        # al abrirlo con doble clic, que la ventana no se cierre sin leer el mensaje
        if getattr(sys, "frozen", False):
            input("\nPulsa Enter para cerrar...")
