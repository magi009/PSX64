/*
 * cdrom.c - Controlador de CD-ROM de la PlayStation.
 *
 * Modelo: cada comando produce una primera respuesta (normalmente INT3)
 * tras un breve retraso y, en algunos, una segunda (INT2 al terminar, INT5
 * en error). La lectura (ReadN/ReadS) entrega un INT1 por sector. Las
 * respuestas sólo se entregan cuando el programa ya reconoció la
 * interrupción anterior, como en el hardware real.
 *
 * Referencia: psx-spx (nocash), sección CDROM.
 */
#include "cdrom.h"
#include "bus.h"
#include <string.h>

#define CPU_HZ        33868800u
#define DELAY_FIRST   25000u
#define DELAY_SECOND  50000u
#define DELAY_INIT    120000u
#define SECTOR_1X     (CPU_HZ / 75u)
#define SECTOR_2X     (CPU_HZ / 150u)

/* estado (bits del byte de estado) */
#define ST_ERROR   0x01
#define ST_MOTOR   0x02
#define ST_SHELL   0x10
#define ST_READ    0x20
#define ST_SEEK    0x40
#define ST_PLAY    0x80

typedef struct {
    int32_t delay;
    uint8_t irq;
    uint8_t resp[16];
    uint8_t len;
    uint8_t action;     /* 0 nada, 1 empezar a leer */
} cd_event_t;

enum { ACT_NONE, ACT_START_READ, ACT_STOP_MOTOR };

static struct {
    /* disco */
    cd_read_fn read;
    void *user;
    bool raw;
    uint32_t sectors;

    /* registros */
    uint8_t index;
    uint8_t params[16];
    int nparams;
    uint8_t resp[16];
    int resp_len, resp_pos;
    uint8_t int_enable, int_flag;
    bool busy;

    /* cola de respuestas pendientes */
    cd_event_t ev[4];
    int nev;

    /* estado del lector */
    uint8_t mode;
    bool motor, reading;
    uint32_t seek_lba, read_lba;
    int32_t read_timer;
    bool sector_pending;            /* hay un INT1 esperando a entregarse */

    uint8_t sector[2352];           /* último sector leído (crudo) */
    uint8_t data[2352];             /* FIFO de datos */
    int data_len, data_pos;

    uint32_t stat_sectors, stat_cmds;
} cd;

/* ---------------------------------------------------------------- */

static inline uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
static inline int unbcd(uint8_t v) { return (v >> 4) * 10 + (v & 15); }

static uint8_t stat_byte(void)
{
    if (!cd.read) return ST_SHELL;
    uint8_t s = cd.motor ? ST_MOTOR : 0;
    if (cd.reading) s |= ST_READ;
    return s;
}

void cdrom_reset(void)
{
    cd_read_fn fn = cd.read;
    void *user = cd.user;
    bool raw = cd.raw;
    uint32_t sectors = cd.sectors;
    memset(&cd, 0, sizeof(cd));
    cd.read = fn; cd.user = user; cd.raw = raw; cd.sectors = sectors;
    cd.motor = fn != NULL;
}

void cdrom_set_disc(cd_read_fn fn, void *user, bool raw2352, uint32_t sectors)
{
    cd.read = fn;
    cd.user = user;
    cd.raw = raw2352;
    cd.sectors = sectors;
    cd.motor = fn != NULL;
}

static cd_log_fn cd_log;
void cdrom_set_log(cd_log_fn fn) { cd_log = fn; }

uint32_t cdrom_sectors_read(void) { return cd.stat_sectors; }
uint32_t cdrom_commands(void) { return cd.stat_cmds; }

static void push_event(uint32_t delay, uint8_t irq, const uint8_t *resp, int len, uint8_t action)
{
    if (cd.nev >= 4) return;
    cd_event_t *e = &cd.ev[cd.nev++];
    e->delay = (int32_t)delay;
    e->irq = irq;
    e->len = (uint8_t)len;
    if (len > 0) memcpy(e->resp, resp, (size_t)len);
    e->action = action;
}

static void reply(uint32_t delay, uint8_t irq, uint8_t a)
{
    push_event(delay, irq, &a, 1, ACT_NONE);
}

/* ---------------------------------------------------------------- */
/* Lectura de sectores                                              */

static void lba_to_msf(uint32_t lba, uint8_t *m, uint8_t *s, uint8_t *f)
{
    uint32_t a = lba + 150;
    *m = bcd((int)(a / (75 * 60)));
    *s = bcd((int)((a / 75) % 60));
    *f = bcd((int)(a % 75));
}

static bool load_sector(uint32_t lba)
{
    if (cd_log) cd_log("CD sector %u\n", lba);
    if (!cd.read || lba >= cd.sectors) {
        memset(cd.sector, 0, sizeof(cd.sector));
        return false;
    }
    if (cd.raw) {
        if (!cd.read(cd.user, lba, cd.sector)) return false;
    } else {
        /* imagen .iso: fabricar sincronía, encabezado y subencabezado */
        memset(cd.sector, 0, sizeof(cd.sector));
        cd.sector[0] = 0x00;
        memset(cd.sector + 1, 0xFF, 10);
        lba_to_msf(lba, &cd.sector[12], &cd.sector[13], &cd.sector[14]);
        cd.sector[15] = 2;                    /* modo 2 */
        cd.sector[18] = cd.sector[22] = 0x08; /* submodo: datos */
        if (!cd.read(cd.user, lba, cd.sector + 24)) return false;
    }
    cd.stat_sectors++;
    return true;
}

/* ---------------------------------------------------------------- */
/* Comandos                                                         */

static void command(uint8_t c)
{
    cd.stat_cmds++;
    if (cd_log) {
        cd_log("CD cmd %02X params", c);
        for (int i = 0; i < cd.nparams; i++) cd_log(" %02X", cd.params[i]);
        cd_log("\n");
    }
    uint8_t st = stat_byte();
    bool disc = cd.read != NULL;

    switch (c) {
    case 0x01: /* GetStat */
        reply(DELAY_FIRST, 3, st);
        break;
    case 0x02: /* Setloc mm ss ff (BCD) */
        if (cd.nparams >= 3) {
            int lba = (unbcd(cd.params[0]) * 60 + unbcd(cd.params[1])) * 75 + unbcd(cd.params[2]) - 150;
            cd.seek_lba = lba < 0 ? 0 : (uint32_t)lba;
        }
        reply(DELAY_FIRST, 3, st);
        break;
    case 0x03: /* Play (audio: no implementado) */
        reply(DELAY_FIRST, 3, st);
        break;
    case 0x06: case 0x1B: /* ReadN / ReadS */
        if (!disc) { uint8_t e[2] = { (uint8_t)(st | ST_ERROR), 0x80 }; push_event(DELAY_FIRST, 5, e, 2, ACT_NONE); break; }
        cd.motor = true;
        reply(DELAY_FIRST, 3, (uint8_t)(stat_byte() | ST_READ));
        push_event(0, 0, NULL, 0, ACT_START_READ);
        break;
    case 0x07: /* MotorOn */
        cd.motor = true;
        reply(DELAY_FIRST, 3, st);
        reply(DELAY_SECOND, 2, stat_byte());
        break;
    case 0x08: /* Stop */
        cd.reading = false;
        reply(DELAY_FIRST, 3, st);
        push_event(DELAY_SECOND, 2, &st, 1, ACT_STOP_MOTOR);
        break;
    case 0x09: /* Pause */
        reply(DELAY_FIRST, 3, st);
        cd.reading = false;
        cd.sector_pending = false;
        reply(DELAY_SECOND, 2, stat_byte());
        break;
    case 0x0A: /* Init */
        cd.mode = 0;
        cd.reading = false;
        cd.sector_pending = false;
        cd.motor = disc;
        reply(DELAY_FIRST, 3, st);
        reply(DELAY_INIT, 2, stat_byte());
        break;
    case 0x0B: case 0x0C: /* Mute / Demute */
        reply(DELAY_FIRST, 3, st);
        break;
    case 0x0D: /* Setfilter */
        reply(DELAY_FIRST, 3, st);
        break;
    case 0x0E: /* Setmode */
        if (cd.nparams >= 1) cd.mode = cd.params[0];
        reply(DELAY_FIRST, 3, st);
        break;
    case 0x0F: { /* Getparam */
        uint8_t r[5] = { st, cd.mode, 0, 0, 0 };
        push_event(DELAY_FIRST, 3, r, 5, ACT_NONE);
        break;
    }
    case 0x10: { /* GetlocL: encabezado del último sector */
        uint8_t r[8];
        memcpy(r, cd.sector + 12, 8);
        push_event(DELAY_FIRST, 3, r, 8, ACT_NONE);
        break;
    }
    case 0x11: { /* GetlocP */
        uint32_t lba = cd.reading ? cd.read_lba : cd.seek_lba;
        uint8_t am, as, af, rm, rs, rf;
        lba_to_msf(lba, &am, &as, &af);
        uint32_t rel = lba;
        rm = bcd((int)(rel / (75 * 60))); rs = bcd((int)((rel / 75) % 60)); rf = bcd((int)(rel % 75));
        uint8_t r[8] = { 1, 1, rm, rs, rf, am, as, af };
        push_event(DELAY_FIRST, 3, r, 8, ACT_NONE);
        break;
    }
    case 0x13: { /* GetTN: primera y última pista */
        uint8_t r[3] = { st, 1, 1 };
        push_event(DELAY_FIRST, 3, r, 3, ACT_NONE);
        break;
    }
    case 0x14: { /* GetTD */
        uint8_t m = 0, s = 2, f;
        if (cd.nparams >= 1 && cd.params[0] == 0) lba_to_msf(cd.sectors, &m, &s, &f);
        else { m = 0; s = 2; }
        uint8_t r[3] = { st, m, s };
        push_event(DELAY_FIRST, 3, r, 3, ACT_NONE);
        break;
    }
    case 0x15: case 0x16: /* SeekL / SeekP */
        cd.reading = false;
        cd.read_lba = cd.seek_lba;
        reply(DELAY_FIRST, 3, st);
        reply(DELAY_SECOND, 2, stat_byte());
        break;
    case 0x19: /* Test */
        if (cd.nparams >= 1 && cd.params[0] == 0x20) {
            uint8_t r[4] = { 0x94, 0x09, 0x19, 0xC0 };   /* versión del controlador */
            push_event(DELAY_FIRST, 3, r, 4, ACT_NONE);
        } else {
            reply(DELAY_FIRST, 3, st);
        }
        break;
    case 0x1A: /* GetID */
        reply(DELAY_FIRST, 3, st);
        if (!disc) {
            uint8_t r[8] = { 0x08, 0x40, 0, 0, 0, 0, 0, 0 };   /* sin disco */
            push_event(DELAY_SECOND, 5, r, 8, ACT_NONE);
        } else {
            uint8_t r[8] = { 0x02, 0x00, 0x20, 0x00, 'S', 'C', 'E', 'A' };  /* disco con licencia */
            push_event(DELAY_SECOND, 2, r, 8, ACT_NONE);
        }
        break;
    case 0x1E: /* ReadTOC */
        reply(DELAY_FIRST, 3, st);
        reply(DELAY_INIT, 2, stat_byte());
        break;
    default: { /* comando desconocido: error */
        uint8_t r[2] = { (uint8_t)(st | ST_ERROR), 0x40 };
        push_event(DELAY_FIRST, 5, r, 2, ACT_NONE);
        break;
    }
    }
    cd.nparams = 0;
    cd.busy = true;
}

/* ---------------------------------------------------------------- */
/* Tiempo e interrupciones                                          */

static void raise(psx_bus_t *b, uint8_t irq, const uint8_t *resp, int len)
{
    if (cd_log) {
        cd_log("CD -> INT%d", irq);
        for (int i = 0; i < len; i++) cd_log(" %02X", resp[i]);
        cd_log("  (habilitadas %02X)\n", cd.int_enable);
    }
    cd.int_flag = irq;
    memcpy(cd.resp, resp, (size_t)len);
    cd.resp_len = len;
    cd.resp_pos = 0;
    if (cd.int_flag & cd.int_enable & 0x1F) psx_bus_irq(b, IRQ_CDROM);
}

void cdrom_tick(psx_bus_t *b, uint32_t cycles)
{
    /* respuestas a comandos */
    for (int i = 0; i < cd.nev; i++) cd.ev[i].delay -= (int32_t)cycles;
    while (cd.nev && cd.ev[0].delay <= 0) {
        cd_event_t e = cd.ev[0];
        if (e.irq && cd.int_flag) break;          /* esperar a que reconozcan la anterior */
        memmove(&cd.ev[0], &cd.ev[1], sizeof(cd_event_t) * (size_t)(cd.nev - 1));
        cd.nev--;
        if (e.action == ACT_START_READ) {
            cd.reading = true;
            cd.read_lba = cd.seek_lba;
            cd.read_timer = (int32_t)((cd.mode & 0x80) ? SECTOR_2X : SECTOR_1X);
            cd.sector_pending = false;
        }
        if (e.action == ACT_STOP_MOTOR) cd.motor = false;
        if (e.irq) {
            raise(b, e.irq, e.resp, e.len);
            cd.busy = false;
        }
    }

    /* lectura de sectores */
    if (cd.reading) {
        cd.read_timer -= (int32_t)cycles;
        if (cd.read_timer <= 0 && !cd.sector_pending) {
            load_sector(cd.read_lba);
            cd.read_lba++;
            cd.sector_pending = true;
            cd.read_timer += (int32_t)((cd.mode & 0x80) ? SECTOR_2X : SECTOR_1X);
        }
        if (cd.sector_pending && !cd.int_flag && cd.nev == 0) {
            uint8_t st = (uint8_t)(stat_byte() | ST_READ);
            raise(b, 1, &st, 1);
            cd.sector_pending = false;
        }
    }
}

/* ---------------------------------------------------------------- */
/* Registros                                                        */

uint8_t cdrom_read(uint32_t reg)
{
    switch (reg & 3) {
    case 0: {
        uint8_t s = cd.index & 3;
        if (cd.nparams == 0) s |= 0x08;             /* FIFO de parámetros vacía */
        if (cd.nparams < 16) s |= 0x10;             /* ... y no llena */
        if (cd.resp_pos < cd.resp_len) s |= 0x20;   /* hay respuesta */
        if (cd.data_pos < cd.data_len) s |= 0x40;   /* hay datos */
        if (cd.busy) s |= 0x80;
        return s;
    }
    case 1:
        if (cd.resp_pos < cd.resp_len) return cd.resp[cd.resp_pos++];
        return 0;
    case 2:
        if (cd.data_pos < cd.data_len) return cd.data[cd.data_pos++];
        return 0;
    default:
        if (cd.index & 1) return (uint8_t)(0xE0 | cd.int_flag);
        return (uint8_t)(0xE0 | cd.int_enable);
    }
}

static void fill_data_fifo(void)
{
    if (cd.mode & 0x20) {                 /* sector entero (2340 bytes) */
        memcpy(cd.data, cd.sector + 12, 2340);
        cd.data_len = 2340;
    } else {                              /* sólo datos (2048 bytes) */
        memcpy(cd.data, cd.sector + 24, 2048);
        cd.data_len = 2048;
    }
    cd.data_pos = 0;
}

void cdrom_write(uint32_t reg, uint8_t v)
{
    switch (reg & 3) {
    case 0:
        cd.index = v & 3;
        break;
    case 1:
        if (cd.index == 0) command(v);
        break;
    case 2:
        if (cd.index == 0) { if (cd.nparams < 16) cd.params[cd.nparams++] = v; }
        else if (cd.index == 1) cd.int_enable = v & 0x1F;
        break;
    default:
        if (cd.index == 0) {
            if (v & 0x80) fill_data_fifo();
            else { cd.data_len = 0; cd.data_pos = 0; }
        } else if (cd.index == 1) {
            if (cd_log && (v & 0x1F)) cd_log("CD ack %02X\n", v);
            cd.int_flag &= (uint8_t)~(v & 0x1F);
            if (v & 0x40) cd.nparams = 0;
        }
        break;
    }
}

uint32_t cdrom_dma_read(void)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t byte = cd.data_pos < cd.data_len ? cd.data[cd.data_pos++] : 0;
        v |= (uint32_t)byte << (8 * i);
    }
    return v;
}
