/*
 * dynarec.c - Recompilador dinámico R3000A -> VR4300 (versión 2).
 *
 * Registros del host en el código generado (ABI o64 de libdragon):
 *   s0 = psx_cpu_t*          s2 = base de la RAM PS1     s3 = páginas con código
 *   s4 = presupuesto de ciclos restante                   s5/s6 = tablas rápidas
 *   s7 = &bus->irq_dirty     s1 = condición/destino de salto
 *   t4..t8, v1 = caché de registros PS1 dentro del bloque
 *   t0..t3, t9, a0..a3, v0 = temporales
 *
 * Flujo: C llama al trampolín (dr->enter) con el primer bloque y un
 * presupuesto de ciclos. Cada bloque descuenta sus ciclos al entrar; al
 * terminar salta al "despacho", que busca el siguiente bloque en la tabla
 * rápida y salta a él. Si no lo encuentra, si se acabó el presupuesto o si
 * hay una interrupción pendiente, vuelve a C.
 *
 * Delay de carga: si la instrucción que sigue a una carga lee el registro
 * cargado, el valor se guarda en cpu->dr_tmp y se escribe DESPUÉS de esa
 * instrucción, como en el hardware real. Dos cargas seguidas al mismo
 * registro: la primera se descarta, como en el R3000A.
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
    ZERO = 0, AT = 1, V0 = 2, V1 = 3, A0 = 4, A1 = 5, A2 = 6, A3 = 7,
    T0 = 8, T1 = 9, T2 = 10, T3 = 11, T4 = 12, T5 = 13, T6 = 14, T7 = 15,
    S0 = 16, S1 = 17, S2 = 18, S3 = 19, S4 = 20, S5 = 21, S6 = 22, S7 = 23,
    T8 = 24, T9 = 25, SP = 29, RA = 31
};

#define OFF_R(i)    ((int)(offsetof(psx_cpu_t, r) + 4 * (i)))
#define OFF_HI      ((int)offsetof(psx_cpu_t, hi))
#define OFF_LO      ((int)offsetof(psx_cpu_t, lo))
#define OFF_PC      ((int)offsetof(psx_cpu_t, pc))
#define OFF_TMP     ((int)offsetof(psx_cpu_t, dr_tmp))
#define OFF_TMP2    ((int)offsetof(psx_cpu_t, dr_tmp2))
#define OFF_DISCARD ((int)offsetof(psx_cpu_t, dr_discard))
#define OFF_EXC     ((int)offsetof(psx_cpu_t, dr_exc))
#define OFF_SR      ((int)(offsetof(psx_cpu_t, cop0) + 4 * COP0_SR))

#define ENC_R(fn, rs, rt, rd, sa) ((uint32_t)(((rs) << 21) | ((rt) << 16) | ((rd) << 11) | ((sa) << 6) | (fn)))
#define ENC_I(op, rs, rt, imm)    ((uint32_t)(((uint32_t)(op) << 26) | ((rs) << 21) | ((rt) << 16) | ((uint32_t)(imm) & 0xFFFF)))
#define ENC_J(addr)               ((uint32_t)((2u << 26) | (((addr) >> 2) & 0x3FFFFFF)))

enum { OP_REGIMM = 1, OP_BEQ = 4, OP_BNE = 5, OP_BLEZ = 6, OP_BGTZ = 7, OP_ADDIU = 9,
       OP_SLTI = 10, OP_SLTIU = 11, OP_ANDI = 12, OP_ORI = 13, OP_XORI = 14, OP_LUI = 15,
       OP_LB = 32, OP_LH = 33, OP_LW = 35, OP_LBU = 36, OP_LHU = 37,
       OP_SB = 40, OP_SH = 41, OP_SW = 43, OP_LD = 55, OP_SD = 63 };
enum { FN_SLL = 0, FN_SRL = 2, FN_SRA = 3, FN_SLLV = 4, FN_SRLV = 6, FN_SRAV = 7,
       FN_JR = 8, FN_JALR = 9, FN_MFHI = 16, FN_MFLO = 18, FN_MULT = 24, FN_MULTU = 25,
       FN_ADDU = 33, FN_SUBU = 35, FN_AND = 36, FN_OR = 37, FN_XOR = 38, FN_NOR = 39,
       FN_SLT = 42, FN_SLTU = 43 };
enum { RI_BLTZ = 0, RI_BGEZ = 1 };

/* ---------------------------------------------------------------- */
/* Emisor                                                           */

#define RC_N 6
static const int rc_hosts[RC_N] = { T4, T5, T6, T7, T8, V1 };

typedef struct {
    uint32_t psx;      /* 0 = libre */
    bool dirty, pinned;
    uint32_t stamp;
} rc_ent_t;

typedef struct { uint8_t host, psx; } rc_snap_t;

typedef struct {
    bool store;
    int helper;
    uint32_t pcd;
    int vreg;                 /* registro con el valor (escrituras) */
    uint32_t sites[6];
    int nsites;
    rc_snap_t dirty[RC_N];    /* a escribir antes de llamar */
    int ndirty;
    rc_snap_t cached[RC_N];   /* a recargar después */
    int ncached;
    uint32_t back;            /* dónde continuar */
} slow_t;

#define MAX_PATCH 512
#define MAX_SLOW  96

typedef struct {
    dr_t *dr;
    uint32_t *buf;
    uint32_t n, cap;
    bool overflow;
    uint32_t exc_patch[MAX_PATCH];
    uint32_t nexc;
    rc_ent_t rc[RC_N];
    uint32_t stamp;
    slow_t slow[MAX_SLOW];
    int nslow;
    struct { uint32_t at, target; } exits[4];
    int nexits;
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

static uint32_t e_fwd(emit_t *e, uint32_t word_without_offset)
{
    uint32_t at = e->n;
    E(e, word_without_offset);
    e_nop(e);
    return at;
}

static void e_patch(emit_t *e, uint32_t at, uint32_t target)
{
    if (at >= e->n) return;
    int32_t off = (int32_t)target - (int32_t)(at + 1);
    e->buf[at] = (e->buf[at] & 0xFFFF0000u) | ((uint32_t)off & 0xFFFF);
}

/* Salto absoluto a un stub del runtime (despacho/salida) */
static void e_jump_runtime(emit_t *e, uint32_t off)
{
    E(e, ENC_J(e->dr->tgt.code + off));
    e_nop(e);
}

static void e_call(emit_t *e, int helper)
{
    e_li(e, T9, e->dr->tgt.helper[helper]);
    E(e, ENC_R(FN_JALR, T9, 0, RA, 0));
    e_nop(e);
}

/* Salida estática hacia 'target': t0 = target; j despacho (enlazable) */
static void e_exit_to(emit_t *e, uint32_t target)
{
    e_li(e, T0, target);
    if (e->nexits < 4) {
        e->exits[e->nexits].at = e->n;
        e->exits[e->nexits].target = target;
        e->nexits++;
    }
    e_jump_runtime(e, e->dr->dispatch_off);
}

static void e_add_exc_patch(emit_t *e, uint32_t at)
{
    if (e->nexc < MAX_PATCH) e->exc_patch[e->nexc++] = at;
    else e->overflow = true;
}

static void e_check_exc(emit_t *e)
{
    E(e, ENC_I(OP_LW, S0, T9, OFF_EXC));
    e_add_exc_patch(e, e_fwd(e, ENC_I(OP_BNE, T9, ZERO, 0)));
}

/* ---------------------------------------------------------------- */
/* Caché de registros                                               */

static void rc_unpin(emit_t *e) { for (int i = 0; i < RC_N; i++) e->rc[i].pinned = false; }

static int rc_find(emit_t *e, uint32_t psx)
{
    for (int i = 0; i < RC_N; i++) if (e->rc[i].psx == psx) return i;
    return -1;
}

static int rc_alloc(emit_t *e)
{
    int best = -1;
    for (int i = 0; i < RC_N; i++) {
        if (e->rc[i].psx == 0) return i;
        if (!e->rc[i].pinned && (best < 0 || e->rc[i].stamp < e->rc[best].stamp)) best = i;
    }
    rc_ent_t *r = &e->rc[best];
    if (r->dirty) E(e, ENC_I(OP_SW, S0, rc_hosts[best], OFF_R(r->psx)));
    r->psx = 0;
    r->dirty = false;
    return best;
}

static int rc_read(emit_t *e, uint32_t psx)
{
    if (psx == 0) return ZERO;
    int i = rc_find(e, psx);
    if (i < 0) {
        i = rc_alloc(e);
        E(e, ENC_I(OP_LW, S0, rc_hosts[i], OFF_R(psx)));
        e->rc[i].psx = psx;
        e->rc[i].dirty = false;
    }
    e->rc[i].pinned = true;
    e->rc[i].stamp = ++e->stamp;
    return rc_hosts[i];
}

static int rc_write(emit_t *e, uint32_t psx)
{
    if (psx == 0) return T9; /* se descarta */
    int i = rc_find(e, psx);
    if (i < 0) {
        i = rc_alloc(e);
        e->rc[i].psx = psx;
    }
    e->rc[i].dirty = true;
    e->rc[i].pinned = true;
    e->rc[i].stamp = ++e->stamp;
    return rc_hosts[i];
}

/* Escribe en memoria los registros modificados (sin cambiar el estado) */
static void rc_emit_writeback(emit_t *e)
{
    for (int i = 0; i < RC_N; i++)
        if (e->rc[i].psx && e->rc[i].dirty)
            E(e, ENC_I(OP_SW, S0, rc_hosts[i], OFF_R(e->rc[i].psx)));
}

static void rc_flush(emit_t *e)
{
    rc_emit_writeback(e);
    for (int i = 0; i < RC_N; i++) e->rc[i].dirty = false;
}

static void rc_drop(emit_t *e)
{
    for (int i = 0; i < RC_N; i++) { e->rc[i].psx = 0; e->rc[i].dirty = false; }
}

/* Registra un camino lento: se emitirá al final del bloque */
static slow_t *slow_new(emit_t *e, bool store, int helper, uint32_t pcd, int vreg)
{
    if (e->nslow >= MAX_SLOW) { e->overflow = true; return &e->slow[0]; }
    slow_t *s = &e->slow[e->nslow++];
    memset(s, 0, sizeof(*s));
    s->store = store;
    s->helper = helper;
    s->pcd = pcd;
    s->vreg = vreg;
    for (int i = 0; i < RC_N; i++) {
        if (!e->rc[i].psx) continue;
        rc_snap_t sn = { (uint8_t)rc_hosts[i], (uint8_t)e->rc[i].psx };
        s->cached[s->ncached++] = sn;
        if (e->rc[i].dirty) s->dirty[s->ndirty++] = sn;
    }
    return s;
}

/* Salto al camino lento con una instrucción útil en el delay slot (debe
 * ser inofensiva si se toma el camino lento: sólo puede tocar t1/t2) */
static void slow_site_ds(emit_t *e, slow_t *s, uint32_t word, uint32_t ds)
{
    uint32_t at = e->n;
    E(e, word);
    E(e, ds);
    if (s->nsites < 6) s->sites[s->nsites++] = at;
    else e->overflow = true;
}

static void emit_slow_paths(emit_t *e)
{
    for (int k = 0; k < e->nslow; k++) {
        slow_t *s = &e->slow[k];
        uint32_t here = e->n;
        for (int j = 0; j < s->nsites; j++) e_patch(e, s->sites[j], here);
        for (int j = 0; j < s->ndirty; j++)
            E(e, ENC_I(OP_SW, S0, s->dirty[j].host, OFF_R(s->dirty[j].psx)));
        e_move(e, A0, S0);
        e_move(e, A1, T0);
        if (s->store) {
            e_move(e, A2, s->vreg);
            e_li(e, A3, s->pcd);
        } else {
            e_li(e, A2, s->pcd);
        }
        e_call(e, s->helper);
        e_check_exc(e);
        if (!s->store) e_move(e, T0, V0);
        for (int j = 0; j < s->ncached; j++)
            E(e, ENC_I(OP_LW, S0, s->cached[j].host, OFF_R(s->cached[j].psx)));
        uint32_t at = e_fwd(e, ENC_I(OP_BEQ, ZERO, ZERO, 0));
        e_patch(e, at, s->back);
    }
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

/* t0 = dirección PS1. Comprueba de una vez alineación y que sea RAM
 * (física < 8 MB en KUSEG/KSEG0/KSEG1: bits 30 y 28..23 en cero; el
 * espejo 0x2000_0000 de KUSEG no existe en la PS1 y se ignora).
 * Deja en t1 el desplazamiento dentro de los 2 MB. */
static void e_ram_check(emit_t *e, slow_t *s, int size)
{
    E(e, ENC_I(OP_LUI, 0, T1, 0x5F80));
    if (size > 1) E(e, ENC_I(OP_ORI, T1, T1, size - 1));
    E(e, ENC_R(FN_AND, T0, T1, T1, 0));
    slow_site_ds(e, s, ENC_I(OP_BNE, T1, ZERO, 0), ENC_R(FN_SLL, 0, T0, T1, 11));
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

    int rs = rc_read(e, f_rs(ins));
    E(e, ENC_I(OP_ADDIU, rs, T0, ins & 0xFFFF));
    slow_t *s = slow_new(e, false, helper, pcd, ZERO);
    e_ram_check(e, s, size);
    if (e->dr->big_endian && size < 4)
        E(e, ENC_I(OP_XORI, T1, T1, size == 1 ? 3 : 2));
    E(e, ENC_R(FN_ADDU, T1, S2, T1, 0));
    E(e, ENC_I(host_op, T1, T0, 0));
    s->back = e->n;
    if (dest_off) {
        E(e, ENC_I(OP_SW, S0, T0, dest_off));
    } else {
        int h = rc_write(e, f_rt(ins));
        e_move(e, h, T0);
    }
}

/* La caché aislada (SR.IsC) nunca está activa en código compilado:
 * dr_run interpreta mientras lo esté. */
static void e_store(emit_t *e, uint32_t ins, uint32_t pcd)
{
    uint32_t op = f_op(ins);
    int size = op == 0x28 ? 1 : op == 0x29 ? 2 : 4;
    int helper = op == 0x28 ? DRH_SB : op == 0x29 ? DRH_SH : DRH_SW;
    uint32_t host_op = op == 0x28 ? OP_SB : op == 0x29 ? OP_SH : OP_SW;

    int rs = rc_read(e, f_rs(ins));
    int rv = rc_read(e, f_rt(ins));
    E(e, ENC_I(OP_ADDIU, rs, T0, ins & 0xFFFF));
    slow_t *s = slow_new(e, true, helper, pcd, rv);
    e_ram_check(e, s, size);
    E(e, ENC_R(FN_SRL, 0, T1, T2, PSX_CODE_PAGE_SHIFT));   /* ¿hay código ahí? */
    if (e->dr->big_endian && size < 4)
        E(e, ENC_I(OP_XORI, T1, T1, size == 1 ? 3 : 2));
    E(e, ENC_R(FN_ADDU, T2, S3, T2, 0));
    E(e, ENC_I(OP_LBU, T2, T2, 0));
    slow_site_ds(e, s, ENC_I(OP_BNE, T2, ZERO, 0), ENC_R(FN_ADDU, T1, S2, T1, 0));
    E(e, ENC_I(host_op, T1, rv, 0));
    s->back = e->n;
}

static void e_interp(emit_t *e, uint32_t ins, uint32_t pcd)
{
    rc_flush(e);
    e_move(e, A0, S0);
    e_li(e, A1, ins);
    e_li(e, A2, pcd);
    e_call(e, DRH_INTERP);
    rc_drop(e);   /* el intérprete pudo cambiar cualquier registro */
    e_check_exc(e);
}

/* ADD/ADDI/SUB con detección de overflow. Resultado en V0 */
static void e_add_ovf(emit_t *e, int a, int b, bool sub, uint32_t pcd)
{
    E(e, ENC_R(sub ? FN_SUBU : FN_ADDU, a, b, V0, 0));
    if (sub) {
        E(e, ENC_R(FN_XOR, a, b, T2, 0));
        E(e, ENC_R(FN_XOR, a, V0, T3, 0));
    } else {
        E(e, ENC_R(FN_XOR, a, V0, T2, 0));
        E(e, ENC_R(FN_XOR, b, V0, T3, 0));
    }
    E(e, ENC_R(FN_AND, T2, T3, T2, 0));
    uint32_t pok = e_fwd(e, ENC_I(OP_REGIMM, T2, RI_BGEZ, 0));
    rc_emit_writeback(e);           /* camino raro: el estado del caché no cambia */
    e_move(e, A0, S0);
    e_li(e, A1, pcd);
    e_call(e, DRH_OVF);
    e_add_exc_patch(e, e_fwd(e, ENC_I(OP_BEQ, ZERO, ZERO, 0)));
    e_patch(e, pok, e->n);
}

typedef enum { CI_OK, CI_END } ci_t;

/* Compila una instrucción que no es salto. dest_off != 0: el resultado de
 * una carga nativa va a ese campo (delay de carga / carga anulada). */
static ci_t compile_insn(emit_t *e, uint32_t ins, uint32_t pc, bool in_delay, int dest_off)
{
    uint32_t pcd = pc | (in_delay ? 1u : 0u);
    uint32_t op = f_op(ins), rs = f_rs(ins), rt = f_rt(ins), rd = f_rd(ins);
    uint32_t imm = ins & 0xFFFF;

    rc_unpin(e);
    if (ins == 0) return CI_OK;

    switch (op) {
    case 0x00: {
        uint32_t fn = f_fn(ins);
        switch (fn) {
        case 0x00: case 0x02: case 0x03: {
            if (rd == 0) return CI_OK;
            int t = rc_read(e, rt);
            int d = rc_write(e, rd);
            E(e, ENC_R(fn, 0, t, d, f_sa(ins)));
            return CI_OK;
        }
        case 0x04: case 0x06: case 0x07: {
            if (rd == 0) return CI_OK;
            int s = rc_read(e, rs), t = rc_read(e, rt);
            int d = rc_write(e, rd);
            E(e, ENC_R(fn, s, t, d, 0));
            return CI_OK;
        }
        case 0x10: case 0x12: {
            if (rd == 0) return CI_OK;
            int d = rc_write(e, rd);
            E(e, ENC_I(OP_LW, S0, d, fn == 0x10 ? OFF_HI : OFF_LO));
            return CI_OK;
        }
        case 0x11: case 0x13: {
            int s = rc_read(e, rs);
            E(e, ENC_I(OP_SW, S0, s, fn == 0x11 ? OFF_HI : OFF_LO));
            return CI_OK;
        }
        case 0x18: case 0x19: {
            int s = rc_read(e, rs), t = rc_read(e, rt);
            E(e, ENC_R(fn == 0x18 ? FN_MULT : FN_MULTU, s, t, 0, 0));
            E(e, ENC_R(FN_MFLO, 0, 0, T2, 0));
            E(e, ENC_R(FN_MFHI, 0, 0, T3, 0));
            E(e, ENC_I(OP_SW, S0, T2, OFF_LO));
            E(e, ENC_I(OP_SW, S0, T3, OFF_HI));
            return CI_OK;
        }
        case 0x1A: case 0x1B: {
            int s = rc_read(e, rs), t = rc_read(e, rt);
            e_move(e, A1, s);
            e_move(e, A2, t);
            rc_flush(e);
            e_move(e, A0, S0);
            e_call(e, fn == 0x1A ? DRH_DIV : DRH_DIVU);
            rc_drop(e);
            return CI_OK;
        }
        case 0x20: case 0x22: {
            int s = rc_read(e, rs), t = rc_read(e, rt);
            e_add_ovf(e, s, t, fn == 0x22, pcd);
            if (rd) { int d = rc_write(e, rd); e_move(e, d, V0); }
            return CI_OK;
        }
        case 0x21: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x2A: case 0x2B: {
            if (rd == 0) return CI_OK;
            int s = rc_read(e, rs), t = rc_read(e, rt);
            int d = rc_write(e, rd);
            E(e, ENC_R(fn, s, t, d, 0));
            return CI_OK;
        }
        default:
            e_interp(e, ins, pcd);
            return CI_END;
        }
    }
    case 0x08: {
        int s = rc_read(e, rs);
        e_li(e, T1, (uint32_t)(int32_t)(int16_t)imm);
        e_add_ovf(e, s, T1, false, pcd);
        if (rt) { int d = rc_write(e, rt); e_move(e, d, V0); }
        return CI_OK;
    }
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: {
        if (rt == 0) return CI_OK;
        int s = rc_read(e, rs);
        int d = rc_write(e, rt);
        E(e, ENC_I(op, s, d, imm));
        return CI_OK;
    }
    case 0x0F: {
        if (rt == 0) return CI_OK;
        int d = rc_write(e, rt);
        E(e, ENC_I(OP_LUI, 0, d, imm));
        return CI_OK;
    }
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25:
        e_load(e, ins, pcd, dest_off ? dest_off : (rt ? 0 : OFF_DISCARD));
        return CI_OK;
    case 0x28: case 0x29: case 0x2B:
        e_store(e, ins, pcd);
        return CI_OK;
    case 0x10:
        e_interp(e, ins, pcd);
        return (rs == 0x04 || rs == 0x10) ? CI_END : CI_OK;
    case 0x12: case 0x22: case 0x26: case 0x2A: case 0x2E: case 0x32: case 0x3A:
        e_interp(e, ins, pcd);
        return CI_OK;
    default:
        e_interp(e, ins, pcd);
        return CI_END;
    }
}

static void e_flush_deferred(emit_t *e, uint32_t reg, int slot_off)
{
    rc_unpin(e);
    int h = rc_write(e, reg);
    E(e, ENC_I(OP_LW, S0, h, slot_off));
}

/* ¿La instrucción tiene efectos además de escribir registros? */
static bool has_side_effects(uint32_t i)
{
    if (i == 0) return false;
    uint32_t op = f_op(i);
    if (op == 0) {
        uint32_t fn = f_fn(i);
        if (fn <= 0x07 && fn != 0x01 && fn != 0x05) return false;
        if (fn == 0x10 || fn == 0x12) return false;
        if (fn == 0x21 || fn == 0x23 || (fn >= 0x24 && fn <= 0x27) || fn == 0x2A || fn == 0x2B) return false;
        return true;
    }
    if (op >= 0x09 && op <= 0x0F) return false;
    if (is_native_load(i)) return false;
    return true;
}

/* Un bucle es "de espera" si no tiene efectos y ningún registro que lee
 * viene de la vuelta anterior y también se modifica dentro del bucle
 * (eso sería un contador). Sólo puede cambiar por memoria/interrupciones. */
static bool loop_is_idle(dr_t *dr, uint32_t pc, uint32_t n)
{
    uint32_t written = 0, carried = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = psx_bus_read32(dr->bus, pc + 4 * k);
        if (has_side_effects(i) && !is_branch(i)) return false;
        if (is_branch(i) && (f_op(i) == 0 || f_op(i) == 3 || writes_reg(i))) return false;
        for (uint32_t r = 1; r < 32; r++)
            if (reads_reg(i, r) && !(written & (1u << r))) carried |= 1u << r;
        uint32_t w = writes_reg(i);
        if (w) written |= 1u << w;
    }
    return (carried & written) == 0;
}

/* ---------------------------------------------------------------- */
/* Runtime: trampolín, despacho y salida                            */

static int32_t native_enter(dr_t *dr, uint32_t code_addr, int32_t budget)
{
    int32_t (*fn)(psx_cpu_t *, uint32_t, int32_t) =
        (int32_t (*)(psx_cpu_t *, uint32_t, int32_t))(uintptr_t)(intptr_t)(int32_t)(dr->tgt.code + dr->tramp_off);
    return fn(dr->cpu, code_addr, budget);
}

static void sync_code(void *p, uint32_t len)
{
#ifdef N64
    data_cache_hit_writeback(p, len);
    inst_cache_hit_invalidate(p, len);
#else
    (void)p; (void)len;
#endif
}

void dr_emit_runtime(dr_t *dr)
{
    emit_t *e = calloc(1, sizeof(emit_t));
    if (!e) return;
    e->dr = dr;
    e->buf = (uint32_t *)dr->code;
    e->cap = 256;

    static const int saved[] = { RA, S0, S1, S2, S3, S4, S5, S6, S7 };
    const int nsaved = (int)(sizeof(saved) / sizeof(saved[0]));

    /* Trampolín: (a0 = cpu, a1 = código, a2 = presupuesto) */
    dr->tramp_off = e->n * 4;
    E(e, ENC_I(OP_ADDIU, SP, SP, (uint32_t)-128));
    for (int i = 0; i < nsaved; i++) E(e, ENC_I(OP_SD, SP, saved[i], 120 - 8 * i));
    e_move(e, S0, A0);
    e_move(e, S4, A2);
    e_li(e, S2, dr->tgt.ram);
    e_li(e, S3, dr->tgt.code_page);
    e_li(e, S5, dr->tgt.hash_pc);
    e_li(e, S6, dr->tgt.hash_code);
    e_li(e, S7, dr->tgt.irq_dirty);
    E(e, ENC_R(FN_JR, A1, 0, 0, 0));
    e_nop(e);

    /* Despacho: t0 = pc PS1 de destino */
    dr->dispatch_off = e->n * 4;
    E(e, ENC_I(OP_SW, S0, T0, OFF_PC));
    E(e, ENC_R(FN_SRL, 0, T0, T1, 2));
    E(e, ENC_I(OP_ANDI, T1, T1, DR_HASH_SIZE - 1));
    E(e, ENC_R(FN_SLL, 0, T1, T1, 2));
    E(e, ENC_R(FN_ADDU, T1, S5, T2, 0));
    E(e, ENC_I(OP_LW, T2, T3, 0));
    uint32_t pmiss = e->n;
    E(e, ENC_I(OP_BNE, T3, T0, 0));
    E(e, ENC_R(FN_ADDU, T1, S6, T2, 0));   /* delay slot */
    E(e, ENC_I(OP_LW, T2, T2, 0));
    E(e, ENC_R(FN_JR, T2, 0, 0, 0));
    e_nop(e);

    /* Salida: devuelve el presupuesto restante */
    dr->exit_off = e->n * 4;
    e_patch(e, pmiss, e->n);
    e_move(e, V0, S4);
    for (int i = nsaved - 1; i >= 0; i--) E(e, ENC_I(OP_LD, SP, saved[i], 120 - 8 * i));
    E(e, ENC_R(FN_JR, RA, 0, 0, 0));
    E(e, ENC_I(OP_ADDIU, SP, SP, 128));

    dr->code_reserved = (e->n * 4 + 63) & ~63u;
    if (dr->code_used < dr->code_reserved) dr->code_used = dr->code_reserved;
    sync_code(dr->code, dr->code_reserved);
    free(e);
}

/* ---------------------------------------------------------------- */
/* Gestión de bloques                                               */

static inline uint32_t hash_pc(uint32_t pc) { return (pc >> 2) & (DR_HASH_SIZE - 1); }

static void fast_remove(dr_t *dr, dr_block_t *b)
{
    if (dr->hash_pc[b->hash_slot] == b->pc) dr->hash_pc[b->hash_slot] = 0xFFFFFFFFu;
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
            fast_remove(dr, b);
            int32_t li = b->link_head;
            while (li >= 0) {
                dr_link_t *l = &dr->links[li];
                int32_t nx = l->next;
                uint32_t *w = (uint32_t *)(dr->code + l->site_off);
                *w = ENC_J(dr->tgt.code + dr->dispatch_off);
                sync_code(w, 4);
                uint32_t hs = hash_pc(l->target_pc);   /* volver a pendiente */
                l->next = dr->pend_head[hs];
                dr->pend_head[hs] = li;
                li = nx;
            }
            b->link_head = -1;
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
    for (uint32_t i = 0; i < DR_HASH_SIZE; i++) { dr->hash[i] = -1; dr->hash_pc[i] = 0xFFFFFFFFu; dr->pend_head[i] = -1; }
    for (uint32_t i = 0; i < DR_NUM_PAGES; i++) dr->page_head[i] = -1;
    memset(dr->code_page, 0, sizeof(dr->code_page));
    dr->nblocks = 0;
    dr->nlinks = 0;
    dr->code_used = dr->code_reserved;
    dr->flush_pending = false;
    dr->stat_flushes++;
}

static void set_targets(dr_t *dr)
{
    dr->tgt.ram = (uint32_t)(uintptr_t)dr->bus->ram;
    dr->tgt.code_page = (uint32_t)(uintptr_t)dr->code_page;
    dr->tgt.code = (uint32_t)(uintptr_t)dr->code;
    dr->tgt.hash_pc = (uint32_t)(uintptr_t)dr->hash_pc;
    dr->tgt.hash_code = (uint32_t)(uintptr_t)dr->hash_code;
    dr->tgt.irq_dirty = (uint32_t)(uintptr_t)&dr->bus->irq_dirty;
    for (int i = 0; i < DRH_COUNT; i++)
        dr->tgt.helper[i] = (uint32_t)(uintptr_t)dr_helpers[i];
}

bool dr_init(dr_t *dr, psx_cpu_t *cpu)
{
    memset(dr, 0, sizeof(*dr));
    dr->cpu = cpu;
    dr->bus = cpu->bus;
    dr->code = malloc(DR_CODE_SIZE);
    if (!dr->code) return false;
    dr->big_endian = PSX_HOST_BE;
    dr->enter = native_enter;
    set_targets(dr);
    dr_emit_runtime(dr);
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

static bool pc_compilable(uint32_t pc, bool *in_ram)
{
    uint32_t seg = pc >> 29;
    if (!(seg == 0 || seg == 4 || seg == 5)) return false;
    uint32_t pa = pc & 0x1FFFFFFFu;
    if (pa < 0x00800000u) { *in_ram = true; return true; }
    if (pa >= 0x1FC00000u && pa < 0x1FC80000u) { *in_ram = false; return true; }
    return false;
}

static bool is_hook_pc(uint32_t pc)
{
    uint32_t pa = pc & 0x1FFFFFFFu;
    return pa == 0xA0 || pa == 0xB0 || pa == 0x30000;
}

static bool fast_ok(const dr_block_t *b)
{
    return b->pc != 0xFFFFFFFFu && !(b->flags & (DRB_INTERP | DRB_NOFAST)) && !is_hook_pc(b->pc);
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
    b->link_head = -1;
    dr->hash[b->hash_slot] = idx;

    bool in_ram = false;
    if (!pc_compilable(pc, &in_ram)) {
        b->flags = DRB_INTERP;
        b->ninsns = 1;
        dr->stat_interp_blocks++;
        return b;
    }

    static emit_t em;   /* grande: fuera de la pila */
    emit_t *e = &em;
    uint32_t limit = DR_MAX_INSNS + 1;

retry:
    memset(e, 0, sizeof(*e));
    e->dr = dr;
    e->buf = (uint32_t *)(dr->code + dr->code_used);
    e->cap = (DR_CODE_SIZE - dr->code_used) / 4;

    /* Entrada: presupuesto e interrupciones (se parchea con el nº de ciclos) */
    E(e, ENC_I(OP_LBU, S7, T9, 0));
    uint32_t p_entry1 = e->n;
    E(e, ENC_I(OP_BNE, T9, ZERO, 0));
    uint32_t p_budget = e->n;
    E(e, ENC_I(OP_ADDIU, S4, S4, 0));               /* delay slot: siempre se ejecuta */
    uint32_t p_entry2 = e_fwd(e, ENC_I(OP_REGIMM, S4, RI_BLTZ, 0));

    uint32_t n = 0;
    uint32_t cur = pc;
    uint32_t deferred = 0;
    int deferred_slot = OFF_TMP;
    bool ended_by_branch = false;
    bool fail = false;
    bool backtrack = false;
    uint32_t backtrack_to = 0;
    bool idle = false;

    while (!fail) {
        if (n >= limit) break;
        uint32_t ins = psx_bus_read32(dr->bus, cur);
        uint32_t next = psx_bus_read32(dr->bus, cur + 4);

        if (is_branch(ins)) {
            if (is_branch(next)) { fail = true; break; }
            rc_unpin(e);
            uint32_t op = f_op(ins), rs = f_rs(ins), rt = f_rt(ins);
            uint32_t target = 0;
            bool dynamic = false, cond = false;
            uint32_t link_reg = 0;
            int32_t off = (int32_t)(int16_t)(ins & 0xFFFF) * 4;

            if (op == 0) {
                int s = rc_read(e, rs);
                e_move(e, S1, s);
                dynamic = true;
                if (f_fn(ins) == 9) link_reg = f_rd(ins);
            } else if (op == 2 || op == 3) {
                target = ((cur + 4) & 0xF0000000u) | ((ins & 0x3FFFFFF) << 2);
                if (op == 3) link_reg = 31;
            } else {
                target = cur + 4 + (uint32_t)off;
                cond = true;
                int s = rc_read(e, rs);
                switch (op) {
                case 4: case 5: {
                    int t = rc_read(e, rt);
                    E(e, ENC_R(FN_XOR, s, t, S1, 0));
                    if (op == 4) E(e, ENC_I(OP_SLTIU, S1, S1, 1));
                    else E(e, ENC_R(FN_SLTU, ZERO, S1, S1, 0));
                    break;
                }
                case 6: E(e, ENC_I(OP_SLTI, s, S1, 1)); break;
                case 7: E(e, ENC_R(FN_SLT, ZERO, s, S1, 0)); break;
                case 1:
                    E(e, ENC_R(FN_SLT, s, ZERO, S1, 0));
                    if (rt & 1) E(e, ENC_I(OP_XORI, S1, S1, 1));
                    if ((rt & 0x1E) == 0x10) link_reg = 31;
                    break;
                }
            }
            if (link_reg) {
                rc_unpin(e);
                int h = rc_write(e, link_reg);
                e_li(e, h, cur + 8);
            }
            if (deferred && deferred != link_reg)
                e_flush_deferred(e, deferred, deferred_slot);
            deferred = 0;

            compile_insn(e, next, cur + 4, true, 0);
            n += 2;

            /* ¿bucle de espera? (el salto vuelve al inicio del bloque) */
            idle = !dynamic && target == pc && loop_is_idle(dr, pc, n);

            rc_flush(e);
            if (dynamic) {
                e_move(e, T0, S1);
                e_jump_runtime(e, dr->dispatch_off);
            } else if (cond) {
                uint32_t pt = e_fwd(e, ENC_I(OP_BNE, S1, ZERO, 0));
                e_exit_to(e, cur + 8);
                e_patch(e, pt, e->n);
                if (idle) e_move(e, S4, ZERO);
                e_exit_to(e, target);
            } else {
                if (idle) e_move(e, S4, ZERO);
                e_exit_to(e, target);
            }
            ended_by_branch = true;
            break;
        }

        uint32_t wi = writes_reg(ins);
        if (is_interp_load(ins) && wi &&
            ((reads_reg(next, wi) && !(is_lwl_lwr(ins) && is_lwl_lwr(next))) ||
             (writes_reg(next) == wi && (is_native_load(next) || is_interp_load(next)) &&
              !(is_lwl_lwr(ins) && is_lwl_lwr(next))))) {
            fail = true;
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

        bool discard = is_native_load(ins) && f_rt(ins) != 0 &&
                       (is_native_load(next) || is_interp_load(next)) &&
                       writes_reg(next) == f_rt(ins) && !is_lwl_lwr(next);
        bool defer = !discard && is_native_load(ins) && f_rt(ins) != 0 &&
                     reads_reg(next, f_rt(ins)) && !is_lwl_lwr(next);
        if (is_native_load(ins) && is_lwl_lwr(next) && f_rt(ins) != 0 &&
            f_rs(next) == f_rt(ins)) {
            if (f_rt(next) == f_rt(ins)) { fail = true; break; }
            defer = true;
        }

        uint32_t prev_deferred = deferred;
        int prev_slot = deferred_slot;
        int my_slot = (prev_slot == OFF_TMP) ? OFF_TMP2 : OFF_TMP;
        ci_t r = compile_insn(e, ins, cur, false, discard ? OFF_DISCARD : defer ? my_slot : 0);
        if (prev_deferred && writes_reg(ins) != prev_deferred)
            e_flush_deferred(e, prev_deferred, prev_slot);
        deferred = defer ? f_rt(ins) : 0;
        if (defer) deferred_slot = my_slot;

        n++;
        cur += 4;
        if (r == CI_END) break;
        if (n >= DR_MAX_INSNS && !deferred) break;
        if (in_ram && ((cur & 0x1FFFFF) == 0)) break;
    }

    if (backtrack) {
        limit = backtrack_to;
        if (limit > 0) goto retry;
        n = 0;
        fail = true;
    }

    if (fail && n == 0) {
        b->flags = DRB_INTERP;
        b->ninsns = 1;
        dr->stat_interp_blocks++;
        return b;
    }

    if (!ended_by_branch) {
        if (deferred) e_flush_deferred(e, deferred, deferred_slot);
        rc_flush(e);
        e_exit_to(e, pc + n * 4);
    }

    /* Salida por falta de presupuesto o interrupción pendiente */
    uint32_t cyc = n * 2;
    e->buf[p_budget] = ENC_I(OP_ADDIU, S4, S4, (uint32_t)-(int32_t)cyc);
    uint32_t entry_exit = e->n;
    e_patch(e, p_entry1, entry_exit);
    e_patch(e, p_entry2, entry_exit);
    E(e, ENC_I(OP_ADDIU, S4, S4, cyc));
    e_li(e, T0, pc);
    E(e, ENC_I(OP_SW, S0, T0, OFF_PC));
    e_jump_runtime(e, dr->exit_off);

    /* Salida tras una excepción: seguir en el manejador */
    uint32_t exc_exit = e->n;
    for (uint32_t i = 0; i < e->nexc; i++) e_patch(e, e->exc_patch[i], exc_exit);
    E(e, ENC_I(OP_SW, S0, ZERO, OFF_EXC));
    E(e, ENC_I(OP_LW, S0, T0, OFF_PC));
    e_jump_runtime(e, dr->dispatch_off);

    emit_slow_paths(e);
    /* los chequeos de excepción de los caminos lentos */
    for (uint32_t i = 0; i < e->nexc; i++) e_patch(e, e->exc_patch[i], exc_exit);

    if (e->overflow) {
        dr->flush_pending = true;
        b->flags = DRB_INTERP;
        b->ninsns = 1;
        return b;
    }

    b->code_off = dr->code_used;
    b->ninsns = (uint16_t)n;
    b->link_head = -1;

    /* Salidas: enlazar con el destino si ya existe; si no, dejarlas
     * pendientes para enlazarlas cuando se compile */
    for (int k = 0; k < e->nexits; k++) {
        if (dr->nlinks >= DR_MAX_LINKS) break;
        uint32_t tpc = e->exits[k].target;
        int32_t tidx = (tpc == pc) ? idx : dr->hash[hash_pc(tpc)];
        dr_link_t *l = &dr->links[dr->nlinks];
        l->site_off = b->code_off + e->exits[k].at * 4;
        l->target_pc = tpc;
        if (tidx >= 0 && dr->blocks[tidx].pc == tpc && fast_ok(&dr->blocks[tidx])) {
            dr_block_t *t = &dr->blocks[tidx];
            e->buf[e->exits[k].at] = ENC_J(dr->tgt.code + t->code_off);
            l->next = t->link_head;
            t->link_head = (int32_t)dr->nlinks++;
            dr->stat_links++;
        } else {
            uint32_t hs = hash_pc(tpc);
            l->next = dr->pend_head[hs];
            dr->pend_head[hs] = (int32_t)dr->nlinks++;
        }
    }

    dr->code_used = (dr->code_used + e->n * 4 + 7) & ~7u;
    if (in_ram) {
        b->flags |= DRB_RAM;
        link_pages(dr, idx, pc, n);
    }
    if (idle) { b->flags |= DRB_IDLE; dr->stat_idle++; }
    if (is_hook_pc(pc)) {
        b->flags |= DRB_NOFAST;
    } else {
        dr->hash_pc[b->hash_slot] = pc;
        dr->hash_code[b->hash_slot] = dr->tgt.code + b->code_off;
    }
    sync_code(e->buf, e->n * 4);

    /* Enlazar los saltos que estaban esperando este bloque */
    if (fast_ok(b)) {
        int32_t *pp = &dr->pend_head[b->hash_slot];
        while (*pp >= 0) {
            dr_link_t *l = &dr->links[*pp];
            if (l->target_pc == pc) {
                int32_t li = *pp;
                *pp = l->next;
                uint32_t *w = (uint32_t *)(dr->code + l->site_off);
                *w = ENC_J(dr->tgt.code + b->code_off);
                sync_code(w, 4);
                l->next = b->link_head;
                b->link_head = li;
                dr->stat_links++;
            } else {
                pp = &l->next;
            }
        }
    }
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
        if (is_hook_pc(pc)) {
            psx_cpu_hooks(c);
            if (c->pc != pc) continue;
        }

        int32_t idx = dr->hash[hash_pc(pc)];
        dr_block_t *b = (idx >= 0 && dr->blocks[idx].pc == pc) ? &dr->blocks[idx]
                                                                : compile_block(dr, pc);
        uint32_t cyc;
        if ((b->flags & DRB_INTERP) || (c->cop0[COP0_SR] & (1u << 16))) {
            cyc = interp_block(c) * 2;
        } else {
            c->dr_exc = 0;
            int32_t left = dr->enter(dr, dr->tgt.code + b->code_off, (int32_t)DR_SLICE);
            c->dr_exc = 0;
            cyc = (uint32_t)((int32_t)DR_SLICE - left);
            dr->stat_entries++;
        }
        c->next_pc = c->pc + 4;
        c->instr_count += cyc / 2;

        done += cyc;
        pending += cyc;
        if (pending >= 128) {
            psx_bus_tick(dr->bus, pending);
            pending = 0;
        }
    }
    if (pending) psx_bus_tick(dr->bus, pending);
}
