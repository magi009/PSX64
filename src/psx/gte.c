/*
 * gte.c - Geometry Transformation Engine (COP2) de la PlayStation.
 *
 * Aritmética de punto fijo con los mismos límites que el hardware:
 *  - acumuladores MAC1-3 de 44 bits (se comprueba el desborde en cada suma)
 *  - saturación de IR (16 bits), colores (8 bits), Z (16 bits), pantalla
 *    (11 bits) e IR0 (0..0x1000), con sus bits en FLAG
 *  - división de perspectiva por el método UNR (tabla + Newton-Raphson),
 *    que da exactamente el mismo resultado que el chip
 *  - rarezas conocidas: bandera de IR3 en RTPS/RTPT, error de MVMVA con
 *    el vector de color lejano, matriz "basura" de MVMVA, lectura de H con
 *    signo, IRGB/ORGB, LZCS/LZCR.
 *
 * Referencia: psx-spx (nocash), sección "Geometry Transformation Engine".
 */
#include "gte.h"
#include <stdbool.h>
#include <string.h>

static struct {
    /* datos */
    int16_t v[3][3];        /* V0..V2: x, y, z */
    uint8_t rgbc[4];
    uint16_t otz;
    int16_t ir[4];          /* IR0..IR3 */
    int16_t sxy[3][2];      /* FIFO de pantalla: SXY0..SXY2 */
    uint16_t sz[4];         /* FIFO de Z: SZ0..SZ3 */
    uint8_t rgb[3][4];      /* FIFO de color: RGB0..RGB2 */
    uint32_t res1;
    int32_t mac[4];         /* MAC0..MAC3 */
    uint32_t lzcs, lzcr;

    /* control */
    int16_t rt[3][3], llm[3][3], lcm[3][3];
    int32_t tr[3], bk[3], fc[3];
    int32_t ofx, ofy;
    uint16_t h;
    int16_t dqa;
    int32_t dqb;
    int16_t zsf3, zsf4;
    uint32_t flag;

    uint32_t commands;
} G;

static uint8_t unr[257];

void gte_reset(void)
{
    memset(&G, 0, sizeof(G));
    for (int i = 0; i < 257; i++) {
        int v = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
        unr[i] = (uint8_t)(v < 0 ? 0 : v);
    }
}

uint32_t gte_command_count(void) { return G.commands; }

/* ---------------------------------------------------------------- */
/* Saturaciones y banderas                                          */

#define FLAG(bit) (G.flag |= 1u << (bit))

/* Acumulador i (1..3): desborde de 44 bits; devuelve el valor truncado */
static inline int64_t A(int i, int64_t v)
{
    if (v > 0x7FFFFFFFFFFLL) FLAG(31 - i);          /* 30, 29, 28 */
    else if (v < -0x80000000000LL) FLAG(28 - i);    /* 27, 26, 25 */
    return (int64_t)((uint64_t)v << 20) >> 20;
}

static inline int16_t LmB(int i, int32_t v, bool lm)
{
    int32_t lo = lm ? 0 : -0x8000;
    if (v < lo) { FLAG(25 - i); return (int16_t)lo; }    /* 24, 23, 22 */
    if (v > 0x7FFF) { FLAG(25 - i); return 0x7FFF; }
    return (int16_t)v;
}

static inline uint8_t LmC(int i, int32_t v)
{
    if (v < 0) { FLAG(22 - i); return 0; }               /* 21, 20, 19 */
    if (v > 0xFF) { FLAG(22 - i); return 0xFF; }
    return (uint8_t)v;
}

static inline uint16_t LmD(int64_t v)
{
    if (v < 0) { FLAG(18); return 0; }
    if (v > 0xFFFF) { FLAG(18); return 0xFFFF; }
    return (uint16_t)v;
}

static inline int64_t F(int64_t v)
{
    if (v > 0x7FFFFFFFLL) FLAG(16);
    else if (v < -0x80000000LL) FLAG(15);
    return v;
}

static inline int16_t LmG(int i, int32_t v)
{
    if (v < -0x400) { FLAG(15 - i); return -0x400; }     /* 14, 13 */
    if (v > 0x3FF) { FLAG(15 - i); return 0x3FF; }
    return (int16_t)v;
}

static inline int16_t LmH(int32_t v)
{
    if (v < 0) { FLAG(12); return 0; }
    if (v > 0x1000) { FLAG(12); return 0x1000; }
    return (int16_t)v;
}

static inline void set_mac_ir(int i, int64_t v, int sh, bool lm)
{
    v = A(i, v);
    G.mac[i] = (int32_t)(v >> sh);
    G.ir[i] = LmB(i, G.mac[i], lm);
}

static void push_color(void)
{
    memcpy(G.rgb[0], G.rgb[1], 4);
    memcpy(G.rgb[1], G.rgb[2], 4);
    G.rgb[2][0] = LmC(1, G.mac[1] >> 4);
    G.rgb[2][1] = LmC(2, G.mac[2] >> 4);
    G.rgb[2][2] = LmC(3, G.mac[3] >> 4);
    G.rgb[2][3] = G.rgbc[3];
}

static void push_sz(uint16_t z)
{
    G.sz[0] = G.sz[1]; G.sz[1] = G.sz[2]; G.sz[2] = G.sz[3]; G.sz[3] = z;
}

static void push_sxy(int16_t x, int16_t y)
{
    G.sxy[0][0] = G.sxy[1][0]; G.sxy[0][1] = G.sxy[1][1];
    G.sxy[1][0] = G.sxy[2][0]; G.sxy[1][1] = G.sxy[2][1];
    G.sxy[2][0] = x; G.sxy[2][1] = y;
}

/* ---------------------------------------------------------------- */
/* División de perspectiva (UNR)                                    */

static inline int clz16(uint16_t v)
{
    int n = 0;
    while (n < 16 && !(v & 0x8000)) { v <<= 1; n++; }
    return n;
}

static uint32_t divide(uint16_t h, uint16_t sz3)
{
    if ((uint32_t)h < (uint32_t)sz3 * 2) {
        int z = clz16(sz3);
        uint64_t n = (uint64_t)h << z;
        int64_t d = (int64_t)((uint32_t)sz3 << z);
        int64_t u = (int64_t)unr[(d - 0x7FC0) >> 7] + 0x101;
        d = (0x2000080 - d * u) >> 8;
        d = (0x0000080 + d * u) >> 8;
        uint64_t r = (n * (uint64_t)d + 0x8000) >> 16;
        return r > 0x1FFFF ? 0x1FFFF : (uint32_t)r;
    }
    FLAG(17);
    return 0x1FFFF;
}

/* ---------------------------------------------------------------- */
/* Operaciones comunes                                              */

static void mat_vec(const int16_t m[3][3], const int16_t vin[3], const int32_t *t, int sh, bool lm)
{
    int16_t v[3] = { vin[0], vin[1], vin[2] };   /* vin puede ser IR */
    for (int i = 0; i < 3; i++) {
        int64_t x = t ? ((int64_t)t[i] << 12) : 0;
        x = A(i + 1, x + (int64_t)m[i][0] * v[0]);
        x = A(i + 1, x + (int64_t)m[i][1] * v[1]);
        x = A(i + 1, x + (int64_t)m[i][2] * v[2]);
        G.mac[i + 1] = (int32_t)(x >> sh);
        G.ir[i + 1] = LmB(i + 1, G.mac[i + 1], lm);
    }
}

static void rtp(int vi, int sh, bool lm, bool last)
{
    const int16_t *v = G.v[vi];
    int64_t x[3];
    for (int i = 0; i < 3; i++) {
        int64_t a = (int64_t)G.tr[i] << 12;
        a = A(i + 1, a + (int64_t)G.rt[i][0] * v[0]);
        a = A(i + 1, a + (int64_t)G.rt[i][1] * v[1]);
        a = A(i + 1, a + (int64_t)G.rt[i][2] * v[2]);
        x[i] = a;
    }
    G.mac[1] = (int32_t)(x[0] >> sh);
    G.mac[2] = (int32_t)(x[1] >> sh);
    G.mac[3] = (int32_t)(x[2] >> sh);
    G.ir[1] = LmB(1, G.mac[1], lm);
    G.ir[2] = LmB(2, G.mac[2], lm);

    /* IR3: la bandera se calcula con MAC3 >> 12 sin importar sf */
    int32_t z12 = (int32_t)(x[2] >> 12);
    if (z12 < -0x8000 || z12 > 0x7FFF) FLAG(22);
    int32_t lo = lm ? 0 : -0x8000;
    int32_t m3 = G.mac[3];
    G.ir[3] = (int16_t)(m3 < lo ? lo : (m3 > 0x7FFF ? 0x7FFF : m3));

    push_sz(LmD(z12));
    uint32_t div = divide(G.h, G.sz[3]);

    int64_t sx = F((int64_t)G.ofx + (int64_t)G.ir[1] * div);
    int64_t sy = F((int64_t)G.ofy + (int64_t)G.ir[2] * div);
    push_sxy(LmG(1, (int32_t)(sx >> 16)), LmG(2, (int32_t)(sy >> 16)));
    G.mac[0] = (int32_t)sy;

    if (last) {
        int64_t d = F((int64_t)G.dqb + (int64_t)G.dqa * div);
        G.mac[0] = (int32_t)d;
        G.ir[0] = LmH((int32_t)(d >> 12));
    }
}

/* [MAC] = MAC + (FC - MAC) * IR0, con los valores sin desplazar */
static void interpolate(int64_t in1, int64_t in2, int64_t in3, int sh, bool lm)
{
    set_mac_ir(1, ((int64_t)G.fc[0] << 12) - in1, sh, false);
    set_mac_ir(2, ((int64_t)G.fc[1] << 12) - in2, sh, false);
    set_mac_ir(3, ((int64_t)G.fc[2] << 12) - in3, sh, false);
    set_mac_ir(1, (int64_t)G.ir[1] * G.ir[0] + in1, sh, lm);
    set_mac_ir(2, (int64_t)G.ir[2] * G.ir[0] + in2, sh, lm);
    set_mac_ir(3, (int64_t)G.ir[3] * G.ir[0] + in3, sh, lm);
}

static void light(int vi, int sh, bool lm) { mat_vec(G.llm, G.v[vi], NULL, sh, lm); }
static void color_from_ir(int sh, bool lm) { mat_vec(G.lcm, &G.ir[1], G.bk, sh, lm); }

static void rgb_times_ir(int64_t out[3])
{
    out[0] = ((int64_t)G.rgbc[0] * G.ir[1]) << 4;
    out[1] = ((int64_t)G.rgbc[1] * G.ir[2]) << 4;
    out[2] = ((int64_t)G.rgbc[2] * G.ir[3]) << 4;
}

static void ncs(int vi, int sh, bool lm)
{
    light(vi, sh, lm);
    color_from_ir(sh, lm);
    push_color();
}

static void ncc(int vi, int sh, bool lm)
{
    light(vi, sh, lm);
    color_from_ir(sh, lm);
    int64_t m[3];
    rgb_times_ir(m);
    set_mac_ir(1, m[0], sh, lm);
    set_mac_ir(2, m[1], sh, lm);
    set_mac_ir(3, m[2], sh, lm);
    push_color();
}

static void ncd(int vi, int sh, bool lm)
{
    light(vi, sh, lm);
    color_from_ir(sh, lm);
    int64_t m[3];
    rgb_times_ir(m);
    interpolate(m[0], m[1], m[2], sh, lm);
    push_color();
}

static void mvmva(uint32_t cmd, int sh, bool lm)
{
    int mx = (cmd >> 17) & 3, vv = (cmd >> 15) & 3, cv = (cmd >> 13) & 3;
    int16_t m[3][3];
    switch (mx) {
    case 0: memcpy(m, G.rt, sizeof(m)); break;
    case 1: memcpy(m, G.llm, sizeof(m)); break;
    case 2: memcpy(m, G.lcm, sizeof(m)); break;
    default: /* matriz "basura" del hardware */
        m[0][0] = (int16_t)(-(G.rgbc[0] << 4)); m[0][1] = (int16_t)(G.rgbc[0] << 4); m[0][2] = G.ir[0];
        m[1][0] = m[1][1] = m[1][2] = G.rt[0][2];
        m[2][0] = m[2][1] = m[2][2] = G.rt[1][1];
        break;
    }
    int16_t v[3];
    if (vv < 3) memcpy(v, G.v[vv], sizeof(v));
    else { v[0] = G.ir[1]; v[1] = G.ir[2]; v[2] = G.ir[3]; }

    const int32_t *t = cv == 0 ? G.tr : cv == 1 ? G.bk : cv == 2 ? G.fc : NULL;
    if (cv == 2) {
        /* error del hardware: la primera columna con FC sólo afecta a FLAG */
        for (int i = 0; i < 3; i++) {
            int64_t a = A(i + 1, ((int64_t)t[i] << 12) + (int64_t)m[i][0] * v[0]);
            (void)LmB(i + 1, (int32_t)(a >> sh), false);
            int64_t x = A(i + 1, (int64_t)m[i][1] * v[1]);
            x = A(i + 1, x + (int64_t)m[i][2] * v[2]);
            G.mac[i + 1] = (int32_t)(x >> sh);
            G.ir[i + 1] = LmB(i + 1, G.mac[i + 1], lm);
        }
    } else {
        mat_vec(m, v, t, sh, lm);
    }
}

/* ---------------------------------------------------------------- */

void gte_command(uint32_t cmd)
{
    int sh = (cmd & (1u << 19)) ? 12 : 0;
    bool lm = cmd & (1u << 10);
    G.flag = 0;
    G.commands++;

    switch (cmd & 0x3F) {
    case 0x01: rtp(0, sh, lm, true); break;                                    /* RTPS */
    case 0x30: rtp(0, sh, lm, false); rtp(1, sh, lm, false); rtp(2, sh, lm, true); break; /* RTPT */
    case 0x06: {                                                                /* NCLIP */
        int64_t s = (int64_t)G.sxy[0][0] * G.sxy[1][1] + (int64_t)G.sxy[1][0] * G.sxy[2][1]
                  + (int64_t)G.sxy[2][0] * G.sxy[0][1] - (int64_t)G.sxy[0][0] * G.sxy[2][1]
                  - (int64_t)G.sxy[1][0] * G.sxy[0][1] - (int64_t)G.sxy[2][0] * G.sxy[1][1];
        G.mac[0] = (int32_t)F(s);
        break;
    }
    case 0x0C: {                                                                /* OP */
        int64_t i1 = G.ir[1], i2 = G.ir[2], i3 = G.ir[3];
        int64_t d1 = G.rt[0][0], d2 = G.rt[1][1], d3 = G.rt[2][2];
        set_mac_ir(1, i3 * d2 - i2 * d3, sh, lm);
        set_mac_ir(2, i1 * d3 - i3 * d1, sh, lm);
        set_mac_ir(3, i2 * d1 - i1 * d2, sh, lm);
        break;
    }
    case 0x10:                                                                  /* DPCS */
        interpolate((int64_t)G.rgbc[0] << 16, (int64_t)G.rgbc[1] << 16, (int64_t)G.rgbc[2] << 16, sh, lm);
        push_color();
        break;
    case 0x11:                                                                  /* INTPL */
        interpolate((int64_t)G.ir[1] << 12, (int64_t)G.ir[2] << 12, (int64_t)G.ir[3] << 12, sh, lm);
        push_color();
        break;
    case 0x12: mvmva(cmd, sh, lm); break;                                       /* MVMVA */
    case 0x13: ncd(0, sh, lm); break;                                           /* NCDS */
    case 0x14: {                                                                /* CDP */
        color_from_ir(sh, lm);
        int64_t m[3];
        rgb_times_ir(m);
        interpolate(m[0], m[1], m[2], sh, lm);
        push_color();
        break;
    }
    case 0x16: ncd(0, sh, lm); ncd(1, sh, lm); ncd(2, sh, lm); break;           /* NCDT */
    case 0x1B: ncc(0, sh, lm); break;                                           /* NCCS */
    case 0x1C: {                                                                /* CC */
        color_from_ir(sh, lm);
        int64_t m[3];
        rgb_times_ir(m);
        set_mac_ir(1, m[0], sh, lm);
        set_mac_ir(2, m[1], sh, lm);
        set_mac_ir(3, m[2], sh, lm);
        push_color();
        break;
    }
    case 0x1E: ncs(0, sh, lm); break;                                           /* NCS */
    case 0x20: ncs(0, sh, lm); ncs(1, sh, lm); ncs(2, sh, lm); break;           /* NCT */
    case 0x28: {                                                                /* SQR */
        int64_t i1 = G.ir[1], i2 = G.ir[2], i3 = G.ir[3];
        set_mac_ir(1, i1 * i1, sh, lm);
        set_mac_ir(2, i2 * i2, sh, lm);
        set_mac_ir(3, i3 * i3, sh, lm);
        break;
    }
    case 0x29: {                                                                /* DCPL */
        int64_t m[3];
        rgb_times_ir(m);
        interpolate(m[0], m[1], m[2], sh, lm);
        push_color();
        break;
    }
    case 0x2A:                                                                  /* DPCT */
        for (int k = 0; k < 3; k++) {
            interpolate((int64_t)G.rgb[0][0] << 16, (int64_t)G.rgb[0][1] << 16, (int64_t)G.rgb[0][2] << 16, sh, lm);
            push_color();
        }
        break;
    case 0x2D: {                                                                /* AVSZ3 */
        int64_t s = (int64_t)G.zsf3 * ((int64_t)G.sz[1] + G.sz[2] + G.sz[3]);
        G.mac[0] = (int32_t)F(s);
        G.otz = LmD(s >> 12);
        break;
    }
    case 0x2E: {                                                                /* AVSZ4 */
        int64_t s = (int64_t)G.zsf4 * ((int64_t)G.sz[0] + G.sz[1] + G.sz[2] + G.sz[3]);
        G.mac[0] = (int32_t)F(s);
        G.otz = LmD(s >> 12);
        break;
    }
    case 0x3D: {                                                                /* GPF */
        int64_t i0 = G.ir[0];
        int64_t i1 = G.ir[1], i2 = G.ir[2], i3 = G.ir[3];
        set_mac_ir(1, i0 * i1, sh, lm);
        set_mac_ir(2, i0 * i2, sh, lm);
        set_mac_ir(3, i0 * i3, sh, lm);
        push_color();
        break;
    }
    case 0x3E: {                                                                /* GPL */
        int64_t i0 = G.ir[0];
        int64_t i1 = G.ir[1], i2 = G.ir[2], i3 = G.ir[3];
        set_mac_ir(1, ((int64_t)G.mac[1] << sh) + i0 * i1, sh, lm);
        set_mac_ir(2, ((int64_t)G.mac[2] << sh) + i0 * i2, sh, lm);
        set_mac_ir(3, ((int64_t)G.mac[3] << sh) + i0 * i3, sh, lm);
        push_color();
        break;
    }
    case 0x3F: ncc(0, sh, lm); ncc(1, sh, lm); ncc(2, sh, lm); break;           /* NCCT */
    default: break;
    }

    if (G.flag & 0x7F87E000u) G.flag |= 0x80000000u;
}

/* ---------------------------------------------------------------- */
/* Registros                                                        */

static inline uint32_t pack16(int16_t lo, int16_t hi) { return (uint16_t)lo | ((uint32_t)(uint16_t)hi << 16); }

static uint32_t orgb(void)
{
    uint32_t c[3];
    for (int i = 0; i < 3; i++) {
        int32_t v = G.ir[i + 1] >> 7;
        c[i] = (uint32_t)(v < 0 ? 0 : (v > 0x1F ? 0x1F : v));
    }
    return c[0] | (c[1] << 5) | (c[2] << 10);
}

uint32_t gte_read_data(uint32_t r)
{
    switch (r & 31) {
    case 0: case 2: case 4: return pack16(G.v[r / 2][0], G.v[r / 2][1]);
    case 1: case 3: case 5: return (uint32_t)(int32_t)G.v[r / 2][2];
    case 6: return G.rgbc[0] | (G.rgbc[1] << 8) | (G.rgbc[2] << 16) | ((uint32_t)G.rgbc[3] << 24);
    case 7: return G.otz;
    case 8: case 9: case 10: case 11: return (uint32_t)(int32_t)G.ir[r - 8];
    case 12: case 13: case 14: return pack16(G.sxy[r - 12][0], G.sxy[r - 12][1]);
    case 15: return pack16(G.sxy[2][0], G.sxy[2][1]);
    case 16: case 17: case 18: case 19: return G.sz[r - 16];
    case 20: case 21: case 22:
        return G.rgb[r - 20][0] | (G.rgb[r - 20][1] << 8) | (G.rgb[r - 20][2] << 16) | ((uint32_t)G.rgb[r - 20][3] << 24);
    case 23: return G.res1;
    case 24: case 25: case 26: case 27: return (uint32_t)G.mac[r - 24];
    case 28: case 29: return orgb();
    case 30: return G.lzcs;
    default: return G.lzcr;
    }
}

void gte_write_data(uint32_t r, uint32_t v)
{
    switch (r & 31) {
    case 0: case 2: case 4: G.v[r / 2][0] = (int16_t)v; G.v[r / 2][1] = (int16_t)(v >> 16); break;
    case 1: case 3: case 5: G.v[r / 2][2] = (int16_t)v; break;
    case 6: G.rgbc[0] = (uint8_t)v; G.rgbc[1] = (uint8_t)(v >> 8); G.rgbc[2] = (uint8_t)(v >> 16); G.rgbc[3] = (uint8_t)(v >> 24); break;
    case 7: G.otz = (uint16_t)v; break;
    case 8: case 9: case 10: case 11: G.ir[r - 8] = (int16_t)v; break;
    case 12: case 13: case 14: G.sxy[r - 12][0] = (int16_t)v; G.sxy[r - 12][1] = (int16_t)(v >> 16); break;
    case 15: push_sxy((int16_t)v, (int16_t)(v >> 16)); break;
    case 16: case 17: case 18: case 19: G.sz[r - 16] = (uint16_t)v; break;
    case 20: case 21: case 22:
        G.rgb[r - 20][0] = (uint8_t)v; G.rgb[r - 20][1] = (uint8_t)(v >> 8);
        G.rgb[r - 20][2] = (uint8_t)(v >> 16); G.rgb[r - 20][3] = (uint8_t)(v >> 24);
        break;
    case 23: G.res1 = v; break;
    case 24: case 25: case 26: case 27: G.mac[r - 24] = (int32_t)v; break;
    case 28:
        G.ir[1] = (int16_t)((v & 0x1F) * 0x80);
        G.ir[2] = (int16_t)(((v >> 5) & 0x1F) * 0x80);
        G.ir[3] = (int16_t)(((v >> 10) & 0x1F) * 0x80);
        break;
    case 29: break;
    case 30: {
        G.lzcs = v;
        uint32_t x = ((int32_t)v < 0) ? ~v : v;
        uint32_t n = 0;
        while (n < 32 && !(x & 0x80000000u)) { x <<= 1; n++; }
        G.lzcr = n;
        break;
    }
    default: break;
    }
}

static void write_matrix(int16_t m[3][3], uint32_t idx, uint32_t v)
{
    int16_t lo = (int16_t)v, hi = (int16_t)(v >> 16);
    switch (idx) {
    case 0: m[0][0] = lo; m[0][1] = hi; break;
    case 1: m[0][2] = lo; m[1][0] = hi; break;
    case 2: m[1][1] = lo; m[1][2] = hi; break;
    case 3: m[2][0] = lo; m[2][1] = hi; break;
    default: m[2][2] = lo; break;
    }
}

static uint32_t read_matrix(const int16_t m[3][3], uint32_t idx)
{
    switch (idx) {
    case 0: return pack16(m[0][0], m[0][1]);
    case 1: return pack16(m[0][2], m[1][0]);
    case 2: return pack16(m[1][1], m[1][2]);
    case 3: return pack16(m[2][0], m[2][1]);
    default: return (uint32_t)(int32_t)m[2][2];
    }
}

uint32_t gte_read_ctrl(uint32_t r)
{
    r &= 31;
    if (r < 5) return read_matrix(G.rt, r);
    if (r < 8) return (uint32_t)G.tr[r - 5];
    if (r < 13) return read_matrix(G.llm, r - 8);
    if (r < 16) return (uint32_t)G.bk[r - 13];
    if (r < 21) return read_matrix(G.lcm, r - 16);
    if (r < 24) return (uint32_t)G.fc[r - 21];
    switch (r) {
    case 24: return (uint32_t)G.ofx;
    case 25: return (uint32_t)G.ofy;
    case 26: return (uint32_t)(int32_t)(int16_t)G.h;   /* el hardware la lee con signo */
    case 27: return (uint32_t)(int32_t)G.dqa;
    case 28: return (uint32_t)G.dqb;
    case 29: return (uint32_t)(int32_t)G.zsf3;
    case 30: return (uint32_t)(int32_t)G.zsf4;
    default: return G.flag;
    }
}

void gte_write_ctrl(uint32_t r, uint32_t v)
{
    r &= 31;
    if (r < 5) { write_matrix(G.rt, r, v); return; }
    if (r < 8) { G.tr[r - 5] = (int32_t)v; return; }
    if (r < 13) { write_matrix(G.llm, r - 8, v); return; }
    if (r < 16) { G.bk[r - 13] = (int32_t)v; return; }
    if (r < 21) { write_matrix(G.lcm, r - 16, v); return; }
    if (r < 24) { G.fc[r - 21] = (int32_t)v; return; }
    switch (r) {
    case 24: G.ofx = (int32_t)v; break;
    case 25: G.ofy = (int32_t)v; break;
    case 26: G.h = (uint16_t)v; break;
    case 27: G.dqa = (int16_t)v; break;
    case 28: G.dqb = (int32_t)v; break;
    case 29: G.zsf3 = (int16_t)v; break;
    case 30: G.zsf4 = (int16_t)v; break;
    default:
        G.flag = v & 0x7FFFF000u;
        if (G.flag & 0x7F87E000u) G.flag |= 0x80000000u;
        break;
    }
}
