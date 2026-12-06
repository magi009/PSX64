/*
 * cpu.h - Intérprete del MIPS R3000A (CPU de la PlayStation) con COP0.
 *
 * Emula: delay slots de saltos y de carga, excepciones (syscall, break,
 * overflow, errores de alineación, instrucción reservada, interrupciones),
 * aislamiento de caché (SR.IsC) y el hook de TTY de la BIOS.
 * El GTE (COP2) está como stub hasta la etapa 4 (microcódigo RSP).
 */
#ifndef PSX_CPU_H
#define PSX_CPU_H

#include <stdint.h>
#include <stdbool.h>
#include "bus.h"

enum {
    EXC_INT = 0x0, EXC_ADEL = 0x4, EXC_ADES = 0x5, EXC_SYSCALL = 0x8,
    EXC_BREAK = 0x9, EXC_RI = 0xA, EXC_CPU = 0xB, EXC_OV = 0xC
};

enum {
    COP0_BPC = 3, COP0_BDA = 5, COP0_JUMPDEST = 6, COP0_DCIC = 7,
    COP0_BADVADDR = 8, COP0_BDAM = 9, COP0_BPCM = 11, COP0_SR = 12,
    COP0_CAUSE = 13, COP0_EPC = 14, COP0_PRID = 15
};

typedef void (*psx_tty_fn)(char c, void *user);

typedef struct psx_cpu {
    uint32_t r[32];
    uint32_t hi, lo;
    uint32_t pc;        /* instrucción que se ejecutará */
    uint32_t next_pc;   /* la siguiente (para delay slots) */
    uint32_t cur_pc;    /* instrucción en ejecución */

    /* Delay de carga: el valor llega al registro una instrucción después */
    uint32_t ld_reg, ld_val;   /* carga emitida por la instrucción actual */
    uint32_t dl_reg, dl_val;   /* carga pendiente de la instrucción anterior */

    bool branch;        /* la instrucción actual es un salto */
    bool delay_slot;    /* la instrucción actual está en un delay slot */
    bool check_hooks;   /* PC acaba de cambiar por un salto: revisar hooks */

    uint32_t cop0[32];

    psx_bus_t *bus;

    /* Estadísticas */
    uint64_t instr_count;
    uint32_t gte_warned;
    uint32_t last_exception;

    /* TTY de la BIOS (putchar A0:3Ch / B0:3Dh) */
    psx_tty_fn tty;
    void *tty_user;

    /* Carga lateral de un PS-X EXE al llegar al shell (0x80030000) */
    const uint8_t *sideload_exe;
    uint32_t sideload_size;
    bool sideload_done;
} psx_cpu_t;

void psx_cpu_init(psx_cpu_t *c, psx_bus_t *bus);
void psx_cpu_reset(psx_cpu_t *c);

/* Ejecuta una instrucción. Devuelve ciclos aproximados consumidos. */
uint32_t psx_cpu_step(psx_cpu_t *c);

/* Ejecuta aprox. 'cycles' ciclos, avanzando también el bus (timers, vblank) */
void psx_cpu_run(psx_cpu_t *c, uint32_t cycles);

/* Copia un PS-X EXE en RAM y salta a él. Devuelve false si es inválido. */
bool psx_cpu_load_exe(psx_cpu_t *c, const uint8_t *exe, uint32_t size);

#endif
