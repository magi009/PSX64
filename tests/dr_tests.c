/*
 * dr_tests.c - Pruebas del recompilador en el PC.
 *
 * El código que genera el recompilador es MIPS de la N64, que el PC no
 * puede ejecutar. Aquí hay un pequeño simulador del VR4300 (registros de
 * 64 bits, operaciones de 32 bits con extensión de signo, delay slots)
 * que sólo entiende las instrucciones que el recompilador emite. Si el
 * generador emite algo distinto, la prueba falla.
 *
 * Pruebas:
 *  1. Diferencial: miles de programas PS1 aleatorios ejecutados con el
 *     intérprete y con el recompilador; registros y memoria deben coincidir.
 *  2. BIOS: arranque con ambos motores; la salida TTY debe ser idéntica.
 *
 *   ./dr_tests [bios.bin] [programa.exe]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "../src/psx/cpu.h"
#include "../src/psx/bus.h"
#include "../src/psx/dynarec.h"
#include "../src/psx/sio.h"
#include "../src/psx/gpu.h"

/* ------------------------------------------------------------------ */
/* Espacio de direcciones simulado (direcciones KSEG0 de 32 bits)      */

#define FAKE_CPU      0x80100000u
#define FAKE_RAM      0x80200000u
#define FAKE_CP       0x80400000u
#define FAKE_CODE     0x80500000u
#define FAKE_STACK    0x80700000u
#define STACK_SIZE    0x10000u
#define FAKE_HELPER   0x80800000u
#define FAKE_RET      0x80900000u
#define FAKE_HPC      0x80A00000u
#define FAKE_HCODE    0x80B00000u
#define FAKE_BUS      0x80C00000u

static psx_bus_t bus;
static psx_cpu_t cpu;
static dr_t *dr;
static uint8_t stack_mem[STACK_SIZE] __attribute__((aligned(16)));

static uint64_t sim_insns;

static uint8_t *xlate(uint32_t a, uint32_t size)
{
    struct { uint32_t base, len; uint8_t *host; } map[] = {
        { FAKE_CPU,   sizeof(psx_cpu_t),  (uint8_t *)&cpu },
        { FAKE_RAM,   PSX_RAM_SIZE,       bus.ram },
        { FAKE_CP,    DR_NUM_PAGES,       dr->code_page },
        { FAKE_CODE,  DR_CODE_SIZE,       dr->code },
        { FAKE_STACK, STACK_SIZE,         stack_mem },
        { FAKE_HPC,   sizeof(dr->hash_pc),   (uint8_t *)dr->hash_pc },
        { FAKE_HCODE, sizeof(dr->hash_code), (uint8_t *)dr->hash_code },
        { FAKE_BUS,   sizeof(psx_bus_t),  (uint8_t *)&bus },
    };
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (a >= map[i].base && a + size <= map[i].base + map[i].len)
            return map[i].host + (a - map[i].base);
    fprintf(stderr, "SIM: acceso fuera de mapa %08X\n", a);
    exit(2);
}

static inline int64_t sx32(uint64_t v) { return (int64_t)(int32_t)(uint32_t)v; }

static void need_sx(int64_t v, const char *what, uint32_t pc)
{
    if (v != sx32((uint64_t)v)) {
        fprintf(stderr, "SIM: %s con valor no extendido en %08X\n", what, pc);
        exit(2);
    }
}

/* Simula dr->enter: trampolín con (cpu, código, presupuesto) */
static int32_t sim_enter(dr_t *d, uint32_t code_addr, int32_t budget)
{
    int64_t R[32] = {0}, HI = 0, LO = 0;
    R[4] = sx32(FAKE_CPU);
    R[5] = sx32(code_addr);
    R[6] = budget;
    R[29] = sx32(FAKE_STACK + STACK_SIZE);
    R[31] = sx32(FAKE_RET);
    R[28] = 0x1234; /* gp: el código no debe tocarlo */
    int64_t s_in[8];
    for (int i = 0; i < 8; i++) s_in[i] = R[16 + i] = 0x1111 * (i + 1);
    R[30] = 0x7777;

    uint32_t pc = d->tgt.code + d->tramp_off, npc = pc + 4;
    for (uint64_t guard = 0; guard < 50000000; guard++) {
        if (pc == FAKE_RET) {
            bool ok = R[29] == sx32(FAKE_STACK + STACK_SIZE) && R[28] == 0x1234 && R[30] == 0x7777;
            for (int i = 0; i < 8; i++) ok = ok && R[16 + i] == s_in[i];
            if (!ok) { fprintf(stderr, "SIM: registros preservados corruptos al volver\n"); exit(2); }
            return (int32_t)R[2];
        }
        if (pc >= FAKE_HELPER && pc < FAKE_HELPER + 16 * DRH_COUNT) {
            int h = (pc - FAKE_HELPER) / 16;
            if ((uint32_t)R[4] != FAKE_CPU) { fprintf(stderr, "SIM: a0 != cpu en helper\n"); exit(2); }
            uint32_t ret = dr_helpers[h](&cpu, (uint32_t)R[5], (uint32_t)R[6], (uint32_t)R[7]);
            /* los helpers destruyen los registros temporales (como haría C) */
            for (int r = 1; r <= 15; r++) R[r] = 0x0BADBAD0 + r;
            R[24] = R[25] = 0x0BADBAD0;
            R[2] = sx32(ret);
            pc = (uint32_t)R[31];
            npc = pc + 4;
            continue;
        }
        uint32_t ins;
        memcpy(&ins, xlate(pc, 4), 4);
        uint32_t cur = pc;
        pc = npc;
        npc += 4;
        sim_insns++;

        uint32_t op = ins >> 26, rs = (ins >> 21) & 31, rt = (ins >> 16) & 31, rd = (ins >> 11) & 31;
        uint32_t sa = (ins >> 6) & 31, fn = ins & 63;
        int64_t simm = (int16_t)(ins & 0xFFFF);
        uint64_t uimm = ins & 0xFFFF;
        int64_t s = R[rs], t = R[rt];
        uint32_t ea = (uint32_t)(s + simm);
        uint32_t btgt = cur + 4 + (uint32_t)(simm << 2);
        int64_t res = 0;
        int wr = -1;

        switch (op) {
        case 0:
            switch (fn) {
            case 0: need_sx(t, "SLL", cur); res = sx32((uint32_t)t << sa); wr = rd; break;
            case 2: need_sx(t, "SRL", cur); res = sx32((uint32_t)t >> sa); wr = rd; break;
            case 3: need_sx(t, "SRA", cur); res = sx32((uint32_t)((int32_t)t >> sa)); wr = rd; break;
            case 4: need_sx(t, "SLLV", cur); res = sx32((uint32_t)t << (s & 31)); wr = rd; break;
            case 6: need_sx(t, "SRLV", cur); res = sx32((uint32_t)t >> (s & 31)); wr = rd; break;
            case 7: need_sx(t, "SRAV", cur); res = sx32((uint32_t)((int32_t)t >> (s & 31))); wr = rd; break;
            case 8: npc = (uint32_t)s; break;
            case 9: R[rd] = sx32(cur + 8); npc = (uint32_t)s; break;
            case 16: res = HI; wr = rd; break;
            case 18: res = LO; wr = rd; break;
            case 24: { need_sx(s, "MULT", cur); need_sx(t, "MULT", cur);
                int64_t p = (int64_t)(int32_t)s * (int64_t)(int32_t)t;
                LO = sx32((uint64_t)p); HI = sx32((uint64_t)p >> 32); break; }
            case 25: { need_sx(s, "MULTU", cur); need_sx(t, "MULTU", cur);
                uint64_t p = (uint64_t)(uint32_t)s * (uint64_t)(uint32_t)t;
                LO = sx32(p); HI = sx32(p >> 32); break; }
            case 33: need_sx(s, "ADDU", cur); need_sx(t, "ADDU", cur); res = sx32((uint32_t)s + (uint32_t)t); wr = rd; break;
            case 35: need_sx(s, "SUBU", cur); need_sx(t, "SUBU", cur); res = sx32((uint32_t)s - (uint32_t)t); wr = rd; break;
            case 36: res = s & t; wr = rd; break;
            case 37: res = s | t; wr = rd; break;
            case 38: res = s ^ t; wr = rd; break;
            case 39: res = ~(s | t); wr = rd; break;
            case 42: res = s < t; wr = rd; break;
            case 43: res = (uint64_t)s < (uint64_t)t; wr = rd; break;
            default: fprintf(stderr, "SIM: SPECIAL %d no soportado en %08X\n", fn, cur); exit(2);
            }
            break;
        case 2: npc = ((cur + 4) & 0xF0000000u) | ((ins & 0x3FFFFFF) << 2); break;
        case 1:
            if (rt == 0) { if (s < 0) npc = btgt; }
            else if (rt == 1) { if (s >= 0) npc = btgt; }
            else { fprintf(stderr, "SIM: REGIMM %d\n", rt); exit(2); }
            break;
        case 4: if (s == t) npc = btgt; break;
        case 5: if (s != t) npc = btgt; break;
        case 6: if (s <= 0) npc = btgt; break;
        case 7: if (s > 0) npc = btgt; break;
        case 9: need_sx(s, "ADDIU", cur); res = sx32((uint32_t)s + (uint32_t)simm); wr = rt; break;
        case 10: res = s < simm; wr = rt; break;
        case 11: res = (uint64_t)s < (uint64_t)simm; wr = rt; break;
        case 12: res = s & (int64_t)uimm; wr = rt; break;
        case 13: res = s | (int64_t)uimm; wr = rt; break;
        case 14: res = s ^ (int64_t)uimm; wr = rt; break;
        case 15: res = sx32((uint32_t)uimm << 16); wr = rt; break;
        case 32: { int8_t v; memcpy(&v, xlate(ea, 1), 1); res = v; wr = rt; break; }
        case 33: { int16_t v; if (ea & 1) goto unal; memcpy(&v, xlate(ea, 2), 2); res = v; wr = rt; break; }
        case 35: { int32_t v; if (ea & 3) goto unal; memcpy(&v, xlate(ea, 4), 4); res = v; wr = rt; break; }
        case 36: { uint8_t v; memcpy(&v, xlate(ea, 1), 1); res = v; wr = rt; break; }
        case 37: { uint16_t v; if (ea & 1) goto unal; memcpy(&v, xlate(ea, 2), 2); res = v; wr = rt; break; }
        case 40: { uint8_t v = (uint8_t)t; memcpy(xlate(ea, 1), &v, 1); break; }
        case 41: { uint16_t v = (uint16_t)t; if (ea & 1) goto unal; memcpy(xlate(ea, 2), &v, 2); break; }
        case 43: { uint32_t v = (uint32_t)t; if (ea & 3) goto unal; memcpy(xlate(ea, 4), &v, 4); break; }
        case 55: { if (ea & 7) goto unal; memcpy(&res, xlate(ea, 8), 8); wr = rt; break; }
        case 63: { if (ea & 7) goto unal; memcpy(xlate(ea, 8), &t, 8); break; }
        default: fprintf(stderr, "SIM: opcode %d no soportado en %08X\n", op, cur); exit(2);
        }
        if (wr > 0) R[wr] = res;
        R[0] = 0;
        continue;
    unal:
        fprintf(stderr, "SIM: acceso desalineado del HOST en %08X (dir %08X)\n", cur, ea);
        exit(2);
    }
    fprintf(stderr, "SIM: bucle infinito en código generado\n");
    exit(2);
}

static void sim_unused(void) { (void)sim_insns; }

static void setup_dr(void)
{
    dr = calloc(1, sizeof(*dr));
    if (!dr || !dr_init(dr, &cpu)) { puts("sin memoria"); exit(1); }
    dr->tgt.ram = FAKE_RAM;
    dr->tgt.code_page = FAKE_CP;
    dr->tgt.code = FAKE_CODE;
    dr->tgt.hash_pc = FAKE_HPC;
    dr->tgt.hash_code = FAKE_HCODE;
    dr->tgt.irq_dirty = FAKE_BUS + (uint32_t)offsetof(psx_bus_t, irq_dirty);
    for (int i = 0; i < DRH_COUNT; i++) dr->tgt.helper[i] = FAKE_HELPER + 16 * i;
    dr_emit_runtime(dr);
    dr->enter = sim_enter;
    sim_unused();
}

/* ------------------------------------------------------------------ */
/* 1. Prueba diferencial                                               */

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

#define PROG_BASE 0x80010000u
#define DATA_BASE 0x80020000u
#define DATA_SIZE 1024u

static uint32_t R_(uint32_t fn, uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa)
{ return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn; }
static uint32_t I_(uint32_t op, uint32_t rs, uint32_t rt, uint32_t imm)
{ return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF); }

static uint32_t rreg(void) { uint32_t r = rnd() % 28; return r == 0 ? 1 : r; } /* 1..27, r28 = base */
static uint32_t sreg(void) { return rnd() % 29; }                              /* puede ser r0 o base */

static uint32_t cop2(uint32_t rs, uint32_t rt, uint32_t rd) { return (0x12u << 26) | (rs << 21) | (rt << 16) | (rd << 11); }

static uint32_t rand_simple(bool allow_load)
{
    uint32_t k = rnd() % (allow_load ? 17 : 12);
    if (k == 10) return cop2(4, sreg(), rnd() % 32);            /* MTC2 */
    if (k == 11) {
        if (rnd() & 1) return cop2(6, sreg(), rnd() % 32);       /* CTC2 */
        static const uint32_t cmds[] = { 0x01, 0x06, 0x0C, 0x10, 0x11, 0x12, 0x13, 0x14, 0x16,
                                         0x1B, 0x1C, 0x1E, 0x20, 0x28, 0x29, 0x2A, 0x2D, 0x2E,
                                         0x30, 0x3D, 0x3E, 0x3F };
        uint32_t c = cmds[rnd() % (sizeof(cmds) / sizeof(cmds[0]))] | (rnd() & ((1u << 19) | (1u << 10) | (0xFu << 13)));
        return (0x12u << 26) | (1u << 25) | c;                   /* comando */
    }
    if (k >= 14) return cop2((rnd() & 1) ? 0 : 2, rreg(), rnd() % 32);   /* MFC2 / CFC2 */
    switch (k) {
    case 0: { static const uint32_t f[] = {0x21,0x23,0x24,0x25,0x26,0x27,0x2A,0x2B};
              return R_(f[rnd() % 8], sreg(), sreg(), rreg(), 0); }
    case 1: { static const uint32_t f[] = {0,2,3}; return R_(f[rnd() % 3], 0, sreg(), rreg(), rnd() % 32); }
    case 2: { static const uint32_t f[] = {4,6,7}; return R_(f[rnd() % 3], sreg(), sreg(), rreg(), 0); }
    case 3: { static const uint32_t o[] = {9,10,11,12,13,14}; return I_(o[rnd() % 6], sreg(), rreg(), rnd()); }
    case 4: return I_(15, 0, rreg(), rnd());
    case 5: { static const uint32_t f[] = {0x18,0x19,0x1A,0x1B}; return R_(f[rnd() % 4], sreg(), sreg(), 0, 0); }
    case 6: { static const uint32_t f[] = {0x10,0x12}; return R_(f[rnd() % 2], 0, 0, rreg(), 0); }
    case 7: { static const uint32_t f[] = {0x11,0x13}; return R_(f[rnd() % 2], sreg(), 0, 0, 0); }
    case 8: case 9: { /* escrituras alineadas en el área de datos */
        uint32_t op = (uint32_t[]){0x28, 0x29, 0x2B}[rnd() % 3];
        uint32_t off = rnd() % (DATA_SIZE - 4);
        off &= op == 0x2B ? ~3u : op == 0x29 ? ~1u : ~0u;
        return I_(op, 28, sreg(), off);
    }
    default: { /* cargas alineadas (incluye LWL/LWR) */
        uint32_t op = (uint32_t[]){0x20, 0x21, 0x23, 0x24, 0x25, 0x22, 0x26}[rnd() % 7];
        uint32_t off = rnd() % (DATA_SIZE - 4);
        off &= op == 0x23 ? ~3u : (op == 0x21 || op == 0x25) ? ~1u : ~0u;
        return I_(op, 28, rreg(), off);
    }
    }
}

static int gen_program(uint32_t *p, int max)
{
    int n = 0;
    int len = 8 + rnd() % (max - 24);
    while (n < len) {
        if (rnd() % 8 == 0 && n + 2 < len) {
            /* salto hacia adelante dentro del programa; delay slot sin cargas */
            uint32_t skip = 1 + rnd() % 5;
            if ((uint32_t)n + 1 + skip >= (uint32_t)len) skip = 1;
            uint32_t k = rnd() % 8, ins;
            switch (k) {
            case 0: ins = I_(4, sreg(), sreg(), skip); break;
            case 1: ins = I_(5, sreg(), sreg(), skip); break;
            case 2: ins = I_(6, sreg(), 0, skip); break;
            case 3: ins = I_(7, sreg(), 0, skip); break;
            case 4: ins = I_(1, sreg(), 0, skip); break;       /* BLTZ */
            case 5: ins = I_(1, sreg(), 1, skip); break;       /* BGEZ */
            case 6: ins = I_(1, sreg(), 0x11, skip); break;    /* BGEZAL */
            default: ins = (3u << 26) | (((PROG_BASE + (n + 1 + skip) * 4) & 0x0FFFFFFF) >> 2); break; /* JAL */
            }
            p[n++] = ins;
            p[n++] = rand_simple(false);
        } else {
            p[n++] = rand_simple(true);
        }
    }
    /* fin: j fin; nop */
    p[n] = (2u << 26) | (((PROG_BASE + n * 4) & 0x0FFFFFFF) >> 2);
    p[n + 1] = 0;
    return n;  /* índice de la instrucción final */
}

static void reset_machine(void)
{
    psx_bus_reset(&bus);
    psx_cpu_reset(&cpu);
}

static void load_case(const uint32_t *prog, int nwords, uint32_t seed_data)
{
    reset_machine();
    for (int i = 0; i < nwords; i++) psx_bus_write32(&bus, PROG_BASE + i * 4, prog[i]);
    uint32_t s = seed_data;
    for (uint32_t i = 0; i < DATA_SIZE; i += 4) { s = s * 1664525u + 1013904223u; psx_bus_write32(&bus, DATA_BASE + i, s); }
    s = seed_data ^ 0xABCDEF;
    for (int r = 1; r < 32; r++) { s = s * 1664525u + 1013904223u; cpu.r[r] = (r % 3) ? s : (s & 0xFF); }
    cpu.r[28] = DATA_BASE;
    cpu.hi = 0x13579BDF; cpu.lo = 0x2468ACE0;
    cpu.cop0[COP0_SR] |= 1u << 30;   /* GTE habilitado */
    cpu.pc = PROG_BASE; cpu.next_pc = PROG_BASE + 4;
}

typedef struct { uint32_t r[32], hi, lo; uint8_t data[DATA_SIZE]; } snap_t;

static void take(snap_t *s)
{
    memcpy(s->r, cpu.r, sizeof(s->r));
    s->hi = cpu.hi; s->lo = cpu.lo;
    for (uint32_t i = 0; i < DATA_SIZE; i++) s->data[i] = psx_bus_read8(&bus, DATA_BASE + i);
}

static bool run_both(const uint32_t *prog, int end, uint32_t seed, snap_t *a, snap_t *b)
{
    uint32_t end_pc = PROG_BASE + end * 4;
    if (dr) { dr_free(dr); free(dr); dr = NULL; }
    load_case(prog, end + 2, seed);
    int steps = 0;
    while (cpu.pc != end_pc && steps < 2000) { psx_cpu_step(&cpu); steps++; }
    psx_cpu_step(&cpu); psx_cpu_step(&cpu);
    take(a);

    setup_dr();
    load_case(prog, end + 2, seed);
    int iters = 0;
    while (cpu.pc != end_pc && iters < 2000) { dr_run(dr, 2); iters++; }
    take(b);
    return memcmp(a, b, sizeof(*a)) == 0;
}

static int differential(int cases)
{
    static uint32_t prog[200];
    int bad = 0;
    for (int tc = 0; tc < cases && bad < 5; tc++) {
        int end = gen_program(prog, 180);
        uint32_t seed = rnd();
        snap_t a, b;
        if (run_both(prog, end, seed, &a, &b)) continue;
        bad++;
        /* reducir: reemplazar instrucciones por NOP mientras siga fallando */
        for (int i = 0; i < end; i++) {
            if (prog[i] == 0) continue;
            uint32_t keep = prog[i];
            prog[i] = 0;
            /* no dejar saltos con delay slot de salto */
            if (run_both(prog, end, seed, &a, &b)) prog[i] = keep;
        }
        run_both(prog, end, seed, &a, &b);
        printf("FALLA caso %d (semilla %u) - programa mínimo:\n", tc, seed);
        for (int i = 0; i < end; i++) if (prog[i]) printf("    %08X: %08X\n", PROG_BASE + i * 4, prog[i]);
        for (int r = 0; r < 32; r++)
            if (a.r[r] != b.r[r]) printf("  r%-2d intérprete=%08X dynarec=%08X\n", r, a.r[r], b.r[r]);
        if (a.hi != b.hi) printf("  hi %08X vs %08X\n", a.hi, b.hi);
        if (a.lo != b.lo) printf("  lo %08X vs %08X\n", a.lo, b.lo);
        for (uint32_t i = 0; i < DATA_SIZE; i++)
            if (a.data[i] != b.data[i]) { printf("  memoria +%u: %02X vs %02X\n", i, a.data[i], b.data[i]); break; }
    }
    return bad;
}

/* Casos fijos: desbordamiento y excepción en delay slot */
static int fixed_cases(void)
{
    int bad = 0;
    struct { const char *name; uint32_t prog[8]; int n; } cases[] = {
        { "ADD con overflow", { I_(15,0,1,0x7FFF), I_(13,1,1,0xFFFF), I_(9,0,2,1), I_(9,0,3,9), R_(0x20,1,2,3,0), 0, 0, 0 }, 8 },
        { "SYSCALL en delay slot", { I_(4,0,0,4), 0x0000000C, 0, 0, 0, 0, 0, 0 }, 8 },
        { "LW desalineado", { I_(15,0,4,0x8002), I_(0x23,4,2,1), 0, 0, 0, 0, 0, 0 }, 8 },
        { "SW con caché aislada", { I_(15,0,1,1), (0x10u<<26)|(4u<<21)|(1u<<16)|(12u<<11), I_(15,0,5,0x8002), I_(9,0,6,99), I_(0x2B,5,6,0x100), 0, 0, 0 }, 8 },
    };
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        uint32_t epc[2], cause[2], r3[2], mem[2];
        for (int engine = 0; engine < 2; engine++) {
            if (dr) { dr_free(dr); free(dr); dr = NULL; }
            if (engine) setup_dr();
            reset_machine();
            for (int i = 0; i < cases[k].n; i++) psx_bus_write32(&bus, PROG_BASE + i * 4, cases[k].prog[i]);
            cpu.pc = PROG_BASE; cpu.next_pc = PROG_BASE + 4;
            cpu.r[3] = 9;
            uint32_t exc0 = cpu.exc_count;
            for (int it = 0; it < 64 && cpu.exc_count == exc0 && (cpu.pc >> 16) == (PROG_BASE >> 16); it++) {
                if (engine) dr_run(dr, 2); else psx_cpu_step(&cpu);
            }
            epc[engine] = cpu.cop0[COP0_EPC];
            cause[engine] = cpu.cop0[COP0_CAUSE];
            r3[engine] = cpu.r[3];
            mem[engine] = psx_bus_read32(&bus, 0x80020100u);
        }
        bool ok = epc[0] == epc[1] && cause[0] == cause[1] && r3[0] == r3[1] && mem[0] == mem[1];
        printf("%-28s %s", cases[k].name, ok ? "OK\n" : "FALLA");
        if (!ok) { printf(" EPC %08X/%08X CAUSE %08X/%08X r3 %X/%X mem %X/%X\n",
                          epc[0], epc[1], cause[0], cause[1], r3[0], r3[1], mem[0], mem[1]); bad++; }
    }
    return bad;
}

/* ------------------------------------------------------------------ */
/* 2. Arranque de la BIOS                                              */

static char tty_buf[2][4096];
static int tty_len[2];
static int tty_which;
static void tty(char ch, void *u) { (void)u; if (tty_len[tty_which] < 4095) tty_buf[tty_which][tty_len[tty_which]++] = ch; }

static uint8_t *read_file(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    *size = (uint32_t)n;
    return b;
}

static int bios_test(const char *bios_path, const char *exe_path, uint32_t mcycles)
{
    uint32_t bsize, esize = 0;
    uint8_t *bios = read_file(bios_path, &bsize);
    uint8_t *exe = exe_path ? read_file(exe_path, &esize) : NULL;
    if (!bios) { printf("no se pudo leer la BIOS\n"); return 1; }
    uint32_t gp0[2], vsum[2];
    for (int engine = 0; engine < 2; engine++) {
        if (dr) { dr_free(dr); free(dr); dr = NULL; }
        psx_bus_load_bios(&bus, bios, bsize);
        psx_bus_reset(&bus);
        psx_cpu_init(&cpu, &bus);
        cpu.tty = tty;
        cpu.sideload_exe = exe; cpu.sideload_size = esize;
        tty_which = engine;
        sim_insns = 0;
        if (engine) setup_dr();
        /* DR_PRESS="down@a-b,cross@c-d" en millones de ciclos */
        const char *press = getenv("DR_PRESS");
        for (uint32_t i = 0; i < mcycles; i++) {
            uint16_t pr = 0;
            if (press) {
                char buf[256]; strncpy(buf, press, 255); buf[255] = 0;
                for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
                    char n[16]; unsigned a, b2;
                    if (sscanf(t, "%15[a-z]@%u-%u", n, &a, &b2) == 3 && i >= a && i < b2)
                        pr |= !strcmp(n, "down") ? PAD_DOWN : !strcmp(n, "cross") ? PAD_CROSS : 0;
                }
            }
            sio_set_pad(0, true, pr);
            if (engine) dr_run(dr, 1000000); else psx_cpu_run(&cpu, 1000000);
        }
        gp0[engine] = gpu_gp0_count();
        if (getenv("DR_DUMP")) {
            char path[256];
            snprintf(path, sizeof(path), "%s_%s.ppm", getenv("DR_DUMP"), engine ? "dynarec" : "interp");
            FILE *f = fopen(path, "wb");
            gpu_display_t d; gpu_get_display(&d);
            fprintf(f, "P6\n%d %d\n255\n", d.w, d.h);
            for (int y = 0; y < d.h; y++) for (int x = 0; x < d.w; x++) {
                uint16_t c = gpu_vram()[((d.y + y) & 511) * VRAM_W + ((d.x + x) & 1023)];
                uint8_t rgb[3] = { (uint8_t)((c & 31) << 3), (uint8_t)(((c >> 5) & 31) << 3), (uint8_t)(((c >> 10) & 31) << 3) };
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
        }
        vsum[engine] = 2166136261u;
        for (int i = 0; i < VRAM_W * VRAM_H; i++) vsum[engine] = (vsum[engine] ^ gpu_vram()[i]) * 16777619u;
        memset(gpu_vram(), 0, VRAM_W * VRAM_H * 2);
        if (engine)
            printf("dynarec: %u bloques compilados, %u invalidados, %u vaciados, %u interpretados,"
                   " %u bucles de espera, %llu entradas desde C, codigo %u KB,"
                   " %.1f instr. N64 por instr. PS1 (simulado)\n",
                   dr->stat_compiled, dr->stat_invalidated, dr->stat_flushes, dr->stat_interp_blocks,
                   dr->stat_idle, (unsigned long long)dr->stat_entries, dr->code_used / 1024,
                   cpu.instr_count ? (double)sim_insns / (double)cpu.instr_count : 0.0);
    }
    tty_buf[0][tty_len[0]] = tty_buf[1][tty_len[1]] = 0;
    printf("--- TTY intérprete ---\n%s\n--- TTY dynarec ---\n%s\n", tty_buf[0], tty_buf[1]);
    printf("GP0: intérprete %u, dynarec %u\n", gp0[0], gp0[1]);
    printf("VRAM: intérprete %08X, dynarec %08X\n", vsum[0], vsum[1]);
    /* Se compara en un punto (100 M ciclos, intro) donde la imagen no depende
     * del instante exacto de las interrupciones: más adelante el menú anima
     * colores según el tiempo y ambos motores pueden detenerse en cuadros
     * distintos. */
    int bad = strcmp(tty_buf[0], tty_buf[1]) != 0 || vsum[0] != vsum[1];
    printf("BIOS: %s\n", bad ? "FALLA (salida distinta)" : "OK (misma salida)");
    free(bios); free(exe);
    return bad;
}

int main(int argc, char **argv)
{
    if (!psx_bus_init(&bus)) return 1;
    psx_cpu_init(&cpu, &bus);

    int bad = fixed_cases();
    int dbad = differential(argc > 3 ? atoi(argv[3]) : 3000);
    printf("Diferencial: %s\n", dbad ? "FALLA" : "OK (programas aleatorios idénticos)");
    bad += dbad;
    if (argc > 1) bad += bios_test(argv[1], argc > 2 && strcmp(argv[2], "-") ? argv[2] : NULL,
                                getenv("DR_MCYC") ? (uint32_t)atoi(getenv("DR_MCYC")) : 100);
    return bad ? 1 : 0;
}
