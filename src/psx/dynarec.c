/*
 * dynarec.c - Recompilador dinámico R3000A -> VR4300.
 *
 * Convenciones del código generado (ABI o64 de libdragon):
 *   s0 = puntero al psx_cpu_t      s2 = base de la RAM PS1 en el host
 *   s1 = condición / destino de salto   s3 = tabla de páginas con código
 *   t0..t3, t9, a0..a3, v0 = temporales
 * Cada bloque es una función C: void bloque(psx_cpu_t *cpu).
 * Al salir deja cpu->pc con la siguiente dirección PS1.
 *
 * Delay de carga: si la instrucción que sigue a una carga lee el registro
 * cargado, el valor se guarda en cpu->dr_tmp y se escribe DESPUÉS de esa
 * instrucción, como en el hardware real.
 */
#include "dynarec.h"
#include "endian.h"
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

#ifdef N64
#include <libdragon.h>
#endif

/* ---------------------------------------------------------------- */
/* Registros del host                                               */
enum {
    ZERO = 0, AT = 1, V0 = 2, A0 = 4, A1 = 5, A2 = 6, A3 = 7,
    T0 = 8, T1 = 9, T2 = 10, T3 = 11, S0 = 16, S1 = 17, S2 = 18, S3 = 19,
    T9 = 25, SP = 29, RA = 31
};

#define OFF_R(i)   ((int)(offsetof(psx_cpu_t, r) + 4 * (i)))
#define OFF_HI     ((int)offsetof(psx_cpu_t, hi))
#define OFF_LO     ((int)offsetof(psx_cpu_t, lo))
#define OFF_PC     ((int)offsetof(psx_cpu_t, pc))
#define OFF_TMP    ((int)offsetof(psx_cpu_t, dr_tmp))
#define OFF_TMP2   ((int)offsetof(psx_cpu_t, dr_tmp2))
#define OFF_DISCARD ((int)offsetof(psx_cpu_t, dr_discard))
#define OFF_EXC    ((int)offsetof(psx_cpu_t, dr_exc))
#define OFF_SR     ((int)(offsetof(psx_cpu_t, cop0) + 4 * COP0_SR))

/* Codificación MIPS */
#define ENC_R(fn, rs, rt, rd, sa) ((uint32_t)(((rs) << 21) | ((rt) << 16) | ((rd) << 11) | ((sa) << 6) | (fn)))
#define ENC_I(op, rs, rt, imm)    ((uint32_t)(((uint32_t)(op) << 26) | ((rs) << 21) | ((rt) << 16) | ((uint32_t)(imm) & 0xFFFF)))

enum { OP_REGIMM = 1, OP_BEQ = 4, OP_BNE = 5, OP_BLEZ = 6, OP_BGTZ = 7, OP_ADDIU = 9,
       OP_SLTI = 10, OP_SLTIU = 11, OP_ANDI = 12, OP_ORI = 13, OP_XORI = 14, OP_LUI = 15,
       OP_LB = 32, OP_LH = 33, OP_LW = 35, OP_LBU = 36, OP_LHU = 37,
       OP_SB = 40, OP_SH = 41, OP_SW = 43, OP_LD = 55, OP_SD = 63 };
enum { FN_SLL = 0, FN_SRL = 2, FN_SRA = 3, FN_SLLV = 4, FN_SRLV = 6, FN_SRAV = 7,
       FN_JR = 8, FN_JALR = 9, FN_MFHI = 16, FN_MFLO = 18, FN_MULT = 24, FN_MULTU = 25,
       FN_ADDU = 33, FN_SUBU = 35, FN_AND = 36, FN_OR = 37, FN_XOR = 38, FN_NOR = 39,
       FN_SLT = 42, FN_SLTU = 43 };

#define MAX_PATCH 512

typedef struct {
    dr_t *dr;
    uint32_t *buf;
    uint32_t n, cap;
    bool overflow;
    uint32_t exc_patch[MAX_PATCH];
    uint32_t nexc;
} emit_t;

static inline void E(emit_t *e, uint32_t w)
{
    if (e->n < e->cap) e->buf[e->n++] = w;
    else e->overflow = true;
}

static void e_li(emit_t *e, int reg, uint32_t v)
{
    int32_t sv = (int32_t)v;
    if (sv >= -32768 && sv <= 32767) {
        E(e, ENC_I(OP_ADDIU, ZERO, reg, v));
    } else {
        E(e, ENC_I(OP_LUI, 0, reg, v >> 16));
        if (v & 0xFFFF) E(e, ENC_I(OP_ORI, reg, reg, v & 0xFFFF));
    }
}

static inline void e_move(emit_t *e, int dst, int src) { E(e, ENC_R(FN_OR, src, ZERO, dst, 0)); }
static inline void e_nop(emit_t *e) { E(e, 0); }

/* Lee un registro PS1 en un registro del host. r0 -> $zero */
static int e_get(emit_t *e, uint32_t psxreg, int tmp)
{
    if (psxreg == 0) return ZERO;
    E(e, ENC_I(OP_LW, S0, tmp, OFF_R(psxreg)));
    return tmp;
}

static void e_set(emit_t *e, uint32_t psxreg, int host)
{
    if (psxreg == 0) return;
    E(e, ENC_I(OP_SW, S0, host, OFF_R(psxreg)));
}

/* Saltos hacia adelante con parche posterior */
static uint32_t e_fwd(emit_t *e, uint32_t word_without_offset)
{
    uint32_t at = e->n;
    E(e, word_without_offset);
    e_nop(e); /* delay slot */
    return at;
}

static void e_patch(emit_t *e, uint32_t at, uint32_t target)
{
    if (at >= e->n) return;
    int32_t off = (int32_t)target - (int32_t)(at + 1);
    e->buf[at] = (e->buf[at] & 0xFFFF0000u) | ((uint32_t)off & 0xFFFF);
}

static void e_call(emit_t *e, int helper)
{
    e_li(e, T9, e->dr->tgt.helper[helper]);
    E(e, ENC_R(FN_JALR, T9, 0, RA, 0));
    e_nop(e);
}

/* Tras un helper que puede provocar una excepción: si pasó, salir */
static void e_check_exc(emit_t *e)
{
    E(e, ENC_I(OP_LW, S0, T9, OFF_EXC));
    uint32_t at = e_fwd(e, ENC_I(OP_BNE, T9, ZERO, 0));
    if (e->nexc < MAX_PATCH) e->exc_patch[e->nexc++] = at;
    else e->overflow = true;
}

static void e_exit_exc(emit_t *e)
{
    uint32_t at = e_fwd(e, ENC_I(OP_BEQ, ZERO, ZERO, 0));
    if (e->nexc < MAX_PATCH) e->exc_patch[e->nexc++] = at;
    else e->overflow = true;
}

/* ---------------------------------------------------------------- */
/* Análisis de instrucciones PS1                                    */

static inline uint32_t f_op(uint32_t i) { return i >> 26; }
static inline uint32_t f_rs(uint32_t i) { return (i >> 21) & 31; }
static inline uint32_t f_rt(uint32_t i) { return (i >> 16) & 31; }
static inline uint32_t f_rd(uint32_t i) { return (i >> 11) & 31; }
static inline uint32_t f_sa(uint32_t i) { return (i >> 6) & 31; }
static inline uint32_t f_fn(uint32_t i) { return i & 63; }

static bool is_branch(uint32_t i)
{
    uint32_t op = f_op(i);
    if (op == 0) return f_fn(i) == 8 || f_fn(i) == 9;
    return op >= 1 && op <= 7;
}

static bool is_native_load(uint32_t i)
{
    uint32_t op = f_op(i);
    return op == 0x20 || op == 0x21 || op == 0x23 || op == 0x24 || op == 0x25;
}

static bool is_lwl_lwr(uint32_t i) { return f_op(i) == 0x22 || f_op(i) == 0x26; }

/* Cargas con delay que se ejecutan con el intérprete */
static bool is_interp_load(uint32_t i)
{
    uint32_t op = f_op(i);
    if (op == 0x22 || op == 0x26) return true;
    if ((op == 0x10 || op == 0x12) && (f_rs(i) == 0 || f_rs(i) == 2)) return true;
    return false;
}

static uint32_t writes_reg(uint32_t i)
{
    uint32_t op = f_op(i);
    if (op == 0) {
        uint32_t fn = f_fn(i);
        if (fn == 8 || fn == 0xC || fn == 0xD || fn == 0x11 || fn == 0x13 ||
            (fn >= 0x18 && fn <= 0x1B)) return 0;
        return f_rd(i);
    }
    if (op == 1) return ((f_rt(i) & 0x1E) == 0x10) ? 31 : 0;
    if (op == 3) return 31;
    if (op >= 8 && op <= 15) return f_rt(i);
    if (op >= 0x20 && op <= 0x26) return f_rt(i);
    if ((op == 0x10 || op == 0x12) && (f_rs(i) == 0 || f_rs(i) == 2)) return f_rt(i);
    return 0;
}

/* Conservador: true si la instrucción PUEDE leer el registro r */
static bool reads_reg(uint32_t i, uint32_t r)
{
    if (r == 0) return false;
    uint32_t op = f_op(i);
    if (op == 0) {
        uint32_t fn = f_fn(i);
        if (fn <= 3) return f_rt(i) == r;
        if (fn == 0xC || fn == 0xD || fn == 0x10 || fn == 0x12) return false;
        return f_rs(i) == r || f_rt(i) == r;
    }
    if (op == 2 || op == 3 || op == 15) return false;
    if (op == 4 || op == 5) return f_rs(i) == r || f_rt(i) == r;
    if (op == 0x10 || op == 0x12) return f_rt(i) == r || f_rs(i) == r;
    if (op >= 0x28) return f_rs(i) == r || f_rt(i) == r;
    if (op == 0x22 || op == 0x26) return f_rs(i) == r || f_rt(i) == r;
    return f_rs(i) == r;
}

/* ---------------------------------------------------------------- */
/* Helpers llamados desde el código generado                        */

static inline uint32_t pcd_pc(uint32_t pcd) { return pcd & ~3u; }
static inline bool pcd_delay(uint32_t pcd) { return pcd & 1; }

static uint32_t h_load(psx_cpu_t *c, uint32_t addr, uint32_t pcd, int size, bool sign)
{
    if (addr & (uint32_t)(size - 1)) {
        c->cop0[COP0_BADVADDR] = addr;
        psx_cpu_raise(c, EXC_ADEL, pcd_pc(pcd), pcd_delay(pcd));
        c->dr_exc = 1;
        return 0;
    }
    switch (size) {
    case 1: { uint8_t v = psx_bus_read8(c->bus, addr); return sign ? (uint32_t)(int32_t)(int8_t)v : v; }
    case 2: { uint16_t v = psx_bus_read16(c->bus, addr); return sign ? (uint32_t)(int32_t)(int16_t)v : v; }
    default: return psx_bus_read32(c->bus, addr);
    }
}

static uint32_t h_lb (psx_cpu_t *c, uint32_t a, uint32_t p, uint32_t x) { (void)x; return h_load(c, a, p, 1, true); }
static uint32_t h_lbu(psx_cpu_t *c, uint32_t a, uint32_t p, uint32_t x) { (void)x; return h_load(c, a, p, 1, false); }
static uint32_t h_lh (psx_cpu_t *c, uint32_t a, uint32_t p, uint32_t x) { (void)x; return h_load(c, a, p, 2, true); }
static uint32_t h_lhu(psx_cpu_t *c, uint32_t a, uint32_t p, uint32_t x) { (void)x; return h_load(c, a, p, 2, false); }
static uint32_t h_lw (psx_cpu_t *c, uint32_t a, uint32_t p, uint32_t x) { (void)x; return h_load(c, a, p, 4, false); }

static uint32_t h_store(psx_cpu_t *c, uint32_t addr, uint32_t v, uint32_t pcd, int size)
{
    if (addr & (uint32_t)(size - 1)) {
        c->cop0[COP0_BADVADDR] = addr;
        psx_cpu_raise(c, EXC_ADES, pcd_pc(pcd), pcd_delay(pcd));
        c->dr_exc = 1;
        return 0;
    }
    if (c->cop0[COP0_SR] & (1u << 16)) return 0; /* caché aislada */
    switch (size) {
    case 1: psx_bus_write8(c->bus, addr, (uint8_t)v); break;
    case 2: psx_bus_write16(c->bus, addr, (uint16_t)v); break;
    default: psx_bus_write32(c->bus, addr, v); break;
    }
    return 0;
}

static uint32_t h_sb(psx_cpu_t *c, uint32_t a, uint32_t v, uint32_t p) { return h_store(c, a, v, p, 1); }
static uint32_t h_sh(psx_cpu_t *c, uint32_t a, uint32_t v, uint32_t p) { return h_store(c, a, v, p, 2); }
static uint32_t h_sw(psx_cpu_t *c, uint32_t a, uint32_t v, uint32_t p) { return h_store(c, a, v, p, 4); }

static uint32_t h_interp(psx_cpu_t *c, uint32_t ins, uint32_t pcd, uint32_t x)
{
    (void)x;
    uint32_t before = c->exc_count;
    psx_cpu_exec_one(c, ins, pcd_pc(pcd), pcd_delay(pcd));
    if (c->exc_count != before) c->dr_exc = 1;
    return 0;
}

static uint32_t h_div(psx_cpu_t *c, uint32_t s, uint32_t t, uint32_t x)
{
    (void)x;
    int32_t n = (int32_t)s, d = (int32_t)t;
    if (d == 0) { c->hi = s; c->lo = (n >= 0) ? 0xFFFFFFFFu : 1u; }
    else if (s == 0x80000000u && d == -1) { c->hi = 0; c->lo = 0x80000000u; }
    else { c->lo = (uint32_t)(n / d); c->hi = (uint32_t)(n % d); }
    return 0;
}

static uint32_t h_divu(psx_cpu_t *c, uint32_t s, uint32_t t, uint32_t x)
{
    (void)x;
    if (t == 0) { c->hi = s; c->lo = 0xFFFFFFFFu; }
    else { c->lo = s / t; c->hi = s % t; }
    return 0;
}

static uint32_t h_ovf(psx_cpu_t *c, uint32_t pcd, uint32_t x, uint32_t y)
{
    (void)x; (void)y;
    psx_cpu_raise(c, EXC_OV, pcd_pc(pcd), pcd_delay(pcd));
    c->dr_exc = 1;
    return 0;
}

const dr_helper_fn dr_helpers[DRH_COUNT] = {
    [DRH_LB] = h_lb, [DRH_LBU] = h_lbu, [DRH_LH] = h_lh, [DRH_LHU] = h_lhu, [DRH_LW] = h_lw,
    [DRH_SB] = h_sb, [DRH_SH] = h_sh, [DRH_SW] = h_sw,
    [DRH_INTERP] = h_interp, [DRH_DIV] = h_div, [DRH_DIVU] = h_divu, [DRH_OVF] = h_ovf,
};

/* ---------------------------------------------------------------- */
/* Generación de instrucciones                                      */

/* Comprueba que t0 sea una dirección de RAM PS1 (KUSEG/KSEG0/KSEG1,
 * física < 8 MB). Si no, salta a 'slow' (se parchea después).
 * Deja en t1 el desplazamiento dentro de los 2 MB. Devuelve 2 parches. */
static void e_ram_check(emit_t *e, uint32_t *p1, uint32_t *p2)
{
    /* segmento: bits 0,4,5 de 0x31 = KUSEG(0), KSEG0(4), KSEG1(5) */
    E(e, ENC_R(FN_SRL, 0, T0, T1, 29));
    E(e, ENC_I(OP_ADDIU, ZERO, T2, 0x31));
    E(e, ENC_R(FN_SRLV, T1, T2, T2, 0));
    E(e, ENC_I(OP_ANDI, T2, T2, 1));
    *p1 = e_fwd(e, ENC_I(OP_BEQ, T2, ZERO, 0));
    /* rango: bits 23..28 en cero -> física < 8 MB */
    E(e, ENC_I(OP_LUI, 0, T1, 0x1F80));
    E(e, ENC_R(FN_AND, T0, T1, T1, 0));
    *p2 = e_fwd(e, ENC_I(OP_BNE, T1, ZERO, 0));
    /* desplazamiento: 21 bits bajos (espejos de 2 MB) */
    E(e, ENC_R(FN_SLL, 0, T0, T1, 11));
    E(e, ENC_R(FN_SRL, 0, T1, T1, 11));
}

static void e_load(emit_t *e, uint32_t ins, uint32_t pcd, int dest_off)
{
    uint32_t op = f_op(ins);
    int size = (op == 0x20 || op == 0x24) ? 1 : (op == 0x21 || op == 0x25) ? 2 : 4;
    int helper = op == 0x20 ? DRH_LB : op == 0x24 ? DRH_LBU : op == 0x21 ? DRH_LH :
                 op == 0x25 ? DRH_LHU : DRH_LW;
    uint32_t host_op = op == 0x20 ? OP_LB : op == 0x24 ? OP_LBU : op == 0x21 ? OP_LH :
                       op == 0x25 ? OP_LHU : OP_LW;

    int rs = e_get(e, f_rs(ins), T0);
    E(e, ENC_I(OP_ADDIU, rs, T0, ins & 0xFFFF));

    uint32_t pa = 0xFFFFFFFF, p1, p2;
    if (size > 1) {
        E(e, ENC_I(OP_ANDI, T0, T1, size - 1));
        pa = e_fwd(e, ENC_I(OP_BNE, T1, ZERO, 0));
    }
    e_ram_check(e, &p1, &p2);
    if (e->dr->big_endian && size < 4)
        E(e, ENC_I(OP_XORI, T1, T1, size == 1 ? 3 : 2));
    E(e, ENC_R(FN_ADDU, T1, S2, T1, 0));
    E(e, ENC_I(host_op, T1, T0, 0));
    uint32_t pdone = e_fwd(e, ENC_I(OP_BEQ, ZERO, ZERO, 0));

    uint32_t slow = e->n;
    if (pa != 0xFFFFFFFF) e_patch(e, pa, slow);
    e_patch(e, p1, slow);
    e_patch(e, p2, slow);
    e_move(e, A0, S0);
    e_move(e, A1, T0);
    e_li(e, A2, pcd);
    e_call(e, helper);
    e_check_exc(e);
    e_move(e, T0, V0);

    e_patch(e, pdone, e->n);
    E(e, ENC_I(OP_SW, S0, T0, dest_off));
}

static void e_store(emit_t *e, uint32_t ins, uint32_t pcd)
{
    uint32_t op = f_op(ins);
    int size = op == 0x28 ? 1 : op == 0x29 ? 2 : 4;
    int helper = op == 0x28 ? DRH_SB : op == 0x29 ? DRH_SH : DRH_SW;
    uint32_t host_op = op == 0x28 ? OP_SB : op == 0x29 ? OP_SH : OP_SW;

    int rs = e_get(e, f_rs(ins), T0);
    E(e, ENC_I(OP_ADDIU, rs, T0, ins & 0xFFFF));
    int rv = e_get(e, f_rt(ins), T3);

    uint32_t pa = 0xFFFFFFFF, p1, p2;
    if (size > 1) {
        E(e, ENC_I(OP_ANDI, T0, T1, size - 1));
        pa = e_fwd(e, ENC_I(OP_BNE, T1, ZERO, 0));
    }
    /* caché aislada (SR bit 16) -> camino lento */
    E(e, ENC_I(OP_LW, S0, T1, OFF_SR));
    E(e, ENC_I(OP_LUI, 0, T2, 1));
    E(e, ENC_R(FN_AND, T1, T2, T1, 0));
    uint32_t piso = e_fwd(e, ENC_I(OP_BNE, T1, ZERO, 0));
    e_ram_check(e, &p1, &p2);
    /* ¿hay código compilado en esa zona? -> camino lento (invalida) */
    E(e, ENC_R(FN_SRL, 0, T1, T2, PSX_CODE_PAGE_SHIFT));
    E(e, ENC_R(FN_ADDU, T2, S3, T2, 0));
    E(e, ENC_I(OP_LBU, T2, T2, 0));
    uint32_t pcode = e_fwd(e, ENC_I(OP_BNE, T2, ZERO, 0));
    if (e->dr->big_endian && size < 4)
        E(e, ENC_I(OP_XORI, T1, T1, size == 1 ? 3 : 2));
    E(e, ENC_R(FN_ADDU, T1, S2, T1, 0));
    E(e, ENC_I(host_op, T1, rv, 0));
    uint32_t pdone = e_fwd(e, ENC_I(OP_BEQ, ZERO, ZERO, 0));

    uint32_t slow = e->n;
    if (pa != 0xFFFFFFFF) e_patch(e, pa, slow);
    e_patch(e, piso, slow);
    e_patch(e, p1, slow);
    e_patch(e, p2, slow);
    e_patch(e, pcode, slow);
    e_move(e, A0, S0);
    e_move(e, A1, T0);
    e_move(e, A2, rv);
    e_li(e, A3, pcd);
    e_call(e, helper);
    e_check_exc(e);

    e_patch(e, pdone, e->n);
}

static void e_interp(emit_t *e, uint32_t ins, uint32_t pcd)
{
    e_move(e, A0, S0);
    e_li(e, A1, ins);
    e_li(e, A2, pcd);
    e_call(e, DRH_INTERP);
    e_check_exc(e);
}

/* Suma con detección de overflow (ADD/ADDI/SUB): a, b en registros host,
 * resultado en T0. sub=true -> a - b */
static void e_add_ovf(emit_t *e, int a, int b, bool sub, uint32_t pcd)
{
    /* resultado en V0 para no pisar los operandos (a puede ser T0) */
    E(e, ENC_R(sub ? FN_SUBU : FN_ADDU, a, b, V0, 0));
    if (sub) {
        E(e, ENC_R(FN_XOR, a, b, T2, 0));
        E(e, ENC_R(FN_XOR, a, V0, T3, 0));
    } else {
        E(e, ENC_R(FN_XOR, a, V0, T2, 0));
        E(e, ENC_R(FN_XOR, b, V0, T3, 0));
    }
    E(e, ENC_R(FN_AND, T2, T3, T2, 0));
    uint32_t pok = e_fwd(e, ENC_I(OP_REGIMM, T2, 1 /* BGEZ */, 0));
    e_move(e, A0, S0);
    e_li(e, A1, pcd);
    e_call(e, DRH_OVF);
    e_exit_exc(e);
    e_patch(e, pok, e->n);
    e_move(e, T0, V0);
}

typedef enum { CI_OK, CI_END } ci_t;

/* Compila una instrucción que NO es salto. dest_off_override >= 0 hace que
 * el resultado de una carga nativa vaya a dr_tmp (delay de carga). */
static ci_t compile_insn(emit_t *e, uint32_t ins, uint32_t pc, bool in_delay, int defer_off)
{
    uint32_t pcd = pc | (in_delay ? 1u : 0u);
    uint32_t op = f_op(ins), rs = f_rs(ins), rt = f_rt(ins), rd = f_rd(ins);
    uint32_t imm = ins & 0xFFFF;

    if (ins == 0) return CI_OK; /* NOP */

    switch (op) {
    case 0x00: {
        uint32_t fn = f_fn(ins);
        switch (fn) {
        case 0x00: case 0x02: case 0x03: { /* SLL SRL SRA */
            if (rd == 0) return CI_OK;
            int t = e_get(e, rt, T1);
            E(e, ENC_R(fn, 0, t, T0, f_sa(ins)));
            e_set(e, rd, T0);
            return CI_OK;
        }
        case 0x04: case 0x06: case 0x07: { /* SLLV SRLV SRAV */
            if (rd == 0) return CI_OK;
            int s = e_get(e, rs, T0), t = e_get(e, rt, T1);
            E(e, ENC_R(fn, s, t, T0, 0));
            e_set(e, rd, T0);
            return CI_OK;
        }
        case 0x10: case 0x12: /* MFHI MFLO */
            if (rd == 0) return CI_OK;
            E(e, ENC_I(OP_LW, S0, T0, fn == 0x10 ? OFF_HI : OFF_LO));
            e_set(e, rd, T0);
            return CI_OK;
        case 0x11: case 0x13: { /* MTHI MTLO */
            int s = e_get(e, rs, T0);
            E(e, ENC_I(OP_SW, S0, s, fn == 0x11 ? OFF_HI : OFF_LO));
            return CI_OK;
        }
        case 0x18: case 0x19: { /* MULT MULTU */
            int s = e_get(e, rs, T0), t = e_get(e, rt, T1);
            E(e, ENC_R(fn == 0x18 ? FN_MULT : FN_MULTU, s, t, 0, 0));
            E(e, ENC_R(FN_MFLO, 0, 0, T2, 0));
            E(e, ENC_R(FN_MFHI, 0, 0, T3, 0));
            E(e, ENC_I(OP_SW, S0, T2, OFF_LO));
            E(e, ENC_I(OP_SW, S0, T3, OFF_HI));
            return CI_OK;
        }
        case 0x1A: case 0x1B: { /* DIV DIVU */
            int s = e_get(e, rs, T0), t = e_get(e, rt, T1);
            e_move(e, A1, s);
            e_move(e, A2, t);
            e_move(e, A0, S0);
            e_call(e, fn == 0x1A ? DRH_DIV : DRH_DIVU);
            return CI_OK;
        }
        case 0x20: case 0x22: { /* ADD SUB */
            int s = e_get(e, rs, T0), t = e_get(e, rt, T1);
            e_add_ovf(e, s, t, fn == 0x22, pcd);
            e_set(e, rd, T0);
            return CI_OK;
        }
        case 0x21: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x2A: case 0x2B: {
            if (rd == 0) return CI_OK;
            int s = e_get(e, rs, T0), t = e_get(e, rt, T1);
            E(e, ENC_R(fn, s, t, T0, 0));
            e_set(e, rd, T0);
            return CI_OK;
        }
        default:
            e_interp(e, ins, pcd); /* SYSCALL, BREAK, inválidas */
            return CI_END;
        }
    }
    case 0x08: { /* ADDI */
        int s = e_get(e, rs, T0);
        e_li(e, T1, (uint32_t)(int32_t)(int16_t)imm);
        e_add_ovf(e, s, T1, false, pcd);
        e_set(e, rt, T0);
        return CI_OK;
    }
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: { /* ADDIU SLTI SLTIU ANDI ORI XORI */
        if (rt == 0) return CI_OK;
        int s = e_get(e, rs, T0);
        E(e, ENC_I(op, s, T0, imm));
        e_set(e, rt, T0);
        return CI_OK;
    }
    case 0x0F: /* LUI */
        if (rt == 0) return CI_OK;
        E(e, ENC_I(OP_LUI, 0, T0, imm));
        e_set(e, rt, T0);
        return CI_OK;
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: /* cargas */
        e_load(e, ins, pcd, defer_off ? defer_off : (rt ? OFF_R(rt) : OFF_TMP));
        return CI_OK;
    case 0x28: case 0x29: case 0x2B: /* escrituras */
        e_store(e, ins, pcd);
        return CI_OK;
    case 0x10: /* COP0 */
        e_interp(e, ins, pcd);
        /* MTC0 / RFE pueden habilitar interrupciones: terminar bloque */
        return (rs == 0x04 || rs == 0x10) ? CI_END : CI_OK;
    case 0x12: case 0x22: case 0x26: case 0x2A: case 0x2E: case 0x32: case 0x3A:
        e_interp(e, ins, pcd); /* GTE, LWL/LWR/SWL/SWR, LWC2/SWC2 */
        return CI_OK;
    default:
        e_interp(e, ins, pcd); /* COP1/COP3/inválidas: lanzan excepción */
        return CI_END;
    }
}

static void e_flush_deferred(emit_t *e, uint32_t reg, int slot_off)
{
    E(e, ENC_I(OP_LW, S0, T0, slot_off));
    E(e, ENC_I(OP_SW, S0, T0, OFF_R(reg)));
}

/* ---------------------------------------------------------------- */
/* Gestión de bloques                                               */

static void native_call(dr_t *dr, uint32_t addr)
{
    void (*fn)(psx_cpu_t *) = (void (*)(psx_cpu_t *))(uintptr_t)(intptr_t)(int32_t)addr;
    fn(dr->cpu);
}

static void dr_invalidate(void *user, uint32_t ram_off)
{
    dr_t *dr = user;
    uint32_t p = ram_off >> PSX_CODE_PAGE_SHIFT;
    int32_t idx = dr->page_head[p];
    while (idx >= 0) {
        dr_block_t *b = &dr->blocks[idx];
        int k = (b->page[0] == p) ? 0 : 1;
        int32_t next = b->page_next[k];
        if (b->pc != 0xFFFFFFFFu) {
            if (dr->hash[b->hash_slot] == idx) dr->hash[b->hash_slot] = -1;
            b->pc = 0xFFFFFFFFu;
            dr->stat_invalidated++;
        }
        idx = next;
    }
    dr->page_head[p] = -1;
    dr->code_page[p] = 0;
}

void dr_flush(dr_t *dr)
{
    for (uint32_t i = 0; i < DR_HASH_SIZE; i++) dr->hash[i] = -1;
    for (uint32_t i = 0; i < DR_NUM_PAGES; i++) dr->page_head[i] = -1;
    memset(dr->code_page, 0, sizeof(dr->code_page));
    dr->nblocks = 0;
    dr->code_used = 0;
    dr->flush_pending = false;
    dr->stat_flushes++;
}

bool dr_init(dr_t *dr, psx_cpu_t *cpu)
{
    memset(dr, 0, sizeof(*dr));
    dr->cpu = cpu;
    dr->bus = cpu->bus;
    dr->code = malloc(DR_CODE_SIZE);
    if (!dr->code) return false;
    dr->big_endian = PSX_HOST_BE;
    dr->call = native_call;

    dr->tgt.ram = (uint32_t)(uintptr_t)dr->bus->ram;
    dr->tgt.code_page = (uint32_t)(uintptr_t)dr->code_page;
    dr->tgt.code = (uint32_t)(uintptr_t)dr->code;
    for (int i = 0; i < DRH_COUNT; i++)
        dr->tgt.helper[i] = (uint32_t)(uintptr_t)dr_helpers[i];

    dr_flush(dr);
    dr->stat_flushes = 0;
    dr->bus->code_page = dr->code_page;
    dr->bus->invalidate = dr_invalidate;
    dr->bus->invalidate_user = dr;
    return true;
}

void dr_free(dr_t *dr)
{
    if (dr->bus) {
        dr->bus->code_page = NULL;
        dr->bus->invalidate = NULL;
    }
    free(dr->code);
    dr->code = NULL;
}

static inline uint32_t hash_pc(uint32_t pc) { return (pc >> 2) & (DR_HASH_SIZE - 1); }

static bool pc_compilable(uint32_t pc, bool *in_ram)
{
    uint32_t seg = pc >> 29;
    if (!(seg == 0 || seg == 4 || seg == 5)) return false;
    uint32_t pa = pc & 0x1FFFFFFFu;
    if (pa < 0x00800000u) { *in_ram = true; return true; }
    if (pa >= 0x1FC00000u && pa < 0x1FC80000u) { *in_ram = false; return true; }
    return false;
}

static void link_pages(dr_t *dr, int32_t idx, uint32_t pc, uint32_t ninsns)
{
    dr_block_t *b = &dr->blocks[idx];
    uint32_t start = (pc & 0x1FFFFF) >> PSX_CODE_PAGE_SHIFT;
    uint32_t end = ((pc & 0x1FFFFF) + ninsns * 4 - 1) >> PSX_CODE_PAGE_SHIFT;
    if (end >= DR_NUM_PAGES) end = DR_NUM_PAGES - 1;
    b->page[0] = (uint16_t)start;
    b->page[1] = (uint16_t)end;
    b->page_next[0] = dr->page_head[start];
    dr->page_head[start] = idx;
    dr->code_page[start] = 1;
    if (end != start) {
        b->page_next[1] = dr->page_head[end];
        dr->page_head[end] = idx;
        dr->code_page[end] = 1;
    } else {
        b->page_next[1] = -1;
    }
}

static dr_block_t *compile_block(dr_t *dr, uint32_t pc)
{
    if (dr->nblocks >= DR_MAX_BLOCKS || DR_CODE_SIZE - dr->code_used < 64 * 1024)
        dr_flush(dr);

    int32_t idx = (int32_t)dr->nblocks++;
    dr_block_t *b = &dr->blocks[idx];
    memset(b, 0, sizeof(*b));
    b->pc = pc;
    b->hash_slot = hash_pc(pc);
    b->page_next[0] = b->page_next[1] = -1;
    dr->hash[b->hash_slot] = idx;

    bool in_ram = false;
    if (!pc_compilable(pc, &in_ram)) {
        b->flags = DRB_INTERP;
        b->ninsns = 1;
        dr->stat_interp_blocks++;
        return b;
    }

    uint32_t limit = DR_MAX_INSNS + 1;
    emit_t em;
retry:
    memset(&em, 0, sizeof(em));
    em.dr = dr;
    em.buf = (uint32_t *)(dr->code + dr->code_used);
    em.cap = (DR_CODE_SIZE - dr->code_used) / 4;
    emit_t *e = &em;

    /* Prólogo */
    E(e, ENC_I(OP_ADDIU, SP, SP, (uint32_t)-96));
    E(e, ENC_I(OP_SD, SP, RA, 88));
    E(e, ENC_I(OP_SD, SP, S0, 80));
    E(e, ENC_I(OP_SD, SP, S1, 72));
    E(e, ENC_I(OP_SD, SP, S2, 64));
    E(e, ENC_I(OP_SD, SP, S3, 56));
    e_move(e, S0, A0);
    e_li(e, S2, dr->tgt.ram);
    e_li(e, S3, dr->tgt.code_page);

    uint32_t n = 0;
    uint32_t cur = pc;
    uint32_t deferred = 0;      /* registro con carga diferida pendiente */
    int deferred_slot = OFF_TMP;
    bool ended_by_branch = false;
    bool fail = false;

    bool backtrack = false;
    uint32_t backtrack_to = 0;
    while (!fail) {
        if (n >= limit) break;
        uint32_t ins = psx_bus_read32(dr->bus, cur);
        uint32_t next = psx_bus_read32(dr->bus, cur + 4);

        if (is_branch(ins)) {
            if (is_branch(next)) { fail = true; break; }
            uint32_t op = f_op(ins), rs = f_rs(ins), rt = f_rt(ins);
            uint32_t target = 0;
            bool dynamic = false, cond = false;
            uint32_t link_reg = 0;
            int32_t off = (int32_t)(int16_t)(ins & 0xFFFF) * 4;

            if (op == 0) {                    /* JR / JALR */
                int s = e_get(e, rs, T0);
                e_move(e, S1, s);
                dynamic = true;
                if (f_fn(ins) == 9) link_reg = f_rd(ins);
            } else if (op == 2 || op == 3) {  /* J / JAL */
                target = ((cur + 4) & 0xF0000000u) | ((ins & 0x3FFFFFF) << 2);
                if (op == 3) link_reg = 31;
            } else {
                target = cur + 4 + (uint32_t)off;
                cond = true;
                int s = e_get(e, rs, T0);
                switch (op) {
                case 4: case 5: {
                    int t = e_get(e, rt, T1);
                    E(e, ENC_R(FN_XOR, s, t, S1, 0));
                    if (op == 4) E(e, ENC_I(OP_SLTIU, S1, S1, 1));
                    else E(e, ENC_R(FN_SLTU, ZERO, S1, S1, 0));
                    break;
                }
                case 6: E(e, ENC_I(OP_SLTI, s, S1, 1)); break;          /* BLEZ: s < 1 */
                case 7: E(e, ENC_R(FN_SLT, ZERO, s, S1, 0)); break;      /* BGTZ: 0 < s */
                case 1:
                    E(e, ENC_R(FN_SLT, s, ZERO, S1, 0));                 /* s < 0 */
                    if (rt & 1) E(e, ENC_I(OP_XORI, S1, S1, 1));         /* BGEZ */
                    if ((rt & 0x1E) == 0x10) link_reg = 31;
                    break;
                }
            }
            if (link_reg) {
                e_li(e, T0, cur + 8);
                e_set(e, link_reg, T0);
            }
            if (deferred && deferred != link_reg)
                e_flush_deferred(e, deferred, deferred_slot);
            deferred = 0;

            /* delay slot (sus cargas se escriben de inmediato) */
            ci_t r = compile_insn(e, next, cur + 4, true, 0);
            (void)r;

            if (dynamic) {
                E(e, ENC_I(OP_SW, S0, S1, OFF_PC));
            } else if (cond) {
                e_li(e, T0, target);
                uint32_t pt = e_fwd(e, ENC_I(OP_BNE, S1, ZERO, 0));
                e_li(e, T0, cur + 8);
                e_patch(e, pt, e->n);
                E(e, ENC_I(OP_SW, S0, T0, OFF_PC));
            } else {
                e_li(e, T0, target);
                E(e, ENC_I(OP_SW, S0, T0, OFF_PC));
            }
            n += 2;
            ended_by_branch = true;
            break;
        }

        /* Cargas del intérprete con dependencias de delay que no se pueden
         * reproducir en línea: el bloque termina y se interpretan */
        uint32_t wi = writes_reg(ins);
        if (is_interp_load(ins) && wi &&
            ((reads_reg(next, wi) && !(is_lwl_lwr(ins) && is_lwl_lwr(next))) ||
             (writes_reg(next) == wi && (is_native_load(next) || is_interp_load(next)) &&
              !(is_lwl_lwr(ins) && is_lwl_lwr(next))))) {
            fail = true;
            /* si la instrucción anterior es una carga relacionada, también
             * debe interpretarse: recompilar el bloque más corto */
            uint32_t back = 0;
            for (uint32_t j = 1; j <= n; j++) {
                uint32_t pj = psx_bus_read32(dr->bus, cur - 4 * j);
                uint32_t wj = writes_reg(pj);
                bool related = (is_native_load(pj) || is_interp_load(pj)) && wj &&
                               (wj == wi || (j == 1 && wj == f_rs(ins)));
                if (!related) break;
                back = j;
            }
            if (back) { backtrack = true; backtrack_to = n - back; }
            break;
        }

        /* Carga seguida de otra carga al mismo registro: en el R3000A la
         * segunda anula a la primera (su valor nunca llega al registro). */
        bool discard = is_native_load(ins) && f_rt(ins) != 0 &&
                       (is_native_load(next) || is_interp_load(next)) &&
                       writes_reg(next) == f_rt(ins) && !is_lwl_lwr(next);
        bool defer = !discard && is_native_load(ins) && f_rt(ins) != 0 &&
                     reads_reg(next, f_rt(ins)) && !is_lwl_lwr(next);
        /* LWL/LWR que usan el registro recién cargado como base Y como
         * destino: caso imposible de reproducir en línea, se interpreta */
        if (is_native_load(ins) && is_lwl_lwr(next) && f_rt(ins) != 0 &&
            f_rs(next) == f_rt(ins)) {
            if (f_rt(next) == f_rt(ins)) { fail = true; break; }
            defer = true;
        }

        uint32_t prev_deferred = deferred;
        int prev_slot = deferred_slot;
        int my_slot = (prev_slot == OFF_TMP) ? OFF_TMP2 : OFF_TMP;  /* alternar */
        ci_t r = compile_insn(e, ins, cur, false, discard ? OFF_DISCARD : defer ? my_slot : 0);
        if (prev_deferred && writes_reg(ins) != prev_deferred)
            e_flush_deferred(e, prev_deferred, prev_slot);
        deferred = defer ? f_rt(ins) : 0;
        if (defer) deferred_slot = my_slot;

        n++;
        cur += 4;
        if (r == CI_END) break;
        if (n >= DR_MAX_INSNS && !deferred) break;
        if (in_ram && ((cur & 0x1FFFFF) == 0)) break; /* fin de la RAM */
    }

    if (backtrack) {
        limit = backtrack_to;
        n = 0; cur = pc; deferred = 0; fail = false; ended_by_branch = false;
        if (limit == 0) { fail = true; }
        else goto retry;
    }

    if (fail && n == 0) {
        b->flags = DRB_INTERP;
        b->ninsns = 1;
        dr->stat_interp_blocks++;
        return b;
    }

    if (!ended_by_branch) {
        if (deferred) e_flush_deferred(e, deferred, deferred_slot);
        e_li(e, T0, pc + n * 4);
        E(e, ENC_I(OP_SW, S0, T0, OFF_PC));
    }

    /* Epílogo (también destino de las salidas por excepción) */
    uint32_t epi = e->n;
    for (uint32_t i = 0; i < e->nexc; i++) e_patch(e, e->exc_patch[i], epi);
    E(e, ENC_I(OP_LD, SP, RA, 88));
    E(e, ENC_I(OP_LD, SP, S0, 80));
    E(e, ENC_I(OP_LD, SP, S1, 72));
    E(e, ENC_I(OP_LD, SP, S2, 64));
    E(e, ENC_I(OP_LD, SP, S3, 56));
    E(e, ENC_R(FN_JR, RA, 0, 0, 0));
    E(e, ENC_I(OP_ADDIU, SP, SP, 96));

    if (e->overflow) {
        dr->flush_pending = true;
        b->flags = DRB_INTERP;
        b->ninsns = 1;
        return b;
    }

    b->code_off = dr->code_used;
    b->ninsns = (uint16_t)n;
    dr->code_used += e->n * 4;
    if (in_ram) {
        b->flags = DRB_RAM;
        link_pages(dr, idx, pc, n);
    }

#ifdef N64
    data_cache_hit_writeback(e->buf, e->n * 4);
    inst_cache_hit_invalidate(e->buf, e->n * 4);
#endif
    dr->stat_compiled++;
    return b;
}

/* Interpreta un bloque básico (hasta terminar un delay slot) */
static uint32_t interp_block(psx_cpu_t *c)
{
    c->branch = false;
    c->delay_slot = false;
    c->ld_reg = 0;
    c->dl_reg = 0;
    c->check_hooks = false;
    c->next_pc = c->pc + 4;
    uint32_t exc0 = c->exc_count;
    uint32_t n = 0;
    do {
        psx_cpu_step(c);
        n++;
    } while (n < DR_MAX_INSNS && !c->delay_slot && c->exc_count == exc0);
    if (c->ld_reg) { c->r[c->ld_reg] = c->ld_val; c->ld_reg = 0; }
    c->r[0] = 0;
    c->branch = false;
    c->delay_slot = false;
    c->check_hooks = false;
    return n;
}

void dr_run(dr_t *dr, uint32_t cycles)
{
    psx_cpu_t *c = dr->cpu;
    uint32_t done = 0, pending = 0;

    while (done < cycles) {
        if (dr->flush_pending) dr_flush(dr);

        psx_cpu_check_irq(c);
        uint32_t pc = c->pc;

        if (pc & 3) {
            c->cop0[COP0_BADVADDR] = pc;
            psx_cpu_raise(c, EXC_ADEL, pc, false);
            continue;
        }

        uint32_t pa = pc & 0x1FFFFFFFu;
        if (pa == 0xA0 || pa == 0xB0 || pa == 0x30000) {
            psx_cpu_hooks(c);
            if (c->pc != pc) continue;
        }

        int32_t idx = dr->hash[hash_pc(pc)];
        dr_block_t *b = (idx >= 0 && dr->blocks[idx].pc == pc) ? &dr->blocks[idx]
                                                                : compile_block(dr, pc);
        uint32_t n;
        if (b->flags & DRB_INTERP) {
            n = interp_block(c);
        } else {
            c->dr_exc = 0;
            dr->call(dr, dr->tgt.code + b->code_off);
            c->dr_exc = 0;
            n = b->ninsns;
            c->instr_count += n;
            dr->stat_block_runs++;
        }
        c->next_pc = c->pc + 4;

        uint32_t cyc = n * 2;
        done += cyc;
        pending += cyc;
        if (pending >= 128) {
            psx_bus_tick(dr->bus, pending);
            pending = 0;
        }
    }
    if (pending) psx_bus_tick(dr->bus, pending);
}
