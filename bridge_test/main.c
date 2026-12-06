/*
 * bridge_test - Prueba de ancho de banda para el "cartucho puente".
 *
 * Mide qué tan rápido puede la consola traer imágenes de 320x240 (16 bits)
 * desde el cartucho (la SDRAM del SummerCart64) hasta su RAM, por el bus PI.
 * Es exactamente el camino que usaría un cartucho que emule la PS1 y le
 * entregue cuadros ya dibujados a la N64.
 *
 * Fase 1: prueba varias velocidades del bus (registros PI_BSD_DOM1_*),
 *         midiendo MB/s y verificando que los datos lleguen sin errores.
 * Fase 2: transmite cuadros en vivo a la pantalla con la velocidad más rápida
 *         que pasó la verificación, y muestra los cuadros por segundo.
 *
 * Controles en la fase 2: A = siguiente velocidad, B = velocidad original.
 * Cambiar estos tiempos sólo afecta lecturas del cartucho: lo peor que puede
 * pasar es que lleguen datos corruptos (se detecta y se marca FALLA).
 */
#include <libdragon.h>
#include <stdio.h>
#include <string.h>
#include <malloc.h>

#define W 320
#define H 240
#define FRAME_BYTES (W * H * 2)
#define NUM_FRAMES 8

#define PI_DOM1_LAT ((volatile uint32_t *)0xA4600014)
#define PI_DOM1_PWD ((volatile uint32_t *)0xA4600018)
#define PI_DOM1_PGS ((volatile uint32_t *)0xA460001C)
#define PI_DOM1_RLS ((volatile uint32_t *)0xA4600020)

typedef struct {
    const char *name;
    uint8_t lat, pwd, pgs, rls;
    float mbps;
    bool ok, tested;
} preset_t;

static preset_t presets[] = {
    { "original", 0, 0, 0, 0 },          /* se llena con los valores actuales */
    { "rapido 1", 0x20, 0x0C, 0x07, 0x02 },
    { "rapido 2", 0x10, 0x08, 0x07, 0x02 },
    { "rapido 3", 0x08, 0x06, 0x07, 0x02 },
    { "rapido 4", 0x05, 0x04, 0x07, 0x02 },
    { "rapido 5", 0x05, 0x04, 0x0F, 0x02 },
    { "extremo",  0x03, 0x03, 0x0F, 0x01 },
};
#define NUM_PRESETS ((int)(sizeof(presets) / sizeof(presets[0])))

static void set_timing(const preset_t *p)
{
    dma_wait();
    *PI_DOM1_LAT = p->lat;
    *PI_DOM1_PWD = p->pwd;
    *PI_DOM1_PGS = p->pgs;
    *PI_DOM1_RLS = p->rls;
}

static uint32_t checksum(const uint8_t *buf, uint32_t n)
{
    uint32_t a = 1, b = 0;
    for (uint32_t i = 0; i < n; i++) {
        a = (a + buf[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static void show_text(const char *title, const char *body)
{
    surface_t *fb = display_get();
    graphics_fill_screen(fb, graphics_make_color(0, 0, 40, 255));
    graphics_draw_text(fb, 16, 16, title);
    graphics_draw_text(fb, 16, 40, body);
    display_show(fb);
}

int main(void)
{
    debug_init_isviewer();
    debug_init_usblog();
    display_init(RESOLUTION_320x240, DEPTH_16_BPP, 2, GAMMA_NONE, FILTERS_RESAMPLE);
    joypad_init();

    if (dfs_init(DFS_DEFAULT_LOCATION) != DFS_ESUCCESS) {
        show_text("ERROR", "No se encontro el sistema de archivos");
        for (;;) {}
    }
    pi_addr_t frames_addr = dfs_rom_addr("frames.bin");
    if (!frames_addr) {
        show_text("ERROR", "Falta frames.bin en la ROM");
        for (;;) {}
    }

    preset_t *orig = &presets[0];
    orig->lat = *PI_DOM1_LAT & 0xFF;
    orig->pwd = *PI_DOM1_PWD & 0xFF;
    orig->pgs = *PI_DOM1_PGS & 0x0F;
    orig->rls = *PI_DOM1_RLS & 0x03;

    uint8_t *buf = memalign(16, FRAME_BYTES * NUM_FRAMES);
    if (!buf) { show_text("ERROR", "Sin memoria"); for (;;) {} }

    /* Referencia: todos los cuadros leídos con la velocidad original */
    show_text("Prueba del cartucho puente", "Leyendo datos de referencia...");
    set_timing(orig);
    dma_read(buf, frames_addr, FRAME_BYTES * NUM_FRAMES);
    uint32_t ref_sum = checksum(buf, FRAME_BYTES * NUM_FRAMES);

    /* -------- Fase 1: medir cada velocidad -------- */
    char body[1024];
    for (int p = 0; p < NUM_PRESETS; p++) {
        snprintf(body, sizeof(body), "Probando %s...", presets[p].name);
        show_text("Prueba del cartucho puente", body);

        set_timing(&presets[p]);
        const int passes = 4;
        memset(buf, 0, FRAME_BYTES * NUM_FRAMES);
        data_cache_hit_writeback_invalidate(buf, FRAME_BYTES * NUM_FRAMES);
        uint64_t t0 = get_ticks_us();
        for (int k = 0; k < passes; k++)
            dma_read(buf, frames_addr, FRAME_BYTES * NUM_FRAMES);
        uint64_t dt = get_ticks_us() - t0;
        uint32_t sum = checksum(buf, FRAME_BYTES * NUM_FRAMES);
        set_timing(orig);

        double bytes = (double)FRAME_BYTES * NUM_FRAMES * passes;
        presets[p].mbps = dt ? (float)(bytes / (double)dt) : 0;   /* bytes/us = MB/s */
        presets[p].ok = (sum == ref_sum);
        presets[p].tested = true;
        debugf("%s: %.2f MB/s %s\n", presets[p].name, presets[p].mbps, presets[p].ok ? "OK" : "FALLA");
    }

    int best = 0;
    for (int p = 1; p < NUM_PRESETS; p++)
        if (presets[p].ok && presets[p].mbps > presets[best].mbps) best = p;

    /* -------- Fase 2: transmisión en vivo -------- */
    int cur = best;
    set_timing(&presets[cur]);
    uint32_t frame = 0, fps_count = 0, fps = 0;
    uint64_t fps_t0 = get_ticks_ms();
    uint64_t dma_us_acc = 0;
    uint32_t dma_us_avg = 0;

    for (;;) {
        joypad_poll();
        joypad_buttons_t btn = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        if (btn.a) { cur = (cur + 1) % NUM_PRESETS; set_timing(&presets[cur]); }
        if (btn.b) { cur = 0; set_timing(&presets[cur]); }

        surface_t *fb = display_get();
        uint64_t t0 = get_ticks_us();
        dma_read(fb->buffer, frames_addr + (frame % NUM_FRAMES) * FRAME_BYTES, FRAME_BYTES);
        dma_us_acc += get_ticks_us() - t0;

        /* Tabla de resultados encima de la imagen */
        graphics_draw_box(fb, 8, 8, 304, 18 + NUM_PRESETS * 10 + 34, graphics_make_color(0, 0, 0, 255));
        graphics_draw_text(fb, 12, 12, "Velocidad      MB/s  cuad/s");
        for (int p = 0; p < NUM_PRESETS; p++) {
            char line[64];
            snprintf(line, sizeof(line), "%c%-10s %6.2f %6.1f %s",
                     p == cur ? '>' : ' ', presets[p].name, presets[p].mbps,
                     presets[p].mbps * 1000000.0f / FRAME_BYTES,
                     presets[p].ok ? "OK" : "FALLA");
            graphics_draw_text(fb, 12, 24 + p * 10, line);
        }
        char line[96];
        snprintf(line, sizeof(line), "En vivo: %lu cuad/s  DMA %lu us/cuadro",
                 (unsigned long)fps, (unsigned long)dma_us_avg);
        graphics_draw_text(fb, 12, 28 + NUM_PRESETS * 10, line);
        graphics_draw_text(fb, 12, 38 + NUM_PRESETS * 10, "A: cambiar velocidad  B: original");
        display_show(fb);

        frame++;
        fps_count++;
        uint64_t now = get_ticks_ms();
        if (now - fps_t0 >= 1000) {
            fps = fps_count;
            dma_us_avg = fps_count ? (uint32_t)(dma_us_acc / fps_count) : 0;
            fps_count = 0;
            dma_us_acc = 0;
            fps_t0 = now;
        }
    }
}
