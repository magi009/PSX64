/*
 * gpu_rdp.c - Backend de la GPU de la PS1 sobre el RDP de la N64.
 *
 * El RDP dibuja en 'target', una VRAM de 1024x512 en formato RGBA5551.
 * Primero se aceleran las primitivas sin textura (las más costosas en la
 * intro y en muchos juegos): triángulos planos y Gouraud, rectángulos y
 * rellenos. Semitransparencia:
 *   modo 0 (B/2+F/2) -> mezcla con alfa 0,5
 *   modo 1 (B+F)     -> suma con alfa 1
 *   modo 3 (B+F/4)   -> suma con alfa 0,25
 *   modo 2 (B-F)     -> el RDP no resta: se aproxima con mezcla 0,5
 * Todo lo demás (texturas, líneas, máscara) lo dibuja gpu.c por software
 * sobre el mismo 'target', después de esperar al RDP.
 */
#include "gpu_rdp.h"
#include <string.h>

static surface_t target;       /* 1024x512: lo que se muestra / textura */
static surface_t draw_target;  /* misma memoria, 1023 de ancho: el RDP no
                                  admite destinos de 1024 con recorte automático */
static bool attached;
static int cur_mode = -1;
static int sc_x0 = -1, sc_y0, sc_x1, sc_y1;

static void ensure_attached(void)
{
    if (!attached) {
        rdpq_attach(&draw_target, NULL);
        attached = true;
        cur_mode = -1;
        sc_x0 = -1;
    }
}

static void set_scissor(int x0, int y0, int x1, int y1)
{
    if (x1 > VRAM_W - 1) x1 = VRAM_W - 1;
    if (y1 > VRAM_H) y1 = VRAM_H;
    if (x0 > x1) x0 = x1;
    if (y0 > y1) y0 = y1;
    if (x0 == sc_x0 && y0 == sc_y0 && x1 == sc_x1 && y1 == sc_y1) return;
    rdpq_set_scissor(x0, y0, x1, y1);
    sc_x0 = x0; sc_y0 = y0; sc_x1 = x1; sc_y1 = y1;
}

/* combiner: 0 = color por vértice (SHADE), 1 = color fijo (FLAT) */
static void set_mode(int combiner, bool semi, int smode)
{
    int key = combiner * 8 + (semi ? 1 + smode : 0);
    if (key == cur_mode) return;
    cur_mode = key;
    rdpq_set_mode_standard();
    rdpq_mode_combiner(combiner ? RDPQ_COMBINER_FLAT : RDPQ_COMBINER_SHADE);
    rdpq_mode_dithering(DITHER_NONE_NONE);
    if (semi) rdpq_mode_blender((smode == 1 || smode == 3) ? RDPQ_BLENDER_ADDITIVE : RDPQ_BLENDER_MULTIPLY);
    else rdpq_mode_blender(0);
}

static float semi_alpha(const gpu_hw_draw_t *d)
{
    if (!d->semi) return 1.0f;
    switch (d->semi_mode) {
    case 1: return 1.0f;
    case 3: return 0.25f;
    default: return 0.5f;
    }
}

static bool area_ok(const gpu_hw_draw_t *d)
{
    return d->da_x2 >= d->da_x1 && d->da_y2 >= d->da_y1;
}

static bool prdp_triangle(const gpu_hw_vtx_t v[3], bool shaded, const gpu_hw_draw_t *d)
{
    if (!area_ok(d)) return true;   /* área vacía: no se dibuja nada */
    ensure_attached();
    set_scissor(d->da_x1, d->da_y1, d->da_x2 + 1, d->da_y2 + 1);
    set_mode(0, d->semi, d->semi_mode);
    float a = semi_alpha(d);
    float f[3][6];
    for (int i = 0; i < 3; i++) {
        const gpu_hw_vtx_t *c = shaded ? &v[i] : &v[0];
        f[i][0] = (float)v[i].x;
        f[i][1] = (float)v[i].y;
        f[i][2] = c->r * (1.0f / 255.0f);
        f[i][3] = c->g * (1.0f / 255.0f);
        f[i][4] = c->b * (1.0f / 255.0f);
        f[i][5] = a;
    }
    rdpq_triangle(&TRIFMT_SHADE, f[0], f[1], f[2]);
    return true;
}

static bool prdp_rect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, const gpu_hw_draw_t *d)
{
    if (!area_ok(d) || w <= 0 || h <= 0) return true;
    ensure_attached();
    set_scissor(d->da_x1, d->da_y1, d->da_x2 + 1, d->da_y2 + 1);
    set_mode(1, d->semi, d->semi_mode);
    rdpq_set_prim_color(RGBA32(r, g, b, (uint8_t)(semi_alpha(d) * 255.0f)));
    rdpq_fill_rectangle(x, y, x + w, y + h);
    return true;
}

static bool prdp_fill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    if (x + w > VRAM_W - 1) return false;   /* toca la columna 1023: por software */
    ensure_attached();
    rdpq_set_mode_fill(RGBA32(r, g, b, 0));   /* alfa 0: bit de máscara limpio */
    cur_mode = -1;
    set_scissor(0, 0, VRAM_W, VRAM_H);
    rdpq_fill_rectangle(x, y, x + w, y + h);
    return true;
}

static void prdp_sync(void)
{
    if (attached) {
        rdpq_detach_wait();
        attached = false;
    } else {
        rspq_wait();
    }
}

static gpu_hw_ops_t ops = { prdp_triangle, prdp_rect, prdp_fill, prdp_sync, NULL };

bool gpu_rdp_init(void)
{
    void *buf = malloc_uncached_aligned(64, VRAM_W * VRAM_H * 2);
    if (!buf) return false;
    memset(buf, 0, VRAM_W * VRAM_H * 2);
    target = surface_make(buf, FMT_RGBA16, VRAM_W, VRAM_H, VRAM_W * 2);
    draw_target = surface_make(buf, FMT_RGBA16, VRAM_W - 1, VRAM_H, VRAM_W * 2);
    ops.target = (uint16_t *)buf;
    return true;
}

const gpu_hw_ops_t *gpu_rdp_ops(void) { return &ops; }

void gpu_rdp_present(surface_t *fb, const gpu_display_t *d)
{
    if (attached) {
        rdpq_detach();          /* termina el dibujo en la VRAM antes de leerla */
        attached = false;
    }
    rdpq_attach(fb, NULL);
    if (!d->enabled) {
        rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
        rdpq_fill_rectangle(0, 0, fb->width, fb->height);
    } else {
        int w = d->w, h = d->h;
        if (d->x + w > VRAM_W) w = VRAM_W - d->x;
        if (d->y + h > VRAM_H) h = VRAM_H - d->y;
        surface_t sub = surface_make_sub(&target, d->x, d->y, w, h);
        rdpq_set_mode_standard();
        rdpq_mode_combiner(RDPQ_COMBINER_TEX);
        rdpq_mode_filter(FILTER_BILINEAR);
        rdpq_tex_blit(&sub, 0, 0, &(rdpq_blitparms_t){
            .scale_x = (float)fb->width / (float)d->w,
            .scale_y = (float)fb->height / (float)d->h,
            .filtering = true,
        });
    }
    rdpq_detach_wait();
    cur_mode = -1;
    sc_x0 = -1;
}
