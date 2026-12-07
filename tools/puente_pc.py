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


def main():
    ap = argparse.ArgumentParser(description="Puente PSX64: prueba de velocidad")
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
            state["fps"] = fps
            state["msgs"] += 1

    sc.on_data = on_data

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
