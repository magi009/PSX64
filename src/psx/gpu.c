/*
 * gpu.c - GPU de la PlayStation por software.
 *
 * Implementa los comandos GP0/GP1 que usan la BIOS y los juegos:
 * polígonos (planos/Gouraud, con o sin textura de 4/8/15 bits, CLUT,
 * ventana de textura, semitransparencia), rectángulos, líneas y polilíneas,
 * relleno, copias y transferencias CPU<->VRAM, área de dibujo, desplazamiento
 * y bit de máscara. No hay dithering ni temporización de dibujo.
 *
 * Referencia: psx-spx (nocash), sección GPU.
 */
#include "gpu.h"
#include <stdlib.h>
#include <string.h>

static uint16_t *vram;
static const gpu_hw_ops_t *hw;   /* backend de hardware (o NULL) */
static uint16_t *tgt;            /* destino de dibujo en formato N64 (o NULL) */
static bool hw_dirty;            /* el hardware puede tener trabajo pendiente */
static uint32_t hw_prims;
static void tc_clear(void);

uint32_t gpu_prof_sync_ticks, gpu_prof_syncs, gpu_prof_conv, gpu_prof_evict, gpu_prof_inval;
#ifdef N64
#include <libdragon.h>
#endif
void gpu_hw_sync(void)
{
    if (hw && hw_dirty) {
#ifdef N64
        uint32_t t0 = C0_COUNT();
#endif
        if (hw->sync) hw->sync();
        hw_dirty = false;
        gpu_prof_syncs++;
#ifdef N64
        gpu_prof_sync_ticks += C0_COUNT() - t0;
#endif
    }
}

uint16_t *gpu_hw_target(void) { return tgt; }
uint32_t gpu_hw_prims_count(void) { return hw_prims; }

void gpu_set_hw(const gpu_hw_ops_t *ops)
{
    gpu_hw_sync();
    hw = ops;
    tgt = ops ? ops->target : NULL;
    hw_dirty = false;
    tc_clear();
    if (tgt && vram)   /* copiar lo que ya hay para no perder la imagen */
        for (int i = 0; i < VRAM_W * VRAM_H; i++) tgt[i] = gpu_ps1_to_n64(vram[i]);
}

static inline void hw_used(void) { hw_dirty = true; hw_prims++; }
static uint32_t hw_tex_prims;
uint32_t gpu_hw_tex_count(void) { return hw_tex_prims; }

static inline void hw_draw_state(gpu_hw_draw_t *d, bool semi, int semi_mode);

enum { T_NONE, T_TO_VRAM, T_FROM_VRAM, T_POLYLINE };

static struct {
    /* FIFO de comandos */
    uint32_t fifo[16];
    int n, need;
    uint32_t cmd;

    /* transferencias */
    int mode;
    int tx, ty, tw, th, cx, cy;
    uint32_t read_latch;

    /* polilíneas */
    bool pl_shaded, pl_semi, pl_expect_color;
    int32_t pl_x, pl_y;
    uint32_t pl_color, pl_next_color;

    /* estado de dibujo (E1..E6) */
    uint32_t texpage;            /* bits 0-11 de E1 */
    uint8_t tw_mx, tw_my, tw_ox, tw_oy;
    int16_t da_x1, da_y1, da_x2, da_y2;
    int16_t off_x, off_y;
    bool mask_set, mask_check;
    bool tex_disable_allowed;

    /* pantalla (GP1) */
    bool display_off;
    uint16_t disp_x, disp_y;
    uint16_t h1, h2, v1, v2;
    uint32_t dmode;              /* GP1(08) */
    uint32_t dma_dir;
    bool irq;
    bool odd;

    uint32_t gp0_count, prims, frames;
} g;

/* ---------------------------------------------------------------- */

bool gpu_init(void)
{
    if (!vram) vram = malloc(VRAM_W * VRAM_H * 2);
    if (!vram) return false;
    memset(vram, 0, VRAM_W * VRAM_H * 2);
    gpu_reset();
    return true;
}

uint16_t *gpu_vram(void) { return vram; }

static void reset_draw_state(void)
{
    g.texpage = 0;
    g.tw_mx = g.tw_my = g.tw_ox = g.tw_oy = 0;
    g.da_x1 = g.da_y1 = 0;
    g.da_x2 = g.da_y2 = 0;
    g.off_x = g.off_y = 0;
    g.mask_set = g.mask_check = false;
}

void gpu_reset(void)
{
    g.n = g.need = 0;
    g.mode = T_NONE;
    g.read_latch = 0;
    reset_draw_state();
    g.display_off = true;
    g.disp_x = g.disp_y = 0;
    g.h1 = 0x200; g.h2 = 0x200 + 256 * 10;
    g.v1 = 0x10; g.v2 = 0x10 + 240;
    g.dmode = 0;
    g.dma_dir = 0;
    g.irq = false;
    g.gp0_count = g.prims = 0;
    tc_clear();
}

uint32_t gpu_gp0_count(void) { return g.gp0_count; }
uint32_t gpu_prims_count(void) { return g.prims; }
uint32_t gpu_frame_count(void) { return g.frames; }

void gpu_vblank(void)
{
    g.odd = !g.odd;
    g.frames++;
}

/* ---------------------------------------------------------------- */
/* Píxeles                                                          */

static inline int sext11(uint32_t v) { return (int)((int32_t)(v << 21) >> 21); }

static inline int clamp31(int v) { return v > 31 ? 31 : (v < 0 ? 0 : v); }

static inline uint16_t blend(uint16_t b, uint16_t f, int mode)
{
    int br = b & 31, bg = (b >> 5) & 31, bb = (b >> 10) & 31;
    int fr = f & 31, fg = (f >> 5) & 31, fb = (f >> 10) & 31;
    int r, gg, bl;
    switch (mode) {
    case 0: r = (br + fr) >> 1; gg = (bg + fg) >> 1; bl = (bb + fb) >> 1; break;
    case 1: r = clamp31(br + fr); gg = clamp31(bg + fg); bl = clamp31(bb + fb); break;
    case 2: r = clamp31(br - fr); gg = clamp31(bg - fg); bl = clamp31(bb - fb); break;
    default: r = clamp31(br + (fr >> 2)); gg = clamp31(bg + (fg >> 2)); bl = clamp31(bb + (fb >> 2)); break;
    }
    return (uint16_t)(r | (gg << 5) | (bl << 10));
}

static inline void put(int x, int y, uint16_t c, bool semi, int semi_mode)
{
    int i = (y & 511) * VRAM_W + (x & 1023);
    if (tgt) {
        uint16_t bg = gpu_n64_to_ps1(tgt[i]);
        if (g.mask_check && (bg & 0x8000)) return;
        uint16_t m = c & 0x8000;
        if (semi) c = blend(bg, c, semi_mode);
        tgt[i] = gpu_ps1_to_n64((uint16_t)((c & 0x7FFF) | m | (g.mask_set ? 0x8000 : 0)));
        return;
    }
    uint16_t *p = &vram[i];
    if (g.mask_check && (*p & 0x8000)) return;
    uint16_t m = c & 0x8000;
    if (semi) c = blend(*p, c, semi_mode);
    *p = (uint16_t)((c & 0x7FFF) | m | (g.mask_set ? 0x8000 : 0));
}

static inline uint16_t rgb24_to_15(uint32_t c)
{
    return (uint16_t)(((c >> 3) & 0x1F) | (((c >> 11) & 0x1F) << 5) | (((c >> 19) & 0x1F) << 10));
}

/* Lectura de textura con ventana y CLUT */
typedef struct {
    int tpx, tpy, depth;     /* página de textura */
    int clx, cly;            /* CLUT */
} texinfo_t;

static inline uint16_t texel(const texinfo_t *t, int u, int v)
{
    u &= 0xFF; v &= 0xFF;
    u = (u & ~(g.tw_mx * 8)) | ((g.tw_ox & g.tw_mx) * 8);
    v = (v & ~(g.tw_my * 8)) | ((g.tw_oy & g.tw_my) * 8);
    int row = ((t->tpy + v) & 511) * VRAM_W;
    switch (t->depth) {
    case 0: {
        uint16_t w = vram[row + ((t->tpx + (u >> 2)) & 1023)];
        int idx = (w >> ((u & 3) * 4)) & 0xF;
        return vram[(t->cly & 511) * VRAM_W + ((t->clx + idx) & 1023)];
    }
    case 1: {
        uint16_t w = vram[row + ((t->tpx + (u >> 1)) & 1023)];
        int idx = (w >> ((u & 1) * 8)) & 0xFF;
        return vram[(t->cly & 511) * VRAM_W + ((t->clx + idx) & 1023)];
    }
    default:
        return vram[row + ((t->tpx + u) & 1023)];
    }
}

static inline uint16_t modulate(uint16_t tx, int r, int gg, int b)
{
    int tr = clamp31(((tx & 31) * r) >> 7);
    int tg = clamp31((((tx >> 5) & 31) * gg) >> 7);
    int tb = clamp31((((tx >> 10) & 31) * b) >> 7);
    return (uint16_t)(tr | (tg << 5) | (tb << 10) | (tx & 0x8000));
}

static void texinfo_from_page(texinfo_t *t, uint32_t page, uint32_t clut)
{
    t->tpx = (page & 0xF) * 64;
    t->tpy = ((page >> 4) & 1) * 256;
    t->depth = (page >> 7) & 3;
    t->clx = (clut & 0x3F) * 16;
    t->cly = (clut >> 6) & 0x1FF;
}

/* ---------------------------------------------------------------- */
/* Caché de texturas para el hardware                               */
/*
 * Cada entrada es una página de textura (256x256) con su CLUT, convertida a
 * RGBA5551 por bloques de 32x32 sólo cuando se usan. Variantes:
 *   0: visible todo texel != 0
 *   1: sólo los opacos (bit 15 = 0)        } primitivas semitransparentes:
 *   2: sólo los semitransparentes (bit 15) } dos pasadas
 * Se invalida cuando se escribe en la VRAM de la página o de su CLUT.
 */
#ifdef N64
#include <libdragon.h>
#define TC_FLUSH(p, n) data_cache_hit_writeback((p), (n))
#else
#define TC_FLUSH(p, n) ((void)(p), (void)(n))
#endif
#define TC_ENTRIES 8

typedef struct {
    bool used;
    uint32_t key, lru, tw;
    uint64_t valid;          /* bloques de 32x32 ya convertidos */
    texinfo_t t;
    int variant;
    uint16_t *texels;
} tc_entry_t;

static tc_entry_t tc[TC_ENTRIES];
static uint32_t tc_tick;
static bool tc_nomem;

static void tc_clear(void)
{
    for (int i = 0; i < TC_ENTRIES; i++) { tc[i].used = false; tc[i].valid = 0; }
}

static bool overlap1(int a0, int alen, int b0, int blen, int mod)
{
    /* intervalos [a0, a0+alen) y [b0, b0+blen) en un espacio circular */
    for (int k = -1; k <= 1; k++) {
        int s = a0 + k * mod;
        if (s < b0 + blen && b0 < s + alen) return true;
    }
    return false;
}

static void tc_invalidate(int x, int y, int w, int h)
{
    for (int i = 0; i < TC_ENTRIES; i++) {
        tc_entry_t *e = &tc[i];
        if (!e->used) continue;
        int pw = 64 << e->t.depth;           /* ancho en halfwords: 64/128/256 */
        if (pw > 256) pw = 256;
        bool hit = overlap1(e->t.tpx, pw, x, w, VRAM_W) && overlap1(e->t.tpy, 256, y, h, VRAM_H);
        if (!hit && e->t.depth < 2)
            hit = overlap1(e->t.clx, e->t.depth ? 256 : 16, x, w, VRAM_W) && overlap1(e->t.cly, 1, y, h, VRAM_H);
        if (hit) { e->used = false; e->valid = 0; gpu_prof_inval++; }
    }
}

static tc_entry_t *tc_find(const texinfo_t *t, int variant)
{
    /* la ventana de textura se aplica al convertir: forma parte de la clave */
    uint32_t tw = (uint32_t)g.tw_mx | ((uint32_t)g.tw_my << 5) | ((uint32_t)g.tw_ox << 10) | ((uint32_t)g.tw_oy << 15);
    uint32_t key = (uint32_t)t->depth | ((uint32_t)(t->tpx >> 6) << 2) | ((uint32_t)(t->tpy >> 8) << 6)
                 | ((uint32_t)variant << 7);
    if (t->depth < 2) key |= ((uint32_t)(t->clx >> 4) << 9) | ((uint32_t)t->cly << 15);
    for (int i = 0; i < TC_ENTRIES; i++) {
        tc_entry_t *e = &tc[i];
        if (e->used && e->key == key && e->tw == tw) { e->lru = ++tc_tick; return e; }
    }
    /* víctima: una entrada libre con memoria; si no, pedir memoria para una
     * libre; si no, la de uso más antiguo */
    tc_entry_t *victim = NULL;
    for (int i = 0; i < TC_ENTRIES && !victim; i++)
        if (!tc[i].used && tc[i].texels) victim = &tc[i];
    for (int i = 0; i < TC_ENTRIES && !victim && !tc_nomem; i++)
        if (!tc[i].texels) {
            tc[i].texels = malloc(256 * 256 * 2);
            if (tc[i].texels) victim = &tc[i];
            else tc_nomem = true;
        }
    for (int i = 0; i < TC_ENTRIES; i++)
        if (!victim || (tc[i].texels && tc[i].lru < victim->lru)) victim = tc[i].texels ? &tc[i] : victim;
    if (!victim || !victim->texels) { gpu_tex_stat[GPU_TEX_NOMEM]++; return NULL; }
    /* el RDP lee las texturas de la RAM más tarde: antes de reutilizar una
     * página en uso hay que esperar a que termine lo ya encargado */
    if (victim->used) { gpu_hw_sync(); gpu_prof_evict++; }
    victim->used = true;
    victim->key = key;
    victim->tw = tw;
    victim->lru = ++tc_tick;
    victim->valid = 0;
    victim->t = *t;
    if (t->depth == 2) victim->t.clx = victim->t.cly = 0;
    victim->variant = variant;
    return victim;
}

static void tc_convert_block(tc_entry_t *e, int bx, int by)
{
    gpu_prof_conv++;
    for (int j = 0; j < 32; j++) {
        int v = by * 32 + j;
        uint16_t *row = &e->texels[v * 256 + bx * 32];
        for (int i = 0; i < 32; i++) {
            uint16_t c = texel(&e->t, bx * 32 + i, v);
            bool vis = c != 0;
            if (e->variant == 1) vis = vis && !(c & 0x8000);
            else if (e->variant == 2) vis = vis && (c & 0x8000);
            row[i] = vis ? (uint16_t)(gpu_ps1_to_n64(c & 0x7FFF) | 1) : 0;
        }
        TC_FLUSH(row, 64);
    }
}

/* Prepara la zona u0..u1, v0..v1 de la textura; NULL si no hay memoria */
static bool tc_get(const texinfo_t *t, int variant, int u0, int v0, int u1, int v1, gpu_hw_tex_t *out)
{
    tc_entry_t *e = tc_find(t, variant);
    if (!e) return false;
    for (int by = v0 >> 5; by <= v1 >> 5; by++)
        for (int bx = u0 >> 5; bx <= u1 >> 5; bx++) {
            uint64_t bit = 1ull << (by * 8 + bx);
            if (!(e->valid & bit)) { tc_convert_block(e, bx, by); e->valid |= bit; }
        }
    out->texels = e->texels;
    out->u0 = u0; out->v0 = v0; out->u1 = u1; out->v1 = v1;
    return true;
}

/* Estadística de primitivas con textura: ver gpu.h */
uint32_t gpu_tex_stat[GPU_TEX_STATS];

/* Reservar la caché de antemano (antes que el recompilador se quede la memoria) */
int gpu_tex_cache_init(int max_pages)
{
    int n = 0;
    for (int i = 0; i < TC_ENTRIES && n < max_pages; i++) {
        if (!tc[i].texels) tc[i].texels = malloc(256 * 256 * 2);
        if (tc[i].texels) n++;
    }
    tc_nomem = true;   /* no pedir más memoria durante el juego */
    return n;
}

static inline bool hw_tex_ok(void)
{
    /* el bit de máscara al escribir (E6.0) se ignora en el hardware; si hay que
     * respetar la máscara existente (E6.1), por software */
    if (!hw) return false;
    if (g.mask_check) { gpu_tex_stat[GPU_TEX_MASK]++; return false; }
    return true;
}

/* ---------------------------------------------------------------- */
/* Triángulos                                                       */

typedef struct { int x, y, r, g, b, u, v; } vtx_t;

typedef struct {
    bool shaded, textured, raw, semi;
    int semi_mode;
    texinfo_t tex;
} prim_t;

static inline int64_t edge(const vtx_t *a, const vtx_t *b, int px, int py)
{
    return (int64_t)(b->x - a->x) * (py - a->y) - (int64_t)(b->y - a->y) * (px - a->x);
}

static inline bool top_left(const vtx_t *a, const vtx_t *b)
{
    int dy = b->y - a->y, dx = b->x - a->x;
    return dy < 0 || (dy == 0 && dx > 0);
}

/* gradiente 16.16 de un atributo */
static void grad(int a0, int a1, int a2, const vtx_t *v0, const vtx_t *v1, const vtx_t *v2,
                 int64_t area, int32_t *ddx, int32_t *ddy)
{
    int64_t nx = (int64_t)a0 * (v1->y - v2->y) + (int64_t)a1 * (v2->y - v0->y) + (int64_t)a2 * (v0->y - v1->y);
    int64_t ny = (int64_t)a0 * (v2->x - v1->x) + (int64_t)a1 * (v0->x - v2->x) + (int64_t)a2 * (v1->x - v0->x);
    *ddx = (int32_t)((nx * 65536) / area);
    *ddy = (int32_t)((ny * 65536) / area);
}

static void draw_tri(const vtx_t *a, const vtx_t *b, const vtx_t *c, const prim_t *p)
{
    const vtx_t *v0 = a, *v1 = b, *v2 = c;
    int64_t area = edge(v0, v1, v2->x, v2->y);
    if (area == 0) return;

    if (hw && hw->triangle && !p->textured && !g.mask_check && !g.mask_set) {
        int minx = a->x, maxx = a->x, miny = a->y, maxy = a->y;
        const vtx_t *vv[2] = { b, c };
        for (int i = 0; i < 2; i++) {
            if (vv[i]->x < minx) minx = vv[i]->x;
            if (vv[i]->x > maxx) maxx = vv[i]->x;
            if (vv[i]->y < miny) miny = vv[i]->y;
            if (vv[i]->y > maxy) maxy = vv[i]->y;
        }
        if (maxx - minx >= 1024 || maxy - miny >= 512) return;
        gpu_hw_vtx_t hv[3] = {
            { a->x, a->y, (uint8_t)a->r, (uint8_t)a->g, (uint8_t)a->b, 0, 0 },
            { b->x, b->y, (uint8_t)b->r, (uint8_t)b->g, (uint8_t)b->b, 0, 0 },
            { c->x, c->y, (uint8_t)c->r, (uint8_t)c->g, (uint8_t)c->b, 0, 0 },
        };
        gpu_hw_draw_t d;
        hw_draw_state(&d, p->semi, p->semi_mode);
        if (hw->triangle(hv, p->shaded, &d)) { hw_used(); return; }
    }
    if (p->textured && hw_tex_ok() && hw->tex_triangle) {
        int minx = a->x, maxx = a->x, miny = a->y, maxy = a->y;
        int umin = a->u, umax = a->u, vmin = a->v, vmax = a->v;
        const vtx_t *vv[2] = { b, c };
        for (int i = 0; i < 2; i++) {
            if (vv[i]->x < minx) minx = vv[i]->x;
            if (vv[i]->x > maxx) maxx = vv[i]->x;
            if (vv[i]->y < miny) miny = vv[i]->y;
            if (vv[i]->y > maxy) maxy = vv[i]->y;
            if (vv[i]->u < umin) umin = vv[i]->u;
            if (vv[i]->u > umax) umax = vv[i]->u;
            if (vv[i]->v < vmin) vmin = vv[i]->v;
            if (vv[i]->v > vmax) vmax = vv[i]->v;
        }
        if (maxx - minx >= 1024 || maxy - miny >= 512) return;
        gpu_hw_vtx_t hv[3] = {
            { a->x, a->y, (uint8_t)a->r, (uint8_t)a->g, (uint8_t)a->b, a->u, a->v },
            { b->x, b->y, (uint8_t)b->r, (uint8_t)b->g, (uint8_t)b->b, b->u, b->v },
            { c->x, c->y, (uint8_t)c->r, (uint8_t)c->g, (uint8_t)c->b, c->u, c->v },
        };
        gpu_hw_tex_t tx = { 0 };
        gpu_hw_draw_t d;
        if (!p->semi) {
            hw_draw_state(&d, false, 0);
            if (tc_get(&p->tex, 0, umin, vmin, umax, vmax, &tx) &&
                hw->tex_triangle(hv, p->shaded, p->raw, &tx, &d)) { hw_used(); hw_tex_prims++; gpu_tex_stat[GPU_TEX_HW]++; return; }
            if (tx.texels) gpu_tex_stat[GPU_TEX_BIG]++;
        } else {
            hw_draw_state(&d, false, 0);
            if (tc_get(&p->tex, 1, umin, vmin, umax, vmax, &tx) &&
                hw->tex_triangle(hv, p->shaded, p->raw, &tx, &d)) {
                hw_draw_state(&d, true, p->semi_mode);
                if (tc_get(&p->tex, 2, umin, vmin, umax, vmax, &tx))
                    hw->tex_triangle(hv, p->shaded, p->raw, &tx, &d);
                hw_used(); hw_tex_prims++; gpu_tex_stat[GPU_TEX_HW]++;
                return;
            }
            if (tx.texels) gpu_tex_stat[GPU_TEX_BIG]++;
        }
    }
    gpu_hw_sync();
    if (area < 0) { const vtx_t *t = v1; v1 = v2; v2 = t; area = -area; }

    int minx = v0->x, maxx = v0->x, miny = v0->y, maxy = v0->y;
    const vtx_t *vs[2] = { v1, v2 };
    for (int i = 0; i < 2; i++) {
        if (vs[i]->x < minx) minx = vs[i]->x;
        if (vs[i]->x > maxx) maxx = vs[i]->x;
        if (vs[i]->y < miny) miny = vs[i]->y;
        if (vs[i]->y > maxy) maxy = vs[i]->y;
    }
    if (maxx - minx >= 1024 || maxy - miny >= 512) return;  /* límite del hardware */
    if (minx < g.da_x1) minx = g.da_x1;
    if (miny < g.da_y1) miny = g.da_y1;
    if (maxx > g.da_x2) maxx = g.da_x2;
    if (maxy > g.da_y2) maxy = g.da_y2;
    if (minx > maxx || miny > maxy) return;

    int b0 = top_left(v1, v2) ? 0 : -1;
    int b1 = top_left(v2, v0) ? 0 : -1;
    int b2 = top_left(v0, v1) ? 0 : -1;

    /* gradientes de atributos */
    int32_t drx = 0, dry = 0, dgx = 0, dgy = 0, dbx = 0, dby = 0, dux = 0, duy = 0, dvx = 0, dvy = 0;
    if (p->shaded) {
        grad(v0->r, v1->r, v2->r, v0, v1, v2, area, &drx, &dry);
        grad(v0->g, v1->g, v2->g, v0, v1, v2, area, &dgx, &dgy);
        grad(v0->b, v1->b, v2->b, v0, v1, v2, area, &dbx, &dby);
    }
    if (p->textured) {
        grad(v0->u, v1->u, v2->u, v0, v1, v2, area, &dux, &duy);
        grad(v0->v, v1->v, v2->v, v0, v1, v2, area, &dvx, &dvy);
    }

    /* funciones de arista: pasos por x e y */
    int32_t e0dx = -(v2->y - v1->y), e0dy = v2->x - v1->x;
    int32_t e1dx = -(v0->y - v2->y), e1dy = v0->x - v2->x;
    int32_t e2dx = -(v1->y - v0->y), e2dy = v1->x - v0->x;
    int32_t w0r = (int32_t)edge(v1, v2, minx, miny);
    int32_t w1r = (int32_t)edge(v2, v0, minx, miny);
    int32_t w2r = (int32_t)edge(v0, v1, minx, miny);

    int dx0 = minx - v0->x, dy0 = miny - v0->y;
    int32_t rr = (v0->r << 16) + drx * dx0 + dry * dy0 + 0x8000;
    int32_t gr = (v0->g << 16) + dgx * dx0 + dgy * dy0 + 0x8000;
    int32_t br = (v0->b << 16) + dbx * dx0 + dby * dy0 + 0x8000;
    int32_t ur = (v0->u << 16) + dux * dx0 + duy * dy0 + 0x8000;
    int32_t vr = (v0->v << 16) + dvx * dx0 + dvy * dy0 + 0x8000;

    uint16_t flat = (uint16_t)((v0->r >> 3) | ((v0->g >> 3) << 5) | ((v0->b >> 3) << 10));

    for (int y = miny; y <= maxy; y++) {
        int32_t w0 = w0r, w1 = w1r, w2 = w2r;
        int32_t rc = rr, gc = gr, bc = br, uc = ur, vc = vr;
        for (int x = minx; x <= maxx; x++) {
            if (((w0 + b0) | (w1 + b1) | (w2 + b2)) >= 0) {
                int r = rc >> 16, gg = gc >> 16, bb = bc >> 16;
                if (!p->shaded) { r = v0->r; gg = v0->g; bb = v0->b; }
                if (p->textured) {
                    uint16_t t = texel(&p->tex, uc >> 16, vc >> 16);
                    if (t) {
                        if (!p->raw) t = modulate(t, r, gg, bb);
                        put(x, y, t, p->semi && (t & 0x8000), p->semi_mode);
                    }
                } else {
                    uint16_t col = p->shaded ? (uint16_t)((r >> 3) | ((gg >> 3) << 5) | ((bb >> 3) << 10)) : flat;
                    put(x, y, col, p->semi, p->semi_mode);
                }
            }
            w0 += e0dx; w1 += e1dx; w2 += e2dx;
            rc += drx; gc += dgx; bc += dbx; uc += dux; vc += dvx;
        }
        w0r += e0dy; w1r += e1dy; w2r += e2dy;
        rr += dry; gr += dgy; br += dby; ur += duy; vr += dvy;
    }
}

static void set_color(vtx_t *v, uint32_t c)
{
    v->r = c & 0xFF; v->g = (c >> 8) & 0xFF; v->b = (c >> 16) & 0xFF;
}

static void cmd_polygon(void)
{
    uint32_t op = g.cmd;
    int nv = (op & 8) ? 4 : 3;
    prim_t p;
    p.shaded = op & 0x10;
    p.textured = op & 4;
    p.raw = op & 1;
    p.semi = op & 2;
    vtx_t v[4];
    int k = 0;
    uint32_t clut = 0, page = g.texpage;
    for (int i = 0; i < nv; i++) {
        if (i == 0 || !p.shaded) set_color(&v[i], g.fifo[0]);
        else set_color(&v[i], g.fifo[++k]);
        uint32_t xy = g.fifo[++k];
        v[i].x = sext11(xy & 0xFFFF) + g.off_x;
        v[i].y = sext11(xy >> 16) + g.off_y;
        if (p.textured) {
            uint32_t uv = g.fifo[++k];
            v[i].u = uv & 0xFF;
            v[i].v = (uv >> 8) & 0xFF;
            if (i == 0) clut = uv >> 16;
            if (i == 1) page = (uv >> 16) & 0x9FF;
        } else {
            v[i].u = v[i].v = 0;
        }
    }
    if (p.textured) {
        g.texpage = (g.texpage & ~0x9FFu) | page;   /* el polígono actualiza la página */
        texinfo_from_page(&p.tex, page, clut);
    }
    p.semi_mode = (int)((p.textured ? page : g.texpage) >> 5) & 3;
    if (!p.textured) p.raw = false;

    draw_tri(&v[0], &v[1], &v[2], &p);
    if (nv == 4) draw_tri(&v[1], &v[2], &v[3], &p);
    g.prims++;
}

/* ---------------------------------------------------------------- */
/* Rectángulos, líneas, relleno, copias                             */

static void cmd_rect(void)
{
    uint32_t op = g.cmd;
    int k = 1;
    uint32_t xy = g.fifo[k++];
    int x0 = sext11(xy & 0xFFFF) + g.off_x;
    int y0 = sext11(xy >> 16) + g.off_y;
    bool textured = op & 4, raw = op & 1, semi = op & 2;
    int u0 = 0, v0 = 0;
    texinfo_t t;
    if (textured) {
        uint32_t uv = g.fifo[k++];
        u0 = uv & 0xFF; v0 = (uv >> 8) & 0xFF;
        texinfo_from_page(&t, g.texpage, uv >> 16);
    }
    int w, h;
    switch ((op >> 3) & 3) {
    case 0: { uint32_t s = g.fifo[k++]; w = s & 0x3FF; h = (s >> 16) & 0x1FF; break; }
    case 1: w = h = 1; break;
    case 2: w = h = 8; break;
    default: w = h = 16; break;
    }
    int r = g.fifo[0] & 0xFF, gg = (g.fifo[0] >> 8) & 0xFF, bb = (g.fifo[0] >> 16) & 0xFF;
    uint16_t flat = (uint16_t)((r >> 3) | ((gg >> 3) << 5) | ((bb >> 3) << 10));
    int semi_mode = (int)(g.texpage >> 5) & 3;

    if (hw && hw->rect && !textured && !g.mask_check && !g.mask_set) {
        gpu_hw_draw_t d;
        hw_draw_state(&d, semi, semi_mode);
        if (hw->rect(x0, y0, w, h, (uint8_t)r, (uint8_t)gg, (uint8_t)bb, &d)) { hw_used(); g.prims++; return; }
    }
    if (textured && hw && (u0 + w > 256 || v0 + h > 256)) gpu_tex_stat[GPU_TEX_RANGE]++;
    else if (textured && hw_tex_ok() && hw->tex_rect && w > 0 && h > 0) {
        gpu_hw_tex_t tx = { 0 };
        gpu_hw_draw_t d;
        hw_draw_state(&d, false, 0);
        if (tc_get(&t, semi ? 1 : 0, u0, v0, u0 + w - 1, v0 + h - 1, &tx) &&
            hw->tex_rect(x0, y0, w, h, u0, v0, (uint8_t)r, (uint8_t)gg, (uint8_t)bb, raw, &tx, &d)) {
            if (semi) {
                hw_draw_state(&d, true, semi_mode);
                if (tc_get(&t, 2, u0, v0, u0 + w - 1, v0 + h - 1, &tx))
                    hw->tex_rect(x0, y0, w, h, u0, v0, (uint8_t)r, (uint8_t)gg, (uint8_t)bb, raw, &tx, &d);
            }
            hw_used(); hw_tex_prims++; g.prims++; gpu_tex_stat[GPU_TEX_HW]++;
            return;
        }
        if (tx.texels) gpu_tex_stat[GPU_TEX_BIG]++;
    }
    gpu_hw_sync();

    for (int y = 0; y < h; y++) {
        int py = y0 + y;
        if (py < g.da_y1 || py > g.da_y2) continue;
        for (int x = 0; x < w; x++) {
            int px = x0 + x;
            if (px < g.da_x1 || px > g.da_x2) continue;
            if (textured) {
                uint16_t tx = texel(&t, u0 + x, v0 + y);
                if (!tx) continue;
                if (!raw) tx = modulate(tx, r, gg, bb);
                put(px, py, tx, semi && (tx & 0x8000), semi_mode);
            } else {
                put(px, py, flat, semi, semi_mode);
            }
        }
    }
    g.prims++;
}

static void draw_line(int x0, int y0, uint32_t c0, int x1, int y1, uint32_t c1, bool shaded, bool semi)
{
    gpu_hw_sync();
    int dx = x1 - x0, dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    if (adx >= 1024 || ady >= 512) return;
    int steps = adx > ady ? adx : ady;
    int semi_mode = (int)(g.texpage >> 5) & 3;
    int r0 = c0 & 0xFF, g0 = (c0 >> 8) & 0xFF, b0 = (c0 >> 16) & 0xFF;
    int r1 = c1 & 0xFF, g1 = (c1 >> 8) & 0xFF, b1 = (c1 >> 16) & 0xFF;
    if (!shaded) { r1 = r0; g1 = g0; b1 = b0; }
    for (int i = 0; i <= steps; i++) {
        int x = steps ? x0 + (dx * i + (dx >= 0 ? steps / 2 : -steps / 2)) / steps : x0;
        int y = steps ? y0 + (dy * i + (dy >= 0 ? steps / 2 : -steps / 2)) / steps : y0;
        if (x < g.da_x1 || x > g.da_x2 || y < g.da_y1 || y > g.da_y2) continue;
        int r = steps ? r0 + (r1 - r0) * i / steps : r0;
        int gg = steps ? g0 + (g1 - g0) * i / steps : g0;
        int bb = steps ? b0 + (b1 - b0) * i / steps : b0;
        put(x, y, (uint16_t)((r >> 3) | ((gg >> 3) << 5) | ((bb >> 3) << 10)), semi, semi_mode);
    }
    g.prims++;
}

static void cmd_line(void)
{
    bool shaded = g.cmd & 0x10, semi = g.cmd & 2;
    uint32_t c0 = g.fifo[0] & 0xFFFFFF, c1 = c0;
    uint32_t p0 = g.fifo[1], p1;
    if (shaded) { c1 = g.fifo[2] & 0xFFFFFF; p1 = g.fifo[3]; }
    else p1 = g.fifo[2];
    draw_line(sext11(p0 & 0xFFFF) + g.off_x, sext11(p0 >> 16) + g.off_y, c0,
              sext11(p1 & 0xFFFF) + g.off_x, sext11(p1 >> 16) + g.off_y, c1, shaded, semi);
}

static void cmd_fill(void)
{
    uint32_t c24 = g.fifo[0];
    uint16_t c = rgb24_to_15(c24);
    int x = g.fifo[1] & 0x3F0, y = (g.fifo[1] >> 16) & 0x1FF;
    int w = ((g.fifo[2] & 0x3FF) + 0xF) & ~0xF, h = (g.fifo[2] >> 16) & 0x1FF;
    g.prims++;
    if (hw && hw->fill && x + w <= VRAM_W && y + h <= VRAM_H && w > 0 && h > 0) {
        if (hw->fill(x, y, w, h, (uint8_t)c24, (uint8_t)(c24 >> 8), (uint8_t)(c24 >> 16))) { hw_used(); return; }
    }
    gpu_hw_sync();
    uint16_t *dst = tgt ? tgt : vram;
    uint16_t v = tgt ? gpu_ps1_to_n64(c) : c;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            dst[((y + j) & 511) * VRAM_W + ((x + i) & 1023)] = v;
}

static void copy_buf(uint16_t *buf, int sx, int sy, int dx, int dy, int w, int h, bool n64fmt)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            uint16_t c = buf[((sy + j) & 511) * VRAM_W + ((sx + i) & 1023)];
            uint16_t *d = &buf[((dy + j) & 511) * VRAM_W + ((dx + i) & 1023)];
            uint16_t dm = n64fmt ? (*d & 1) : (*d & 0x8000);
            if (g.mask_check && dm) continue;
            *d = c | (g.mask_set ? (n64fmt ? 1 : 0x8000) : 0);
        }
}

static void cmd_copy(void)
{
    int sx = g.fifo[1] & 0x3FF, sy = (g.fifo[1] >> 16) & 0x1FF;
    int dx = g.fifo[2] & 0x3FF, dy = (g.fifo[2] >> 16) & 0x1FF;
    int w = (int)(((g.fifo[3] & 0xFFFF) - 1) & 0x3FF) + 1;
    int h = (int)((((g.fifo[3] >> 16) & 0xFFFF) - 1) & 0x1FF) + 1;
    gpu_hw_sync();
    tc_invalidate(dx, dy, w, h);
    copy_buf(vram, sx, sy, dx, dy, w, h, false);
    if (tgt) copy_buf(tgt, sx, sy, dx, dy, w, h, true);
}

static void start_transfer(int mode)
{
    gpu_hw_sync();
    g.tx = g.fifo[1] & 0x3FF;
    g.ty = (g.fifo[1] >> 16) & 0x1FF;
    g.tw = (int)(((g.fifo[2] & 0xFFFF) - 1) & 0x3FF) + 1;
    g.th = (int)((((g.fifo[2] >> 16) & 0xFFFF) - 1) & 0x1FF) + 1;
    g.cx = g.cy = 0;
    g.mode = mode;
    if (mode == T_TO_VRAM) tc_invalidate(g.tx, g.ty, g.tw, g.th);
}

static void transfer_pixel_in(uint16_t c)
{
    if (g.cy >= g.th) return;
    int i = ((g.ty + g.cy) & 511) * VRAM_W + ((g.tx + g.cx) & 1023);
    uint16_t *d = &vram[i];
    if (!(g.mask_check && (*d & 0x8000))) {
        *d = c | (g.mask_set ? 0x8000 : 0);
        if (tgt) tgt[i] = gpu_ps1_to_n64(*d);
    }
    if (++g.cx >= g.tw) { g.cx = 0; g.cy++; }
}

static uint16_t transfer_pixel_out(void)
{
    if (g.cy >= g.th) return 0;
    int i = ((g.ty + g.cy) & 511) * VRAM_W + ((g.tx + g.cx) & 1023);
    uint16_t c = tgt ? gpu_n64_to_ps1(tgt[i]) : vram[i];
    if (++g.cx >= g.tw) { g.cx = 0; g.cy++; }
    return c;
}

/* ---------------------------------------------------------------- */
/* GP0                                                              */

static int cmd_len(uint32_t op)
{
    if (op >= 0x20 && op <= 0x3F) {
        int nv = (op & 8) ? 4 : 3;
        return 1 + nv * (1 + ((op & 4) ? 1 : 0)) + ((op & 0x10) ? nv - 1 : 0);
    }
    if (op >= 0x40 && op <= 0x5F) return (op & 8) ? ((op & 0x10) ? 4 : 3) : ((op & 0x10) ? 4 : 3);
    if (op >= 0x60 && op <= 0x7F) return 2 + ((op & 4) ? 1 : 0) + (((op >> 3) & 3) == 0 ? 1 : 0);
    if (op >= 0x80 && op <= 0x9F) return 4;
    if (op >= 0xA0 && op <= 0xDF) return 3;
    if (op == 0x02) return 3;
    return 1;
}

static void execute(void)
{
    uint32_t op = g.cmd, v = g.fifo[0];
    if (op >= 0x20 && op <= 0x3F) { cmd_polygon(); return; }
    if (op >= 0x40 && op <= 0x5F) {
        cmd_line();
        if (op & 8) {  /* polilínea: seguir hasta el terminador */
            g.mode = T_POLYLINE;
            g.pl_shaded = op & 0x10;
            g.pl_semi = op & 2;
            uint32_t last = g.pl_shaded ? g.fifo[3] : g.fifo[2];
            g.pl_x = (int32_t)last;
            g.pl_color = g.pl_shaded ? (g.fifo[2] & 0xFFFFFF) : (g.fifo[0] & 0xFFFFFF);
            g.pl_expect_color = g.pl_shaded;
        }
        return;
    }
    if (op >= 0x60 && op <= 0x7F) { cmd_rect(); return; }
    if (op >= 0x80 && op <= 0x9F) { cmd_copy(); return; }
    if (op >= 0xA0 && op <= 0xBF) { start_transfer(T_TO_VRAM); return; }
    if (op >= 0xC0 && op <= 0xDF) { start_transfer(T_FROM_VRAM); return; }
    switch (op) {
    case 0x02: cmd_fill(); break;
    case 0x1F: g.irq = true; break;
    case 0xE1: g.texpage = (g.texpage & ~0x3FFFu) | (v & 0x3FFF); break;
    case 0xE2: g.tw_mx = v & 0x1F; g.tw_my = (v >> 5) & 0x1F;
               g.tw_ox = (v >> 10) & 0x1F; g.tw_oy = (v >> 15) & 0x1F; break;
    case 0xE3: g.da_x1 = v & 0x3FF; g.da_y1 = (v >> 10) & 0x1FF; break;
    case 0xE4: g.da_x2 = v & 0x3FF; g.da_y2 = (v >> 10) & 0x1FF; break;
    case 0xE5: g.off_x = (int16_t)sext11(v & 0x7FF); g.off_y = (int16_t)sext11((v >> 11) & 0x7FF); break;
    case 0xE6: g.mask_set = v & 1; g.mask_check = v & 2; break;
    default: break;
    }
}

static void gpu_gp0_body(uint32_t v)
{
    g.gp0_count++;

    if (g.mode == T_TO_VRAM) {
        transfer_pixel_in((uint16_t)v);
        transfer_pixel_in((uint16_t)(v >> 16));
        if (g.cy >= g.th) g.mode = T_NONE;
        return;
    }
    if (g.mode == T_POLYLINE) {
        if ((v & 0xF000F000u) == 0x50005000u) { g.mode = T_NONE; return; }
        if (g.pl_expect_color) {
            g.pl_next_color = v & 0xFFFFFF;
            g.pl_expect_color = false;
            return;
        }
        uint32_t c1 = g.pl_shaded ? g.pl_next_color : g.pl_color;
        uint32_t p0 = (uint32_t)g.pl_x;
        draw_line(sext11(p0 & 0xFFFF) + g.off_x, sext11(p0 >> 16) + g.off_y, g.pl_color,
                  sext11(v & 0xFFFF) + g.off_x, sext11(v >> 16) + g.off_y, c1, g.pl_shaded, g.pl_semi);
        g.pl_x = (int32_t)v;
        g.pl_color = c1;
        g.pl_expect_color = g.pl_shaded;
        return;
    }

    if (g.n == 0) {
        g.cmd = v >> 24;
        g.need = cmd_len(g.cmd);
    }
    g.fifo[g.n++] = v;
    if (g.n >= g.need) {
        execute();
        g.n = 0;
    }
}

uint32_t gpu_read(void)
{
    if (g.mode == T_FROM_VRAM) {
        uint32_t lo = transfer_pixel_out();
        uint32_t hi = transfer_pixel_out();
        if (g.cy >= g.th) g.mode = T_NONE;
        return lo | (hi << 16);
    }
    return g.read_latch;
}

/* ---------------------------------------------------------------- */
/* GP1 y GPUSTAT                                                    */

void gpu_gp1(uint32_t v)
{
    uint32_t cmd = (v >> 24) & 0x3F;
    switch (cmd) {
    case 0x00:
        g.n = 0; g.mode = T_NONE;
        reset_draw_state();
        g.display_off = true; g.dma_dir = 0; g.irq = false;
        g.disp_x = g.disp_y = 0;
        g.h1 = 0x200; g.h2 = 0x200 + 256 * 10; g.v1 = 0x10; g.v2 = 0x10 + 240;
        g.dmode = 0;
        break;
    case 0x01: g.n = 0; g.mode = T_NONE; break;
    case 0x02: g.irq = false; break;
    case 0x03: g.display_off = v & 1; break;
    case 0x04: g.dma_dir = v & 3; break;
    case 0x05: g.disp_x = v & 0x3FE; g.disp_y = (v >> 10) & 0x1FF; break;
    case 0x06: g.h1 = v & 0xFFF; g.h2 = (v >> 12) & 0xFFF; break;
    case 0x07: g.v1 = v & 0x3FF; g.v2 = (v >> 10) & 0x3FF; break;
    case 0x08: g.dmode = v & 0xFF; break;
    case 0x09: g.tex_disable_allowed = v & 1; break;
    default:
        if (cmd >= 0x10) {
            switch (v & 7) {
            case 2: g.read_latch = g.tw_mx | (g.tw_my << 5) | (g.tw_ox << 10) | (g.tw_oy << 15); break;
            case 3: g.read_latch = (uint32_t)g.da_x1 | ((uint32_t)g.da_y1 << 10); break;
            case 4: g.read_latch = (uint32_t)g.da_x2 | ((uint32_t)g.da_y2 << 10); break;
            case 5: g.read_latch = ((uint32_t)g.off_x & 0x7FF) | (((uint32_t)g.off_y & 0x7FF) << 11); break;
            case 7: g.read_latch = 2; break;
            default: break;
            }
        }
        break;
    }
}

uint32_t gpu_stat(void)
{
    uint32_t s = g.texpage & 0x7FF;
    if (g.mask_set) s |= 1u << 11;
    if (g.mask_check) s |= 1u << 12;
    s |= 1u << 13;
    if (g.texpage & 0x800) s |= 1u << 15;
    s |= ((g.dmode >> 6) & 1) << 16;
    s |= (g.dmode & 3) << 17;
    s |= ((g.dmode >> 2) & 1) << 19;
    s |= ((g.dmode >> 3) & 1) << 20;
    s |= ((g.dmode >> 4) & 1) << 21;
    s |= ((g.dmode >> 5) & 1) << 22;
    if (g.display_off) s |= 1u << 23;
    if (g.irq) s |= 1u << 24;
    s |= 1u << 26;                                   /* listo para comandos */
    if (g.mode == T_FROM_VRAM) s |= 1u << 27;        /* listo para enviar VRAM */
    s |= 1u << 28;                                   /* listo para DMA */
    switch (g.dma_dir) {
    case 1: s |= 1u << 25; break;
    case 2: s |= 1u << 25; break;
    case 3: if (g.mode == T_FROM_VRAM) s |= 1u << 25; break;
    default: break;
    }
    s |= g.dma_dir << 29;
    if (g.odd) s |= 1u << 31;
    return s;
}

void gpu_get_display(gpu_display_t *d)
{
    static const uint16_t widths[4] = { 256, 320, 512, 640 };
    d->enabled = !g.display_off;
    d->x = g.disp_x;
    d->y = g.disp_y;
    d->w = (g.dmode & 0x40) ? 368 : widths[g.dmode & 3];
    int lines = (int)g.v2 - (int)g.v1;
    if (lines <= 0 || lines > 256) lines = 240;
    if ((g.dmode & 0x24) == 0x24) lines *= 2;        /* 480 entrelazado */
    d->h = (uint16_t)lines;
    d->rgb24 = g.dmode & 0x10;
}

static inline void hw_draw_state(gpu_hw_draw_t *d, bool semi, int semi_mode)
{
    d->semi = semi;
    d->semi_mode = semi_mode;
    d->da_x1 = g.da_x1; d->da_y1 = g.da_y1;
    d->da_x2 = g.da_x2; d->da_y2 = g.da_y2;
}

/* Perfil: ciclos de CPU de la N64 gastados en comandos GP0 */
uint32_t gpu_prof_ticks;
void gpu_gp0(uint32_t v)
{
#ifdef N64
    uint32_t t0 = C0_COUNT();
    gpu_gp0_body(v);
    gpu_prof_ticks += C0_COUNT() - t0;
#else
    gpu_gp0_body(v);
#endif
}
