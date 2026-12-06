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
 * Con textura: gpu.c entrega la página ya convertida (RGBA5551, alfa =
 * texel visible). Se sube a TMEM (4 KB) sólo la zona usada; si no cabe, el
 * triángulo se dibuja por franjas horizontales (recorte) y el rectángulo por
 * tiras. Modulación PS1 (texel * color / 128) aproximada con
 * texel * min(2*color, 255) / 255: exacta hasta 127, satura por encima.
 * Lo demás (líneas, máscara, ventana de textura) lo dibuja gpu.c por
 * software sobre el mismo 'target', después de esperar al RDP.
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

/* Modos con textura: 2 = color por vértice, 3 = color fijo (rectángulos) */
static void set_mode_tex(bool flat, bool semi, int smode)
{
    int key = 16 + (flat ? 8 : 0) + (semi ? 1 + smode : 0);
    if (key == cur_mode) return;
    cur_mode = key;
    rdpq_set_mode_standard();
    rdpq_mode_combiner(flat ? RDPQ_COMBINER_TEX_FLAT : RDPQ_COMBINER_TEX_SHADE);
    rdpq_mode_dithering(DITHER_NONE_NONE);
    rdpq_mode_filter(FILTER_POINT);
    rdpq_mode_alphacompare(1);       /* texel con alfa 0 = transparente */
    if (semi) rdpq_mode_blender((smode == 1 || smode == 3) ? RDPQ_BLENDER_ADDITIVE : RDPQ_BLENDER_MULTIPLY);
    else rdpq_mode_blender(0);
}

static inline float mod_color(int c, bool raw)
{
    if (raw) return 1.0f;
    c *= 2;
    return (c > 255 ? 255 : c) * (1.0f / 255.0f);
}

/* bytes de TMEM que ocupa una zona de w x h texels de 16 bits */
static inline bool tmem_fits(int w, int h)
{
    return ((w * 2 + 7) & ~7) * h <= 4096;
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

/* Zona de textura que usa el triángulo entre las filas ya..yb (inclusive):
 * se recorta el triángulo y se toman los extremos de u,v. false si vacío. */
static bool band_uv(const gpu_hw_vtx_t v[3], float ya, float yb, int *u0, int *v0, int *u1, int *v1)
{
    float in[8][4], tmp[8][4];
    int n = 3;
    for (int i = 0; i < 3; i++) { in[i][0] = (float)v[i].x; in[i][1] = (float)v[i].y; in[i][2] = (float)v[i].u; in[i][3] = (float)v[i].v; }
    for (int pass = 0; pass < 2; pass++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            float *a = in[i], *b = in[(i + 1) % n];
            float da = pass ? yb - a[1] : a[1] - ya;
            float db = pass ? yb - b[1] : b[1] - ya;
            if (da >= 0) { for (int k = 0; k < 4; k++) tmp[m][k] = a[k]; m++; }
            if ((da >= 0) != (db >= 0) && m < 8) {
                float t = da / (da - db);
                for (int k = 0; k < 4; k++) tmp[m][k] = a[k] + (b[k] - a[k]) * t;
                m++;
            }
        }
        n = m;
        for (int i = 0; i < n; i++) for (int k = 0; k < 4; k++) in[i][k] = tmp[i][k];
        if (!n) return false;
    }
    float fu0 = 1e9f, fv0 = 1e9f, fu1 = -1e9f, fv1 = -1e9f;
    for (int i = 0; i < n; i++) {
        if (in[i][2] < fu0) fu0 = in[i][2];
        if (in[i][2] > fu1) fu1 = in[i][2];
        if (in[i][3] < fv0) fv0 = in[i][3];
        if (in[i][3] > fv1) fv1 = in[i][3];
    }
    *u0 = (int)fu0 - 1; *v0 = (int)fv0 - 1; *u1 = (int)fu1 + 1; *v1 = (int)fv1 + 1;
    return true;
}

#define MAX_BANDS 64

static bool prdp_tex_triangle(const gpu_hw_vtx_t v[3], bool shaded, bool raw,
                              const gpu_hw_tex_t *t, const gpu_hw_draw_t *d)
{
    if (!area_ok(d)) return true;
    int miny = v[0].y, maxy = v[0].y;
    for (int i = 1; i < 3; i++) {
        if (v[i].y < miny) miny = v[i].y;
        if (v[i].y > maxy) maxy = v[i].y;
    }
    if (miny < d->da_y1) miny = d->da_y1;
    if (maxy > d->da_y2) maxy = d->da_y2;
    if (miny > maxy) return true;

    /* planificar franjas que quepan en TMEM (antes de dibujar nada) */
    struct { int y0, y1, u0, v0, u1, v1; } band[MAX_BANDS];
    int nb = 0;
    int whole_w = t->u1 - t->u0 + 1, whole_h = t->v1 - t->v0 + 1;
    if (tmem_fits(whole_w, whole_h)) {
        band[0].y0 = miny; band[0].y1 = maxy;
        band[0].u0 = t->u0; band[0].v0 = t->v0; band[0].u1 = t->u1; band[0].v1 = t->v1;
        nb = 1;
    } else {
        int y = miny;
        while (y <= maxy) {
            int h = maxy - y + 1;
            for (;;) {
                int a0, b0, a1, b1;
                bool any = band_uv(v, (float)y - 0.5f, (float)(y + h) + 0.5f, &a0, &b0, &a1, &b1);
                if (any) {
                    if (a0 < t->u0) a0 = t->u0;
                    if (b0 < t->v0) b0 = t->v0;
                    if (a1 > t->u1) a1 = t->u1;
                    if (b1 > t->v1) b1 = t->v1;
                }
                if (!any || tmem_fits(a1 - a0 + 1, b1 - b0 + 1)) {
                    if (any) {
                        if (nb == MAX_BANDS) return false;
                        band[nb].y0 = y; band[nb].y1 = y + h - 1;
                        band[nb].u0 = a0; band[nb].v0 = b0; band[nb].u1 = a1; band[nb].v1 = b1;
                        nb++;
                    }
                    break;
                }
                if (h == 1) return false;     /* ni una fila cabe: por software */
                h = (h + 1) / 2;
            }
            y += h;
        }
    }

    ensure_attached();
    set_mode_tex(false, d->semi, d->semi_mode);
    float a = semi_alpha(d);
    float f[3][9];
    for (int i = 0; i < 3; i++) {
        const gpu_hw_vtx_t *c = shaded ? &v[i] : &v[0];
        f[i][0] = (float)v[i].x;
        f[i][1] = (float)v[i].y;
        f[i][2] = mod_color(c->r, raw);
        f[i][3] = mod_color(c->g, raw);
        f[i][4] = mod_color(c->b, raw);
        f[i][5] = a;
        f[i][6] = (float)v[i].u + 0.5f;   /* el PS1 redondea u,v al texel más cercano */
        f[i][7] = (float)v[i].v + 0.5f;
        f[i][8] = 1.0f;
    }
    surface_t surf = surface_make((void *)t->texels, FMT_RGBA16, 256, 256, 512);
    for (int i = 0; i < nb; i++) {
        set_scissor(d->da_x1, band[i].y0, d->da_x2 + 1, band[i].y1 + 1);
        rdpq_tex_upload_sub(TILE0, &surf, NULL, band[i].u0, band[i].v0, band[i].u1 + 1, band[i].v1 + 1);
        rdpq_triangle(&TRIFMT_SHADE_TEX, f[0], f[1], f[2]);
    }
    return true;
}

static bool prdp_tex_rect(int x, int y, int w, int h, int u, int v, uint8_t r, uint8_t g, uint8_t b,
                          bool raw, const gpu_hw_tex_t *t, const gpu_hw_draw_t *d)
{
    if (!area_ok(d) || w <= 0 || h <= 0) return true;
    int rows = 4096 / ((w * 2 + 7) & ~7);
    if (rows < 1) return false;
    ensure_attached();
    set_scissor(d->da_x1, d->da_y1, d->da_x2 + 1, d->da_y2 + 1);
    set_mode_tex(true, d->semi, d->semi_mode);
    rdpq_set_prim_color(RGBA32((uint8_t)(mod_color(r, raw) * 255.0f), (uint8_t)(mod_color(g, raw) * 255.0f),
                               (uint8_t)(mod_color(b, raw) * 255.0f), (uint8_t)(semi_alpha(d) * 255.0f)));
    surface_t surf = surface_make((void *)t->texels, FMT_RGBA16, 256, 256, 512);
    for (int j = 0; j < h; j += rows) {
        int n = h - j < rows ? h - j : rows;
        rdpq_tex_upload_sub(TILE0, &surf, NULL, u, v + j, u + w, v + j + n);
        rdpq_texture_rectangle(TILE0, x, y + j, x + w, y + j + n, u, v + j);
    }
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

static gpu_hw_ops_t ops = { prdp_triangle, prdp_rect, prdp_fill, prdp_sync, NULL,
                            prdp_tex_triangle, prdp_tex_rect };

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
