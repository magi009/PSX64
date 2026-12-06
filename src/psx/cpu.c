/*
 * cpu.c - Intérprete del MIPS R3000A.
 *
 * Referencias de comportamiento: psx-spx (nocash) y la guía de emulación
 * de PSX de Lionel Flandrin. Detalles que importan para pasar los tests:
 *   - Delay de carga: el resultado de LW/LB/... y MFC0 sólo es visible
 *     para la instrucción siguiente a la siguiente. Si la instrucción del
 *     delay slot escribe el mismo registro, gana la escritura directa.
 *   - LWL/LWR leen el valor "en vuelo" de una carga pendiente.
 *   - Las escrituras con SR.IsC (bit 16) van a la caché, no a la RAM.
 *   - BLTZAL/BGEZAL: el enlace se decide con (rt & 0x1E) == 0x10.
 */
#include "cpu.h"
#include "endian.h"
#include "gte.h"
#include <string.h>

#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

#define SR    c->cop0[COP0_SR]
#define CAUSE c->cop0[COP0_CAUSE]

/* ---------------------------------------------------------------- */

void psx_cpu_init(psx_cpu_t *c, psx_bus_t *bus)
{
    memset(c, 0, sizeof(*c));
    c->bus = bus;
    psx_cpu_reset(c);
}

void psx_cpu_reset(psx_cpu_t *c)
{
    memset(c->r, 0, sizeof(c->r));
    memset(c->cop0, 0, sizeof(c->cop0));
    c->hi = c->lo = 0;
    c->pc = 0xBFC00000u;
    c->next_pc = c->pc + 4;
    c->cur_pc = c->pc;
    c->ld_reg = c->ld_val = 0;
    c->dl_reg = c->dl_val = 0;
    c->branch = c->delay_slot = false;
    c->check_hooks = true;
    c->bus->irq_dirty = true;
    gte_reset();
    c->cop0[COP0_PRID] = 0x00000002u;
    c->cop0[COP0_SR] = 0x00400000u; /* BEV=1 */
    c->instr_count = 0;
    c->sideload_done = false;
}

/* ---------------------------------------------------------------- */
/* Registros con delay de carga                                     */

static inline void set_reg(psx_cpu_t *c, uint32_t i, uint32_t v)
{
    c->r[i] = v;
    c->r[0] = 0;
    if (i == c->dl_reg) c->dl_reg = 0; /* la escritura directa cancela la carga pendiente */
}

static inline void set_load(psx_cpu_t *c, uint32_t i, uint32_t v)
{
    if (i == 0) return;
    if (i == c->dl_reg) c->dl_reg = 0;
    c->ld_reg = i;
    c->ld_val = v;
}

/* ---------------------------------------------------------------- */
/* Excepciones                                                      */

static void exception(psx_cpu_t *c, uint32_t code)
{
    uint32_t handler = (SR & (1u << 22)) ? 0xBFC00180u : 0x80000080u;

    /* Pila de modos KU/IE: desplaza 2 bits a la izquierda */
    SR = (SR & ~0x3Fu) | ((SR << 2) & 0x3Fu);

    CAUSE &= ~(0x7Cu | (1u << 31));
    CAUSE |= code << 2;

    if (c->delay_slot) {
        c->cop0[COP0_EPC] = c->cur_pc - 4;
        CAUSE |= 1u << 31;
    } else {
        c->cop0[COP0_EPC] = c->cur_pc;
    }

    c->pc = handler;
    c->next_pc = handler + 4;
    c->branch = false;
    c->check_hooks = true;
    c->bus->irq_dirty = true;   /* SR cambió */
    c->last_exception = code;
    c->exc_count++;
}

static void exception_cop(psx_cpu_t *c, uint32_t cop)
{
    CAUSE = (CAUSE & ~(3u << 28)) | ((cop & 3) << 28);
    exception(c, EXC_CPU);
}

/* ---------------------------------------------------------------- */
/* Acceso a memoria                                                 */

static inline bool cache_isolated(const psx_cpu_t *c) { return (SR & (1u << 16)) != 0; }

static inline bool check_align(psx_cpu_t *c, uint32_t addr, uint32_t mask, uint32_t code)
{
    if (addr & mask) {
        c->cop0[COP0_BADVADDR] = addr;
        exception(c, code);
        return false;
    }
    return true;
}

/* Caminos rápidos: RAM principal y scratchpad se acceden en línea; el resto
 * (E/S, BIOS, expansión) pasa por el bus. */
#define FAST_RAM(pa)     (likely((pa) < 0x00800000u))
#define FAST_SCRATCH(pa) (((pa) & 0xFFFFFC00u) == 0x1F800000u)

static inline uint32_t load32(psx_cpu_t *c, uint32_t a)
{
    uint32_t pa = psx_phys(a);
    if (FAST_RAM(pa)) return mem_r32(c->bus->ram, pa & 0x1FFFFF);
    if (FAST_SCRATCH(pa)) return mem_r32(c->bus->scratch, pa & 0x3FF);
    return psx_bus_read32(c->bus, a);
}
static inline uint16_t load16(psx_cpu_t *c, uint32_t a)
{
    uint32_t pa = psx_phys(a);
    if (FAST_RAM(pa)) return mem_r16(c->bus->ram, pa & 0x1FFFFF);
    if (FAST_SCRATCH(pa)) return mem_r16(c->bus->scratch, pa & 0x3FF);
    return psx_bus_read16(c->bus, a);
}
static inline uint8_t load8(psx_cpu_t *c, uint32_t a)
{
    uint32_t pa = psx_phys(a);
    if (FAST_RAM(pa)) return mem_r8(c->bus->ram, pa & 0x1FFFFF);
    if (FAST_SCRATCH(pa)) return mem_r8(c->bus->scratch, pa & 0x3FF);
    return psx_bus_read8(c->bus, a);
}
static inline void store32(psx_cpu_t *c, uint32_t a, uint32_t v)
{
    if (unlikely(cache_isolated(c))) return;
    uint32_t pa = psx_phys(a);
    if (FAST_RAM(pa)) { mem_w32(c->bus->ram, pa & 0x1FFFFF, v); psx_bus_ram_written(c->bus, pa & 0x1FFFFF); return; }
    if (FAST_SCRATCH(pa)) { mem_w32(c->bus->scratch, pa & 0x3FF, v); return; }
    psx_bus_write32(c->bus, a, v);
}
static inline void store16(psx_cpu_t *c, uint32_t a, uint16_t v)
{
    if (unlikely(cache_isolated(c))) return;
    uint32_t pa = psx_phys(a);
    if (FAST_RAM(pa)) { mem_w16(c->bus->ram, pa & 0x1FFFFF, v); psx_bus_ram_written(c->bus, pa & 0x1FFFFF); return; }
    if (FAST_SCRATCH(pa)) { mem_w16(c->bus->scratch, pa & 0x3FF, v); return; }
    psx_bus_write16(c->bus, a, v);
}
static inline void store8(psx_cpu_t *c, uint32_t a, uint8_t v)
{
    if (unlikely(cache_isolated(c))) return;
    uint32_t pa = psx_phys(a);
    if (FAST_RAM(pa)) { mem_w8(c->bus->ram, pa & 0x1FFFFF, v); psx_bus_ram_written(c->bus, pa & 0x1FFFFF); return; }
    if (FAST_SCRATCH(pa)) { mem_w8(c->bus->scratch, pa & 0x3FF, v); return; }
    psx_bus_write8(c->bus, a, v);
}

/* ---------------------------------------------------------------- */
/* Saltos                                                           */

static inline void do_branch(psx_cpu_t *c, uint32_t target)
{
    c->next_pc = target;
}

/* ---------------------------------------------------------------- */
/* COP0                                                             */

static void op_cop0(psx_cpu_t *c, uint32_t ins)
{
    uint32_t rs = (ins >> 21) & 31, rt = (ins >> 16) & 31, rd = (ins >> 11) & 31;

    if (SR & 0x2 && !(SR & (1u << 28))) { /* modo usuario sin CU0 */
        exception_cop(c, 0);
        return;
    }

    switch (rs) {
    case 0x00: /* MFC0 */
        set_load(c, rt, c->cop0[rd]);
        break;
    case 0x04: { /* MTC0 */
        uint32_t v = c->r[rt];
        switch (rd) {
        case COP0_CAUSE: CAUSE = (CAUSE & ~0x300u) | (v & 0x300u); break;
        case COP0_PRID: case COP0_BADVADDR: break; /* sólo lectura */
        default: c->cop0[rd] = v; break;
        }
        c->bus->irq_dirty = true;
        break;
    }
    case 0x10:
        if ((ins & 0x3F) == 0x10) { /* RFE */
            SR = (SR & ~0xFu) | ((SR >> 2) & 0xFu);
            c->bus->irq_dirty = true;
        } else {
            exception(c, EXC_RI);
        }
        break;
    default:
        exception(c, EXC_RI);
        break;
    }
}

/* ---------------------------------------------------------------- */
/* COP2 / GTE                                                       */

static void op_cop2(psx_cpu_t *c, uint32_t ins)
{
    if (!(SR & (1u << 30))) {
        exception_cop(c, 2);
        return;
    }
    uint32_t rs = (ins >> 21) & 31, rt = (ins >> 16) & 31, rd = (ins >> 11) & 31;
    c->gte_warned++;   /* contador de uso del GTE */
    if (rs & 0x10) {                      /* comando */
        gte_command(ins & 0x1FFFFFF);
        return;
    }
    switch (rs) {
    case 0x00: set_load(c, rt, gte_read_data(rd)); break;   /* MFC2 */
    case 0x02: set_load(c, rt, gte_read_ctrl(rd)); break;   /* CFC2 */
    case 0x04: gte_write_data(rd, c->r[rt]); break;         /* MTC2 */
    case 0x06: gte_write_ctrl(rd, c->r[rt]); break;         /* CTC2 */
    default: exception(c, EXC_RI); break;
    }
}

/* ---------------------------------------------------------------- */
/* SPECIAL (opcode 0)                                               */

static void op_special(psx_cpu_t *c, uint32_t ins)
{
    uint32_t rs = (ins >> 21) & 31, rt = (ins >> 16) & 31, rd = (ins >> 11) & 31;
    uint32_t sh = (ins >> 6) & 31;
    uint32_t s = c->r[rs], t = c->r[rt];

    switch (ins & 0x3F) {
    case 0x00: set_reg(c, rd, t << sh); break;                               /* SLL */
    case 0x02: set_reg(c, rd, t >> sh); break;                               /* SRL */
    case 0x03: set_reg(c, rd, (uint32_t)((int32_t)t >> sh)); break;          /* SRA */
    case 0x04: set_reg(c, rd, t << (s & 31)); break;                         /* SLLV */
    case 0x06: set_reg(c, rd, t >> (s & 31)); break;                         /* SRLV */
    case 0x07: set_reg(c, rd, (uint32_t)((int32_t)t >> (s & 31))); break;    /* SRAV */
    case 0x08: /* JR */
        /* si s no está alineado, el AdEL ocurre al buscar el destino */
        c->branch = true;
        do_branch(c, s);
        break;
    case 0x09: /* JALR */
        c->branch = true;
        set_reg(c, rd, c->cur_pc + 8);
        do_branch(c, s);
        break;
    case 0x0C: exception(c, EXC_SYSCALL); break;                             /* SYSCALL */
    case 0x0D: exception(c, EXC_BREAK); break;                               /* BREAK */
    case 0x10: set_reg(c, rd, c->hi); break;                                 /* MFHI */
    case 0x11: c->hi = s; break;                                             /* MTHI */
    case 0x12: set_reg(c, rd, c->lo); break;                                 /* MFLO */
    case 0x13: c->lo = s; break;                                             /* MTLO */
    case 0x18: { /* MULT */
        int64_t r = (int64_t)(int32_t)s * (int64_t)(int32_t)t;
        c->lo = (uint32_t)r; c->hi = (uint32_t)((uint64_t)r >> 32);
        break;
    }
    case 0x19: { /* MULTU */
        uint64_t r = (uint64_t)s * (uint64_t)t;
        c->lo = (uint32_t)r; c->hi = (uint32_t)(r >> 32);
        break;
    }
    case 0x1A: { /* DIV */
        int32_t n = (int32_t)s, d = (int32_t)t;
        if (d == 0) {
            c->hi = s;
            c->lo = (n >= 0) ? 0xFFFFFFFFu : 1u;
        } else if (s == 0x80000000u && d == -1) {
            c->hi = 0;
            c->lo = 0x80000000u;
        } else {
            c->lo = (uint32_t)(n / d);
            c->hi = (uint32_t)(n % d);
        }
        break;
    }
    case 0x1B: /* DIVU */
        if (t == 0) { c->hi = s; c->lo = 0xFFFFFFFFu; }
        else { c->lo = s / t; c->hi = s % t; }
        break;
    case 0x20: { /* ADD */
        uint32_t r = s + t;
        if ((int32_t)((s ^ r) & (t ^ r)) < 0) exception(c, EXC_OV);
        else set_reg(c, rd, r);
        break;
    }
    case 0x21: set_reg(c, rd, s + t); break;                                 /* ADDU */
    case 0x22: { /* SUB */
        uint32_t r = s - t;
        if ((int32_t)((s ^ t) & (s ^ r)) < 0) exception(c, EXC_OV);
        else set_reg(c, rd, r);
        break;
    }
    case 0x23: set_reg(c, rd, s - t); break;                                 /* SUBU */
    case 0x24: set_reg(c, rd, s & t); break;                                 /* AND */
    case 0x25: set_reg(c, rd, s | t); break;                                 /* OR */
    case 0x26: set_reg(c, rd, s ^ t); break;                                 /* XOR */
    case 0x27: set_reg(c, rd, ~(s | t)); break;                              /* NOR */
    case 0x2A: set_reg(c, rd, (int32_t)s < (int32_t)t); break;               /* SLT */
    case 0x2B: set_reg(c, rd, s < t); break;                                 /* SLTU */
    default: exception(c, EXC_RI); break;
    }
}

/* ---------------------------------------------------------------- */
/* Decodificador principal                                          */

static void execute(psx_cpu_t *c, uint32_t ins)
{
    uint32_t op = ins >> 26;
    uint32_t rs = (ins >> 21) & 31, rt = (ins >> 16) & 31;
    uint32_t imm = ins & 0xFFFF;
    uint32_t simm = (uint32_t)(int32_t)(int16_t)imm;
    uint32_t s = c->r[rs], t = c->r[rt];
    uint32_t addr = s + simm;
    uint32_t btarget = c->cur_pc + 4 + (simm << 2);

    switch (op) {
    case 0x00: op_special(c, ins); break;
    case 0x01: { /* BcondZ */
        bool ge = rt & 1;
        bool link = (rt & 0x1E) == 0x10;
        bool cond = ((int32_t)s < 0) ^ ge;
        c->branch = true;
        if (link) set_reg(c, 31, c->cur_pc + 8);
        if (cond) do_branch(c, btarget);
        break;
    }
    case 0x02: /* J */
        c->branch = true;
        do_branch(c, ((c->cur_pc + 4) & 0xF0000000u) | ((ins & 0x3FFFFFF) << 2));
        break;
    case 0x03: /* JAL */
        c->branch = true;
        set_reg(c, 31, c->cur_pc + 8);
        do_branch(c, ((c->cur_pc + 4) & 0xF0000000u) | ((ins & 0x3FFFFFF) << 2));
        break;
    case 0x04: c->branch = true; if (s == t) do_branch(c, btarget); break;            /* BEQ */
    case 0x05: c->branch = true; if (s != t) do_branch(c, btarget); break;            /* BNE */
    case 0x06: c->branch = true; if ((int32_t)s <= 0) do_branch(c, btarget); break;   /* BLEZ */
    case 0x07: c->branch = true; if ((int32_t)s > 0) do_branch(c, btarget); break;    /* BGTZ */
    case 0x08: { /* ADDI */
        uint32_t r = s + simm;
        if ((int32_t)((s ^ r) & (simm ^ r)) < 0) exception(c, EXC_OV);
        else set_reg(c, rt, r);
        break;
    }
    case 0x09: set_reg(c, rt, s + simm); break;                                       /* ADDIU */
    case 0x0A: set_reg(c, rt, (int32_t)s < (int32_t)simm); break;                     /* SLTI */
    case 0x0B: set_reg(c, rt, s < simm); break;                                       /* SLTIU */
    case 0x0C: set_reg(c, rt, s & imm); break;                                        /* ANDI */
    case 0x0D: set_reg(c, rt, s | imm); break;                                        /* ORI */
    case 0x0E: set_reg(c, rt, s ^ imm); break;                                        /* XORI */
    case 0x0F: set_reg(c, rt, imm << 16); break;                                      /* LUI */
    case 0x10: op_cop0(c, ins); break;
    case 0x11: exception_cop(c, 1); break;
    case 0x12: op_cop2(c, ins); break;
    case 0x13: exception_cop(c, 3); break;

    case 0x20: /* LB */
        set_load(c, rt, (uint32_t)(int32_t)(int8_t)load8(c, addr));
        break;
    case 0x21: /* LH */
        if (check_align(c, addr, 1, EXC_ADEL))
            set_load(c, rt, (uint32_t)(int32_t)(int16_t)load16(c, addr));
        break;
    case 0x22: { /* LWL */
        uint32_t cur = (rt == c->dl_reg) ? c->dl_val : t;
        uint32_t w = load32(c, addr & ~3u);
        uint32_t v;
        switch (addr & 3) {
        case 0: v = (cur & 0x00FFFFFFu) | (w << 24); break;
        case 1: v = (cur & 0x0000FFFFu) | (w << 16); break;
        case 2: v = (cur & 0x000000FFu) | (w << 8); break;
        default: v = w; break;
        }
        set_load(c, rt, v);
        break;
    }
    case 0x23: /* LW */
        if (check_align(c, addr, 3, EXC_ADEL))
            set_load(c, rt, load32(c, addr));
        break;
    case 0x24: set_load(c, rt, load8(c, addr)); break;                  /* LBU */
    case 0x25: /* LHU */
        if (check_align(c, addr, 1, EXC_ADEL))
            set_load(c, rt, load16(c, addr));
        break;
    case 0x26: { /* LWR */
        uint32_t cur = (rt == c->dl_reg) ? c->dl_val : t;
        uint32_t w = load32(c, addr & ~3u);
        uint32_t v;
        switch (addr & 3) {
        case 0: v = w; break;
        case 1: v = (cur & 0xFF000000u) | (w >> 8); break;
        case 2: v = (cur & 0xFFFF0000u) | (w >> 16); break;
        default: v = (cur & 0xFFFFFF00u) | (w >> 24); break;
        }
        set_load(c, rt, v);
        break;
    }
    case 0x28: store8(c, addr, (uint8_t)t); break;                                    /* SB */
    case 0x29: if (check_align(c, addr, 1, EXC_ADES)) store16(c, addr, (uint16_t)t); break; /* SH */
    case 0x2A: { /* SWL */
        uint32_t a = addr & ~3u;
        uint32_t m = load32(c, a), v;
        switch (addr & 3) {
        case 0: v = (m & 0xFFFFFF00u) | (t >> 24); break;
        case 1: v = (m & 0xFFFF0000u) | (t >> 16); break;
        case 2: v = (m & 0xFF000000u) | (t >> 8); break;
        default: v = t; break;
        }
        store32(c, a, v);
        break;
    }
    case 0x2B: if (check_align(c, addr, 3, EXC_ADES)) store32(c, addr, t); break;    /* SW */
    case 0x2E: { /* SWR */
        uint32_t a = addr & ~3u;
        uint32_t m = load32(c, a), v;
        switch (addr & 3) {
        case 0: v = t; break;
        case 1: v = (m & 0x000000FFu) | (t << 8); break;
        case 2: v = (m & 0x0000FFFFu) | (t << 16); break;
        default: v = (m & 0x00FFFFFFu) | (t << 24); break;
        }
        store32(c, a, v);
        break;
    }
    case 0x30: case 0x31: case 0x33: /* LWC0/1/3 */
        exception_cop(c, op & 3);
        break;
    case 0x32: /* LWC2 */
        if (!(SR & (1u << 30))) { exception_cop(c, 2); break; }
        if (check_align(c, addr, 3, EXC_ADEL)) gte_write_data(rt, load32(c, addr));
        break;
    case 0x38: case 0x39: case 0x3B: /* SWC0/1/3 */
        exception_cop(c, op & 3);
        break;
    case 0x3A: /* SWC2 */
        if (!(SR & (1u << 30))) { exception_cop(c, 2); break; }
        if (check_align(c, addr, 3, EXC_ADES)) store32(c, addr, gte_read_data(rt));
        break;
    default:
        exception(c, EXC_RI);
        break;
    }
}

/* ---------------------------------------------------------------- */

static inline uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool psx_cpu_load_exe(psx_cpu_t *c, const uint8_t *exe, uint32_t size)
{
    if (size < 0x800 || memcmp(exe, "PS-X EXE", 8) != 0)
        return false;

    uint32_t pc     = rd_le32(exe + 0x10);
    uint32_t gp     = rd_le32(exe + 0x14);
    uint32_t dest   = rd_le32(exe + 0x18);
    uint32_t tsize  = rd_le32(exe + 0x1C);
    uint32_t sp     = rd_le32(exe + 0x30);
    uint32_t sp_off = rd_le32(exe + 0x34);

    if (tsize > size - 0x800) tsize = size - 0x800;

    const uint8_t *src = exe + 0x800;
    uint32_t i = 0;
    if ((dest & 3) == 0) {
        for (; i + 4 <= tsize; i += 4)
            psx_bus_write32(c->bus, dest + i, rd_le32(src + i));
    }
    for (; i < tsize; i++)
        psx_bus_write8(c->bus, dest + i, src[i]);

    c->r[28] = gp;
    if (sp != 0) {
        c->r[29] = sp + sp_off;
        c->r[30] = sp + sp_off;
    }
    c->pc = pc;
    c->next_pc = pc + 4;
    c->ld_reg = c->dl_reg = 0;
    c->branch = false;
    return true;
}

void psx_cpu_hooks(psx_cpu_t *c)
{
    uint32_t pa = c->pc & 0x1FFFFFFFu;

    if (c->tty && ((pa == 0xA0 && c->r[9] == 0x3C) || (pa == 0xB0 && c->r[9] == 0x3D)))
        c->tty((char)c->r[4], c->tty_user);

    if (pa == 0x00030000u && c->sideload_exe && !c->sideload_done) {
        c->sideload_done = true;
        psx_cpu_load_exe(c, c->sideload_exe, c->sideload_size);
    }
}

static inline uint32_t fetch(psx_cpu_t *c, uint32_t pc)
{
    uint32_t pa = psx_phys(pc);
    if (FAST_RAM(pa)) return mem_r32(c->bus->ram, pa & 0x1FFFFF);
    if ((pa & 0xFFF80000u) == 0x1FC00000u) return mem_r32(c->bus->bios, pa & 0x7FFFF);
    return psx_bus_read32(c->bus, pc);
}

static inline __attribute__((always_inline)) void step_inner(psx_cpu_t *c)
{
    /* La carga emitida por la instrucción anterior queda pendiente */
    c->dl_reg = c->ld_reg;
    c->dl_val = c->ld_val;
    c->ld_reg = 0;

    /* Si la instrucción anterior estaba en un delay slot, el PC actual es
     * el destino de un salto: sólo ahí pueden ocurrir los hooks (A0/B0/shell). */
    if (unlikely(c->check_hooks)) {
        c->check_hooks = false;
        psx_cpu_hooks(c);
    }

    c->delay_slot = c->branch;
    c->branch = false;

    c->cur_pc = c->pc;

    /* Interrupciones: sólo se reevalúan cuando algo cambió */
    if (unlikely(c->bus->irq_dirty)) {
        c->bus->irq_dirty = false;
        if (psx_bus_irq_pending(c->bus)) CAUSE |= 1u << 10;
        else CAUSE &= ~(1u << 10);
        if ((SR & 1) && (SR & CAUSE & 0xFF00u)) {
            exception(c, EXC_INT);
            goto done;
        }
    }

    if (unlikely(c->pc & 3)) {
        c->cop0[COP0_BADVADDR] = c->pc;
        exception(c, EXC_ADEL);
    } else {
        uint32_t ins = fetch(c, c->pc);
        c->pc = c->next_pc;
        c->next_pc = c->pc + 4;
        execute(c, ins);
        c->instr_count++;
    }

    /* Si esta instrucción era el delay slot, el próximo PC es el destino del salto */
    if (c->delay_slot) c->check_hooks = true;

done:
    if (c->dl_reg) c->r[c->dl_reg] = c->dl_val;
    c->r[0] = 0;
}

uint32_t psx_cpu_step(psx_cpu_t *c)
{
    step_inner(c);
    return 2;
}

void psx_cpu_run(psx_cpu_t *c, uint32_t cycles)
{
    while (cycles) {
        uint32_t n = cycles < 128 ? cycles : 128;
        for (uint32_t i = 0; i < n; i += 2)
            step_inner(c);
        psx_bus_tick(c->bus, n);
        cycles -= n;
    }
}

/* ---------------------------------------------------------------- */
/* Interfaz para el recompilador                                    */

void psx_cpu_exec_one(psx_cpu_t *c, uint32_t ins, uint32_t pc, bool in_delay)
{
    c->dl_reg = 0;
    c->ld_reg = 0;
    c->cur_pc = pc;
    c->delay_slot = in_delay;
    c->branch = false;
    c->pc = pc + 4;
    c->next_pc = pc + 8;
    execute(c, ins);
    if (c->ld_reg) { c->r[c->ld_reg] = c->ld_val; c->ld_reg = 0; }
    c->r[0] = 0;
    c->delay_slot = false;
}

void psx_cpu_raise(psx_cpu_t *c, uint32_t code, uint32_t pc, bool in_delay)
{
    c->cur_pc = pc;
    c->delay_slot = in_delay;
    exception(c, code);
    c->delay_slot = false;
}

bool psx_cpu_check_irq(psx_cpu_t *c)
{
    if (!c->bus->irq_dirty) return false;
    c->bus->irq_dirty = false;
    if (psx_bus_irq_pending(c->bus)) CAUSE |= 1u << 10;
    else CAUSE &= ~(1u << 10);
    if ((SR & 1) && (SR & CAUSE & 0xFF00u)) {
        c->cur_pc = c->pc;
        c->delay_slot = false;
        exception(c, EXC_INT);
        c->delay_slot = false;
        return true;
    }
    return false;
}
