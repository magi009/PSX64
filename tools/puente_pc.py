#!/usr/bin/env python3
"""
puente_pc - Lado PC del puente PSX64: manda imágenes a la Analogue 3D por el
USB del SummerCart64 y recibe de vuelta qué imagen mostró y el mando.

Fase actual: PRUEBA DE VELOCIDAD. Manda una animación de prueba lo más
rápido que permita la consola y muestra cada segundo:
  enviadas/s, mostradas/s en la consola, MB/s por USB y botones del mando.

Uso:
  puente_pc               (busca el SummerCart64 automáticamente)
  puente_pc --puerto COM5
  puente_pc --listar      (muestra los puertos serie)

En la consola debe estar cargada la ROM puente.z64.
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


def rgb5551(r, g, b):
    return ((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | 1


def make_test_frames(n=60):
    """Animación de prueba: degradado, barra móvil y contador en binario."""
    rows = []
    for y in range(H):
        row = bytearray()
        for x in range(W):
            row += struct.pack(">H", rgb5551(x * 255 // W, y * 255 // H, 128))
        rows.append(bytes(row))
    white = struct.pack(">H", rgb5551(255, 255, 255)) * 16
    red = struct.pack(">H", rgb5551(255, 0, 0)) * 8
    frames = []
    for f in range(n):
        bx = (f * W // n) % (W - 16)
        out = bytearray()
        for y in range(H):
            row = bytearray(rows[y])
            row[bx * 2:(bx + 16) * 2] = white
            if 200 <= y < 216:
                for bit in range(8):
                    if (f >> bit) & 1:
                        x0 = 16 + bit * 12
                        row[x0 * 2:(x0 + 8) * 2] = red
            out += row
        frames.append(bytes(out))
    return frames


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
            r = (px >> 19) & 31; g = (px >> 11) & 31; b = (px >> 3) & 31
        elif self.fmt == 2:
            px = raw.view(np.uint16)[:, :w][idx].astype(np.uint32)
            r = px >> 11; g = (px >> 6) & 31; b = px & 31
        else:
            px = raw.view(np.uint16)[:, :w][idx].astype(np.uint32)
            r = (px >> 10) & 31; g = (px >> 5) & 31; b = px & 31
        out = ((r << 11) | (g << 6) | (b << 1) | 1).astype(">u2")
        self.frame = out.tobytes()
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


def run_game(sc, args, state, sent_at, ahead):
    core = ensure_core(args.nucleo or os.path.join(base_dir(), NUCLEO_DEFECTO))
    juego = Juego(core, args.juego, state)
    print("Jugando. Ctrl+C para terminar.\n")

    lock = threading.Condition()
    box = {"frame": None, "stop": False, "sent": 0, "bytes": 0, "dropped": 0}

    def sender():
        n = 0
        while True:
            with lock:
                while box["frame"] is None and not box["stop"]:
                    lock.wait(0.1)
                if box["stop"]:
                    return
            # esperar casilla libre; mientras tanto, se queda la imagen más nueva
            t_wait = time.time()
            while n - state["shown"] > ahead and not box["stop"]:
                if time.time() - t_wait > 3:
                    print("La consola no responde: ¿está cargada puente.z64?")
                    t_wait = time.time()
                time.sleep(0.0005)
            with lock:
                frame, box["frame"] = box["frame"], None
            if frame is None:
                continue
            sc.send(b"M", SLOT0 + (n % NSLOTS) * SLOT_SIZE, FRAME_BYTES, frame)
            sc.send(b"M", HDR, 16, struct.pack(">IIII", MAGIC, n, W, H))
            sc.drop_responses()
            sent_at[n] = time.perf_counter()
            sent_at.pop(n - 64, None)
            box["sent"] += 1
            box["bytes"] += FRAME_BYTES
            n += 1

    th = threading.Thread(target=sender, daemon=True)
    th.start()
    period = 1.0 / juego.fps
    next_t = time.perf_counter()
    emu = 0
    t_stat = time.time()
    try:
        while True:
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
                with lock:
                    if box["frame"] is not None:
                        box["dropped"] += 1
                    box["frame"] = juego.frame
                    lock.notify()
            t = time.time()
            if t - t_stat >= 1.0:
                dt = t - t_stat
                lat = (state["lat_sum"] / state["lat_n"] * 1000) if state["lat_n"] else 0
                state["lat_sum"], state["lat_n"] = 0.0, 0
                print(f"juego {emu / dt:5.1f} cuadros/s | enviadas {box['sent'] / dt:5.1f}/s | "
                      f"consola {state['fps']:3d}/s | saltadas {box['dropped']:3d} | "
                      f"retraso {lat:5.1f} ms | mando: {describe_buttons(state['buttons'])}")
                emu = 0
                box["sent"] = box["bytes"] = box["dropped"] = 0
                t_stat = t
    except KeyboardInterrupt:
        pass
    finally:
        with lock:
            box["stop"] = True
            lock.notify()
        juego.close()


def main():
    ap = argparse.ArgumentParser(description="Puente PSX64: juegos de PS1 en la consola")
    ap.add_argument("juego", nargs="?", help="juego de PS1 (.cue, .bin, .chd, .pbp); sin juego: animación de prueba")
    ap.add_argument("--nucleo", help=f"núcleo libretro (por defecto {NUCLEO_DEFECTO}, se descarga solo)")
    ap.add_argument("--puerto", help="puerto serie del SummerCart64 (p. ej. COM5)")
    ap.add_argument("--listar", action="store_true", help="mostrar puertos serie")
    ap.add_argument("--diag", action="store_true", help="mostrar el detalle de la conexión con el SC64")
    ap.add_argument("--colchon", type=int, default=1,
                    help="imágenes que el PC puede ir por delante de la consola (1 = mínima latencia, máx. 5)")
    ap.add_argument("--max", action="store_true", help="mandar lo más rápido posible (sin límite de 60/s)")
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
                print("Windows no ve NINGÚN puerto serie (COM). Revisa:")
                print("  1. Que el cable USB sea de datos (muchos sólo cargan).")
                print("  2. El Administrador de dispositivos: con el SummerCart64")
                print("     conectado debe salir en 'Puertos (COM y LPT)'. Si sale con")
                print("     un aviso amarillo, falta el driver FTDI (VCP).")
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

    state = {"shown": -1, "buttons": 0, "fps": 0, "msgs": 0, "lat_sum": 0.0, "lat_n": 0}
    sent_at = {}
    ahead = max(1, min(NSLOTS - 1, args.colchon))

    def on_data(dtype, payload):
        if dtype == 0x02 and len(payload) >= 16:
            shown, buttons, stick, fps = struct.unpack(">IIII", payload[:16])
            shown = -1 if shown == 0xFFFFFFFF else shown
            if shown > state["shown"] and shown in sent_at:
                # retraso: desde que el PC terminó de mandar la imagen hasta que la consola avisó
                state["lat_sum"] += time.perf_counter() - sent_at[shown]
                state["lat_n"] += 1
            state["shown"] = shown
            state["buttons"] = buttons
            state["sx"] = ((stick >> 8) & 0xFF) - 256 if (stick >> 8) & 0x80 else (stick >> 8) & 0xFF
            state["sy"] = (stick & 0xFF) - 256 if stick & 0x80 else stick & 0xFF
            state["fps"] = fps
            state["msgs"] += 1

    sc.on_data = on_data

    if args.juego:
        try:
            run_game(sc, args, state, sent_at, ahead)
        except Exception as e:
            print(f"Error con el juego: {e}")
        finally:
            sc.close()
        return

    print("Preparando animación de prueba...")
    frames = make_test_frames()
    print("Enviando. Ctrl+C para terminar.\n")

    n = 0
    period = 0.0 if args.max else 1.0 / 60.0
    next_t = time.perf_counter()
    sent_bytes = 0
    t_stat = time.time()
    sent_win = 0
    try:
        while True:
            if period:
                now = time.perf_counter()
                if now < next_t:
                    time.sleep(max(0.0, next_t - now - 0.001))
                    while time.perf_counter() < next_t:
                        pass
                next_t = max(next_t + period, time.perf_counter() - period)
            # no pisar una casilla que la consola aún no terminó de leer
            t_wait = time.time()
            while n - state["shown"] > ahead:
                if time.time() - t_wait > 2:
                    print("La consola no responde: ¿está cargada puente.z64?")
                    t_wait = time.time()
                time.sleep(0.0005)
            slot = n % NSLOTS
            if n == 0:
                ok, _ = sc.call(b"M", SLOT0, FRAME_BYTES, frames[0], timeout=5)
                if not ok:
                    print("El SummerCart64 rechazó la escritura en su memoria" if ok is False
                          else "El SummerCart64 no confirmó la escritura (tiempo agotado)")
                    return
            else:
                sc.send(b"M", SLOT0 + slot * SLOT_SIZE, FRAME_BYTES, frames[n % len(frames)])
            sc.send(b"M", HDR, 16, struct.pack(">IIII", MAGIC, n, W, H))
            sent_at[n] = time.perf_counter()
            sent_at.pop(n - 64, None)
            sc.drop_responses()
            sent_bytes += FRAME_BYTES + 16
            sent_win += 1
            n += 1
            now = time.time()
            if now - t_stat >= 1.0:
                dt = now - t_stat
                lat = (state["lat_sum"] / state["lat_n"] * 1000) if state["lat_n"] else 0
                state["lat_sum"], state["lat_n"] = 0.0, 0
                print(f"enviadas {sent_win / dt:5.1f}/s | consola {state['fps']:3d}/s | "
                      f"USB {sent_bytes / dt / 1e6:5.2f} MB/s | retraso {lat:5.1f} ms | "
                      f"mando: {describe_buttons(state['buttons'])}")
                sent_win = 0
                sent_bytes = 0
                t_stat = now
    except KeyboardInterrupt:
        pass
    finally:
        sc.close()


if __name__ == "__main__":
    try:
        main()
    finally:
        # al abrirlo con doble clic, que la ventana no se cierre sin leer el mensaje
        if getattr(sys, "frozen", False):
            input("\nPulsa Enter para cerrar...")
