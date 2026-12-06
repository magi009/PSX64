/*
 * sio.c - SIO0: mandos de la PlayStation.
 *
 * Protocolo del mando digital (cada byte se intercambia en ambos
 * sentidos; tras cada byte, salvo el último, el mando responde con un
 * pulso /ACK que produce la interrupción IRQ7):
 *
 *   consola: 01   42   00   00     00
 *   mando:   FF   41   5A   botL   botH      (botones: 0 = pulsado)
 *
 * Las tarjetas de memoria (dirección 0x81) no están conectadas: no hay
 * respuesta ni /ACK, que es lo que ve la BIOS sin tarjeta.
 *
 * Referencia: psx-spx (nocash), "Controllers and Memory Cards".
 */
#include "sio.h"
#include "bus.h"
#include <string.h>

#define ACK_DELAY 338
/* Ciclos que se adelanta el reloj del mando cada vez que el programa consulta
 * el estado (SIO o I_STAT). Las rutinas de la BIOS esperan el /ACK con un
 * bucle de sólo ~80 vueltas; con el recompilador el tiempo emulado avanza a
 * saltos entre bloques y el /ACK no llegaría a tiempo. Una vuelta de esos
 * bucles cuesta unos 40-60 ciclos reales, así que esto sólo adelanta lo que
 * el programa ya está esperando. */
#define POLL_CYCLES 48

static struct {
    uint16_t mode, ctrl, baud;
    uint8_t rx;
    bool rx_full;

    bool busy;            /* transferencia en curso */
    int32_t xfer_timer;
    uint8_t pending_rx;
    bool pending_ack;

    int32_t ack_timer;
    bool ack_level;
    bool irq;

    int phase;            /* -1 = sin dispositivo hasta deseleccionar */
    psx_bus_t *bus;

    bool connected[2];
    uint16_t buttons[2];  /* lógica negativa, como los envía el mando */
} s;

void sio_reset(void)
{
    bool c0 = s.connected[0], c1 = s.connected[1];
    uint16_t b0 = s.buttons[0], b1 = s.buttons[1];
    memset(&s, 0, sizeof(s));
    s.connected[0] = c0; s.connected[1] = c1;
    s.buttons[0] = b0 ? b0 : 0xFFFF; s.buttons[1] = b1 ? b1 : 0xFFFF;
    s.baud = 0x88;
}

void sio_set_pad(int port, bool connected, uint16_t pressed)
{
    port &= 1;
    s.connected[port] = connected;
    s.buttons[port] = (uint16_t)~pressed;
}

static uint8_t respond(uint8_t tx, bool *ack)
{
    int port = (s.ctrl >> 13) & 1;
    *ack = false;
    if (!(s.ctrl & 2)) return 0xFF;            /* sin /SEL (DTR) */
    switch (s.phase) {
    case 0:
        if (tx == 0x01 && s.connected[port]) { s.phase = 1; *ack = true; return 0xFF; }
        s.phase = -1;                           /* tarjeta (0x81) u otro: nada */
        return 0xFF;
    case 1:
        s.phase = 2; *ack = true;
        return 0x41;                            /* mando digital */
    case 2:
        s.phase = 3; *ack = true;
        return 0x5A;
    case 3:
        s.phase = 4; *ack = true;
        return (uint8_t)s.buttons[port];
    case 4:
        s.phase = -1;                           /* último byte: sin /ACK */
        return (uint8_t)(s.buttons[port] >> 8);
    default:
        return 0xFF;
    }
}

uint32_t sio_read(uint32_t off, int size)
{
    (void)size;
    switch (off & 0xF) {
    case 0x0: case 0x1: case 0x2: case 0x3: {
        uint8_t v = s.rx_full ? s.rx : 0xFF;
        s.rx_full = false;
        return v;
    }
    case 0x4: case 0x5: case 0x6: case 0x7: {
        sio_poll();
        uint32_t st = 1;                        /* TX listo */
        if (s.rx_full) st |= 1u << 1;
        if (!s.busy) st |= 1u << 2;             /* TX terminado */
        if (s.ack_level) st |= 1u << 7;
        if (s.irq) st |= 1u << 9;
        return st;
    }
    case 0x8: case 0x9: case 0xA: case 0xB:
        return s.mode | ((uint32_t)s.ctrl << 16);
    default:
        return (uint32_t)s.baud << 16;
    }
}

void sio_write(uint32_t off, uint32_t v, int size)
{
    off &= 0xF;
    if (off <= 0x3) {                           /* datos: empezar a transferir */
        bool ack;
        s.pending_rx = respond((uint8_t)v, &ack);
        s.pending_ack = ack;
        s.busy = true;
        s.ack_level = false;
        s.xfer_timer = (int32_t)((s.baud ? s.baud : 0x88) * 8);
        return;
    }
    if (off == 0x8 || off == 0x9) {
        s.mode = (uint16_t)v;
        if (size == 4) off = 0xA, v >>= 16;
        else return;
    }
    if (off == 0xA || off == 0xB) {
        uint16_t c = (uint16_t)v;
        if (c & 0x40) {                         /* reset */
            s.rx_full = false; s.busy = false; s.irq = false;
            s.ack_timer = 0; s.phase = 0;
            c &= (uint16_t)~0x40;
        }
        if (c & 0x10) s.irq = false;            /* reconocer IRQ */
        if (!(c & 2)) s.phase = 0;              /* deseleccionado */
        s.ctrl = (uint16_t)(c & ~0x10);
        return;
    }
    if (off == 0xE || off == 0xF) s.baud = (uint16_t)v;
}

void sio_tick(psx_bus_t *b, uint32_t cycles)
{
    s.bus = b;
    if (s.busy) {
        s.xfer_timer -= (int32_t)cycles;
        if (s.xfer_timer <= 0) {
            s.busy = false;
            s.rx = s.pending_rx;
            s.rx_full = true;
            if (s.pending_ack) s.ack_timer = ACK_DELAY;
        }
    }
    if (s.ack_timer > 0) {
        s.ack_timer -= (int32_t)cycles;
        if (s.ack_timer <= 0) {
            s.ack_timer = 0;
            s.ack_level = true;
            if (s.ctrl & 0x1000) {              /* interrupción por /ACK */
                s.irq = true;
                psx_bus_irq(b, IRQ_PAD);
            }
        }
    }
}

void sio_poll(void)
{
    if (s.bus && (s.busy || s.ack_timer > 0)) sio_tick(s.bus, POLL_CYCLES);
}
