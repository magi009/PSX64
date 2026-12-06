/*
 * cpu_tests.c - Pruebas unitarias del CPU y del bus, en el PC (gcc/clang).
 *   make -f Makefile.host test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/psx/cpu.h"
#include "../src/psx/bus.h"

static int fails, passes;

#define CHECK(name, got, exp) do { \
    uint32_t g_ = (uint32_t)(got), e_ = (uint32_t)(exp); \
    if (g_ != e_) { printf("FALLA %-38s obtenido=%08X esperado=%08X\n", name, g_, e_); fails++; } \
    else passes++; } while (0)

/* Mini ensamblador MIPS */
#define R(fn, rs, rt, rd, sh) (((rs) << 21) | ((rt) << 16) | ((rd) << 11) | ((sh) << 6) | (fn))
#define I(op, rs, rt, imm)    (((uint32_t)(op) << 26) | ((rs) << 21) | ((rt) << 16) | ((imm) & 0xFFFF))
#define NOP        0u
#define ADDIU(t,s,i) I(0x09, s, t, i)
#define ORI(t,s,i)   I(0x0D, s, t, i)
#define LUI(t,i)     I(0x0F, 0, t, i)
#define LW(t,o,b)    I(0x23, b, t, o)
#define LBU(t,o,b)   I(0x24, b, t, o)
#define LHU(t,o,b)   I(0x25, b, t, o)
#define LB(t,o,b)    I(0x20, b, t, o)
#define LWL(t,o,b)   I(0x22, b, t, o)
#define LWR(t,o,b)   I(0x26, b, t, o)
#define SW(t,o,b)    I(0x2B, b, t, o)
#define SWL(t,o,b)   I(0x2A, b, t, o)
#define SWR(t,o,b)   I(0x2E, b, t, o)
#define BEQ(s,t,o)   I(0x04, s, t, o)
#define BGEZAL(s,o)  I(0x01, s, 0x11, o)
#define ADDU(d,s,t)  R(0x21, s, t, d, 0)
#define ADD(d,s,t)   R(0x20, s, t, d, 0)
#define MULT(s,t)    R(0x18, s, t, 0, 0)
#define DIV(s,t)     R(0x1A, s, t, 0, 0)
#define MFLO(d)      R(0x12, 0, 0, d, 0)
#define MFHI(d)      R(0x10, 0, 0, d, 0)
#define SYSCALL      0x0000000Cu
#define MTC0(t,d)    ((0x10u << 26) | (4u << 21) | ((t) << 16) | ((d) << 11))
#define MFC0(t,d)    ((0x10u << 26) | (0u << 21) | ((t) << 16) | ((d) << 11))

static psx_bus_t bus;
static psx_cpu_t cpu;

static void load_prog(const uint32_t *p, int n)
{
    psx_bus_reset(&bus);
    psx_cpu_reset(&cpu);
    for (int i = 0; i < n; i++)
        psx_bus_write32(&bus, 0x80001000u + i * 4, p[i]);
    cpu.pc = 0x80001000u;
    cpu.next_pc = cpu.pc + 4;
}

static void run(int steps) { while (steps--) psx_cpu_step(&cpu); }

static void t_basic(void)
{
    uint32_t p[] = { LUI(1, 0x1234), ORI(1, 1, 0x5678), ADDIU(2, 0, -1), ADDU(3, 1, 2) };
    load_prog(p, 4); run(4);
    CHECK("LUI+ORI", cpu.r[1], 0x12345678);
    CHECK("ADDIU negativo", cpu.r[2], 0xFFFFFFFF);
    CHECK("ADDU", cpu.r[3], 0x12345677);
}

static void t_load_delay(void)
{
    uint32_t p[] = {
        LUI(4, 0x8000), ADDIU(5, 0, 77), SW(5, 0x2000, 4),
        ADDIU(2, 0, 1),         /* r2 = 1 */
        LW(2, 0x2000, 4),       /* r2 <- 77 (con delay) */
        ADDU(3, 2, 0),          /* ve r2 viejo = 1 */
        ADDU(6, 2, 0),          /* ve r2 nuevo = 77 */
    };
    load_prog(p, 7); run(7);
    CHECK("delay de carga: valor viejo", cpu.r[3], 1);
    CHECK("delay de carga: valor nuevo", cpu.r[6], 77);

    uint32_t q[] = {
        LUI(4, 0x8000), ADDIU(5, 0, 77), SW(5, 0x2000, 4),
        LW(2, 0x2000, 4), ADDIU(2, 0, 5), NOP
    };
    load_prog(q, 6); run(6);
    CHECK("escritura en delay cancela carga", cpu.r[2], 5);
}

static void t_branch_delay(void)
{
    uint32_t p[] = {
        BEQ(0, 0, 2),          /* salta a +3 instrucciones */
        ADDIU(1, 0, 11),       /* delay slot: se ejecuta */
        ADDIU(2, 0, 22),       /* se salta */
        ADDIU(3, 0, 33),       /* destino */
    };
    load_prog(p, 4); run(3);
    CHECK("delay slot ejecutado", cpu.r[1], 11);
    CHECK("instrucción saltada", cpu.r[2], 0);
    CHECK("destino del salto", cpu.r[3], 33);
}

static void t_endian(void)
{
    uint32_t p[] = {
        LUI(4, 0x8000), LUI(5, 0x1122), ORI(5, 5, 0x3344), SW(5, 0x2000, 4),
        LBU(1, 0x2000, 4), LBU(2, 0x2003, 4), LHU(3, 0x2002, 4), LB(6, 0x2003, 4), NOP
    };
    load_prog(p, 9); run(9);
    CHECK("LBU byte bajo (little-endian)", cpu.r[1], 0x44);
    CHECK("LBU byte alto", cpu.r[2], 0x11);
    CHECK("LHU media palabra alta", cpu.r[3], 0x1122);
    CHECK("LB con signo", cpu.r[6], 0x11);
}

static void t_unaligned(void)
{
    /* bytes 11 22 33 44 55 66 77 88 en 0x80002000 */
    psx_bus_reset(&bus);
    uint32_t p[] = {
        LUI(4, 0x8000),
        LWR(2, 0x2001, 4), LWL(2, 0x2004, 4), NOP,   /* palabra en +1 */
        ADDIU(7, 0, 0),
        LUI(8, 0xAABB), ORI(8, 8, 0xCCDD),
        SWR(8, 0x2009, 4), SWL(8, 0x200C, 4),         /* escritura en +9 */
        LW(9, 0x2008, 4), LW(10, 0x200C, 4), NOP
    };
    load_prog(p, 12);
    psx_bus_write32(&bus, 0x80002000u, 0x44332211u);
    psx_bus_write32(&bus, 0x80002004u, 0x88776655u);
    psx_bus_write32(&bus, 0x80002008u, 0x00000000u);
    psx_bus_write32(&bus, 0x8000200Cu, 0x00000000u);
    run(12);
    CHECK("LWR+LWL desalineado", cpu.r[2], 0x55443322);
    CHECK("SWR+SWL palabra baja", cpu.r[9], 0xBBCCDD00);
    CHECK("SWR+SWL palabra alta", cpu.r[10], 0x000000AA);
}

static void t_muldiv(void)
{
    uint32_t p[] = {
        ADDIU(1, 0, -3), ADDIU(2, 0, 7), MULT(1, 2), MFLO(3), MFHI(4),
        DIV(2, 0), MFLO(5), MFHI(6),
        DIV(1, 2), MFLO(7), MFHI(8)
    };
    load_prog(p, 11); run(11);
    CHECK("MULT lo", cpu.r[3], (uint32_t)-21);
    CHECK("MULT hi", cpu.r[4], 0xFFFFFFFF);
    CHECK("DIV /0 lo", cpu.r[5], 0xFFFFFFFF);
    CHECK("DIV /0 hi", cpu.r[6], 7);
    CHECK("DIV -3/7 lo", cpu.r[7], 0);
    CHECK("DIV -3/7 hi", cpu.r[8], (uint32_t)-3);
}

static void t_exceptions(void)
{
    uint32_t p[] = { NOP, SYSCALL, NOP };
    load_prog(p, 3); run(2);
    CHECK("SYSCALL: PC al vector BEV", cpu.pc, 0xBFC00180u);
    CHECK("SYSCALL: EPC", cpu.cop0[COP0_EPC], 0x80001004u);
    CHECK("SYSCALL: código en CAUSE", (cpu.cop0[COP0_CAUSE] >> 2) & 0x1F, EXC_SYSCALL);

    uint32_t q[] = { LUI(1, 0x7FFF), ORI(1, 1, 0xFFFF), ADDIU(2, 0, 1), ADDIU(3, 0, 9), ADD(3, 1, 2) };
    load_prog(q, 5); run(5);
    CHECK("ADD overflow: código", (cpu.cop0[COP0_CAUSE] >> 2) & 0x1F, EXC_OV);
    CHECK("ADD overflow: destino intacto", cpu.r[3], 9);

    uint32_t r[] = { BEQ(0, 0, 4), SYSCALL };
    load_prog(r, 2); run(2);
    CHECK("excepción en delay slot: bit BD", cpu.cop0[COP0_CAUSE] >> 31, 1);
    CHECK("excepción en delay slot: EPC=salto", cpu.cop0[COP0_EPC], 0x80001000u);

    uint32_t s[] = { LUI(4, 0x8000), LW(2, 0x2001, 4), NOP };
    load_prog(s, 3); run(2);
    CHECK("LW desalineado: AdEL", (cpu.cop0[COP0_CAUSE] >> 2) & 0x1F, EXC_ADEL);
    CHECK("LW desalineado: BadVaddr", cpu.cop0[COP0_BADVADDR], 0x80002001u);
}

static void t_link(void)
{
    uint32_t p[] = { BGEZAL(0, 3), NOP, NOP, NOP, NOP };
    load_prog(p, 5); run(2);
    CHECK("BGEZAL enlace", cpu.r[31], 0x80001008u);
    CHECK("BGEZAL destino", cpu.pc, 0x80001010u);
}

static void t_cop0(void)
{
    uint32_t p[] = { LUI(1, 0x0001), MTC0(1, 12), MFC0(2, 12), ADDU(3, 2, 0), ADDU(4, 2, 0),
                     LUI(5, 0x8000), ADDIU(6, 0, 99), SW(6, 0x2100, 5), MTC0(0, 12), NOP, LW(7, 0x2100, 5), NOP };
    load_prog(p, 12); run(12);
    CHECK("MFC0 con delay (viejo)", cpu.r[3], 0);
    CHECK("MFC0 con delay (nuevo)", cpu.r[4], 0x00010000);
    CHECK("caché aislada: SW no llega a RAM", cpu.r[7], 0);
}

static void t_dma_otc(void)
{
    psx_bus_reset(&bus);
    psx_bus_write32(&bus, 0x1F8010F0u, 0x08000000u);      /* DPCR: habilitar canal 6 */
    psx_bus_write32(&bus, 0x1F8010E0u, 0x00001010u);      /* MADR */
    psx_bus_write32(&bus, 0x1F8010E4u, 4);                /* 4 entradas */
    psx_bus_write32(&bus, 0x1F8010E8u, 0x11000002u);      /* iniciar */
    CHECK("OTC entrada 0x1010", psx_bus_read32(&bus, 0x00001010u), 0x0000100C);
    CHECK("OTC entrada 0x100C", psx_bus_read32(&bus, 0x0000100Cu), 0x00001008);
    CHECK("OTC fin de lista", psx_bus_read32(&bus, 0x00001004u), 0x00FFFFFF);
    CHECK("OTC canal terminado", psx_bus_read32(&bus, 0x1F8010E8u) & (1u << 24), 0);
}

static void t_irq(void)
{
    uint32_t p[] = { NOP, NOP, NOP };
    load_prog(p, 3);
    cpu.cop0[COP0_SR] = 0x00400401u;        /* BEV, IM2, IEc */
    psx_bus_write32(&bus, 0x1F801074u, 1);  /* I_MASK: VBLANK */
    psx_bus_irq(&bus, IRQ_VBLANK);
    run(1);
    CHECK("IRQ: salta al vector", cpu.pc, 0xBFC00180u);
    CHECK("IRQ: código INT", (cpu.cop0[COP0_CAUSE] >> 2) & 0x1F, EXC_INT);
    CHECK("IRQ: IE desactivado", cpu.cop0[COP0_SR] & 1, 0);
}

static void t_exe(void)
{
    static uint8_t exe[0x800 + 16];
    memset(exe, 0, sizeof(exe));
    memcpy(exe, "PS-X EXE", 8);
    exe[0x10] = 0x00; exe[0x11] = 0x00; exe[0x12] = 0x01; exe[0x13] = 0x80; /* pc 0x80010000 */
    exe[0x18] = 0x00; exe[0x19] = 0x00; exe[0x1A] = 0x01; exe[0x1B] = 0x80; /* dest */
    exe[0x1C] = 16;                                                         /* tamaño */
    exe[0x30] = 0xF0; exe[0x31] = 0xFF; exe[0x32] = 0x1F; exe[0x33] = 0x80; /* sp */
    uint32_t ins = ADDIU(2, 0, 0x55);
    exe[0x800] = ins & 0xFF; exe[0x801] = (ins >> 8) & 0xFF;
    exe[0x802] = (ins >> 16) & 0xFF; exe[0x803] = ins >> 24;
    psx_bus_reset(&bus); psx_cpu_reset(&cpu);
    CHECK("EXE válido", psx_cpu_load_exe(&cpu, exe, sizeof(exe)), 1);
    CHECK("EXE pc", cpu.pc, 0x80010000u);
    CHECK("EXE sp", cpu.r[29], 0x801FFFF0u);
    run(1);
    CHECK("EXE código ejecutado", cpu.r[2], 0x55);
}

int main(void)
{
    if (!psx_bus_init(&bus)) { puts("sin memoria"); return 1; }
    psx_cpu_init(&cpu, &bus);

    t_basic(); t_load_delay(); t_branch_delay(); t_endian(); t_unaligned();
    t_muldiv(); t_exceptions(); t_link(); t_cop0(); t_dma_otc(); t_irq(); t_exe();

    printf("\n%d pruebas correctas, %d fallas\n", passes, fails);
    psx_bus_free(&bus);
    return fails ? 1 : 0;
}
