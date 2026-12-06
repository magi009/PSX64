/*
 * cdrom.h - Controlador de CD-ROM de la PlayStation.
 *
 * Emula los registros 0x1F801800-0x1F801803, los comandos que usan la BIOS
 * y los juegos (GetStat, Setloc, ReadN/ReadS, Pause, Init, Setmode, SeekL,
 * GetID, ReadTOC, GetTN, GetTD, Test...), las respuestas con su retraso e
 * interrupciones, y el DMA de datos (canal 3).
 *
 * El disco se lee a través de una función que entrega sectores crudos de
 * 2352 bytes (imagen .bin) o de 2048 bytes (imagen .iso).
 */
#ifndef PSX_CDROM_H
#define PSX_CDROM_H

#include <stdint.h>
#include <stdbool.h>

struct psx_bus;

/* Lee el sector 'lba' (0 = 00:02:00). raw2352 = true si entrega 2352 bytes
 * (con encabezados), false si entrega sólo los 2048 bytes de datos. */
typedef bool (*cd_read_fn)(void *user, uint32_t lba, uint8_t *out);

void    cdrom_reset(void);
void    cdrom_set_disc(cd_read_fn fn, void *user, bool raw2352, uint32_t sectors);
uint8_t cdrom_read(uint32_t reg);
void    cdrom_write(uint32_t reg, uint8_t v);
void    cdrom_tick(struct psx_bus *b, uint32_t cycles);
uint32_t cdrom_dma_read(void);

/* Registro de depuración (opcional) */
typedef void (*cd_log_fn)(const char *fmt, ...);
void cdrom_set_log(cd_log_fn fn);

/* Estadísticas */
uint32_t cdrom_sectors_read(void);
uint32_t cdrom_commands(void);

#endif
