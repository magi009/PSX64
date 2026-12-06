/*
 * sio.h - Puerto de mandos y tarjetas de memoria de la PS1 (SIO0,
 * 0x1F801040-0x1F80104F) con un mando digital (SCPH-1080).
 */
#ifndef PSX_SIO_H
#define PSX_SIO_H

#include <stdint.h>
#include <stdbool.h>

struct psx_bus;

/* Botones de la PS1 (bit = 0 cuando está pulsado, como en el hardware) */
enum {
    PAD_SELECT = 1 << 0, PAD_L3 = 1 << 1, PAD_R3 = 1 << 2, PAD_START = 1 << 3,
    PAD_UP = 1 << 4, PAD_RIGHT = 1 << 5, PAD_DOWN = 1 << 6, PAD_LEFT = 1 << 7,
    PAD_L2 = 1 << 8, PAD_R2 = 1 << 9, PAD_L1 = 1 << 10, PAD_R1 = 1 << 11,
    PAD_TRIANGLE = 1 << 12, PAD_CIRCLE = 1 << 13, PAD_CROSS = 1 << 14, PAD_SQUARE = 1 << 15
};

void     sio_reset(void);
uint32_t sio_read(uint32_t off, int size);
void     sio_write(uint32_t off, uint32_t v, int size);
void     sio_tick(struct psx_bus *b, uint32_t cycles);
/* El programa está consultando un estado: adelanta un poco el reloj del mando */
void     sio_poll(void);

/* pressed: máscara de botones PAD_* pulsados (lógica positiva) */
void     sio_set_pad(int port, bool connected, uint16_t pressed);

#endif
