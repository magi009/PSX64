/*
 * PSX64 - Emulador de PlayStation para Nintendo 64 / Analogue 3D
 *
 * Archivos en la microSD:
 *   sd:/psx/bios.bin    BIOS de PS1 (512 KB, volcada de tu consola)
 *   sd:/psx/(nombre).bin  imágenes de disco crudas (2352 bytes/sector)
 *   sd:/psx/(nombre).iso  imágenes de disco ISO (2048 bytes/sector)
 * Al arrancar aparece un menú para elegir el disco (o ninguno).
 *   sd:/psx/test.exe    (opcional) PS-X EXE que se carga al llegar al shell
 *
 * Mando PS1: cruceta/stick, A=X, B=Cuadrado, C-der=Circulo, C-arr=Triangulo,
 *            L=L1, R=R1, Z=L2, C-abajo=R2, C-izq=SELECT, START=START.
 * Atajos (mantener L+R): START = reiniciar, Z = pausar/continuar,
 *            A = recompilador / intérprete, B = información en pantalla,
 *            C-abajo = dibujar con el RDP o por software
 */
#include <libdragon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "psx/cpu.h"
#include "psx/bus.h"
#include "psx/gpu.h"
#include "psx/dynarec.h"
#include "psx/cdrom.h"
#include "psx/sio.h"
#include "gpu_rdp.h"

#define PSX_CPU_HZ       33868800u
#define CYCLES_PER_SLICE 100000u
#define SCREEN_W 320
#define SCREEN_H 240
#define MIN_FRAME_VI 2           /* hasta 30 imágenes por segundo */
#define VI_US 16683              /* un refresco de 59,94 Hz */

/* ---------- Texto de la BIOS (TTY) ---------- */
#define TTY_COLS  38
#define TTY_LINES 12

static char tty_lines[TTY_LINES][TTY_COLS + 1];
static int  tty_row, tty_col;

static void tty_newline(void)
{
    tty_row = (tty_row + 1) % TTY_LINES;
    tty_col = 0;
    tty_lines[tty_row][0] = 0;
}

static void tty_putc(char ch, void *user)
{
    debugf("%c", ch);
    if (ch == '\r') return;
    if (ch == '\n') { tty_newline(); return; }
    if (ch == '\t') {
        do { tty_putc(' ', user); } while (tty_col & 3);
        return;
    }
    if (ch < 32 || ch > 126) ch = '?';
    if (tty_col >= TTY_COLS) tty_newline();
    tty_lines[tty_row][tty_col++] = ch;
    tty_lines[tty_row][tty_col] = 0;
}

static void tty_clear(void)
{
    memset(tty_lines, 0, sizeof(tty_lines));
    tty_row = tty_col = 0;
}

/* ---------- Utilidades ---------- */

static void fatal(const char *msg)
{
    for (;;) {
        surface_t *fb = display_get();
        graphics_fill_screen(fb, graphics_make_color(80, 0, 0, 255));
        graphics_set_color(0xFFFFFFFF, 0);
        graphics_draw_text(fb, 16, 16, "PSX64 - ERROR");
        graphics_draw_text(fb, 16, 40, msg);
        display_show(fb);
    }
}

static uint8_t *load_file(const char *path, uint32_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    uint8_t *buf = malloc((size_t)n);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    *out_size = (uint32_t)n;
    return buf;
}

static const char *bios_paths[] = {
    "sd:/psx/bios.bin", "sd:/psx/scph1001.bin", "sd:/psx/scph5501.bin",
    "sd:/psx/scph7001.bin", "sd:/psx/scph5502.bin", "sd:/psx/scph1002.bin",
};

/* ---------- Disco desde la microSD ---------- */
static FILE *disc;
static bool disc_raw;

static bool disc_read(void *user, uint32_t lba, uint8_t *out)
{
    (void)user;
    long sz = disc_raw ? 2352 : 2048;
    if (fseek(disc, (long)lba * sz, SEEK_SET)) return false;
    return fread(out, 1, (size_t)sz, disc) == (size_t)sz;
}

#define DISC_DIR   "sd:/psx"
#define MAX_DISCS  64
#define NAME_LEN   128

static char disc_names[MAX_DISCS][NAME_LEN];
static int ndiscs;

static bool ends_with(const char *s, const char *ext)
{
    size_t a = strlen(s), b = strlen(ext);
    return a > b && strcasecmp(s + a - b, ext) == 0;
}

static int cmp_names(const void *a, const void *b)
{
    return strcasecmp((const char *)a, (const char *)b);
}

/* Busca imágenes .bin/.iso en sd:/psx (la BIOS, de 512 KB, se ignora) */
static void scan_discs(void)
{
    dir_t dir = {0};
    ndiscs = 0;
    if (dir_findfirst(DISC_DIR, &dir) != 0) return;
    do {
        if (dir.d_type != DT_REG) continue;
        if (!ends_with(dir.d_name, ".bin") && !ends_with(dir.d_name, ".iso")) continue;
        if (dir.d_size == 512 * 1024) continue;
        if (ndiscs >= MAX_DISCS) break;
        strncpy(disc_names[ndiscs], dir.d_name, NAME_LEN - 1);
        disc_names[ndiscs][NAME_LEN - 1] = 0;
        ndiscs++;
    } while (dir_findnext(DISC_DIR, &dir) == 0);
    qsort(disc_names, (size_t)ndiscs, NAME_LEN, cmp_names);
}

static bool open_disc(const char *name)
{
    char path[NAME_LEN + 16];
    snprintf(path, sizeof(path), DISC_DIR "/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    /* .iso = 2048 bytes por sector; .bin = 2352 (salvo que el tamaño diga otra cosa) */
    bool raw = !ends_with(name, ".iso");
    if (raw && n % 2352 != 0 && n % 2048 == 0) raw = false;
    disc = f;
    disc_raw = raw;
    cdrom_set_disc(disc_read, NULL, disc_raw, (uint32_t)(n / (disc_raw ? 2352 : 2048)));
    return true;
}

/* Menú de selección: devuelve el índice del disco o -1 para arrancar sin disco */
static int choose_disc(void)
{
    const int rows = 22;
    int sel = ndiscs > 0 ? 1 : 0;      /* 0 = sin disco */
    int top = 0;
    for (;;) {
        joypad_poll();
        joypad_buttons_t b = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        int total = ndiscs + 1;
        if (b.d_down) sel = (sel + 1) % total;
        if (b.d_up) sel = (sel + total - 1) % total;
        if (b.a || b.start) return sel - 1;
        if (sel < top) top = sel;
        if (sel >= top + rows) top = sel - rows + 1;

        surface_t *fb = display_get();
        graphics_fill_screen(fb, graphics_make_color(10, 10, 40, 255));
        graphics_set_color(0xFFFFFFFF, 0);
        graphics_draw_text(fb, 8, 6, "PSX64 - Elige un disco (sd:/psx)");
        for (int i = top; i < total && i < top + rows; i++) {
            int y = 22 + (i - top) * 9;
            char line[40];
            if (i == 0) snprintf(line, sizeof(line), "(sin disco - menu de la BIOS)");
            else snprintf(line, sizeof(line), "%.37s", disc_names[i - 1]);
            if (i == sel) {
                graphics_draw_box(fb, 4, y - 1, 312, 9, graphics_make_color(60, 90, 200, 255));
            }
            graphics_draw_text(fb, 8, y, line);
        }
        if (ndiscs == 0)
            graphics_draw_text(fb, 8, 22 + 2 * 9, "No hay .bin ni .iso en sd:/psx");
        graphics_draw_text(fb, 8, 226, "Arriba/Abajo: elegir   A: arrancar");
        display_show(fb);
    }
}

static psx_bus_t bus;
static psx_cpu_t cpu;
static dr_t *dr;
static bool use_dr = true;
/* Mando de N64 -> mando de PS1 */
static uint16_t map_pad(joypad_buttons_t h, joypad_inputs_t in)
{
    uint16_t p = 0;
    if (h.d_up    || in.stick_y >  40) p |= PAD_UP;
    if (h.d_down  || in.stick_y < -40) p |= PAD_DOWN;
    if (h.d_left  || in.stick_x < -40) p |= PAD_LEFT;
    if (h.d_right || in.stick_x >  40) p |= PAD_RIGHT;
    if (h.a) p |= PAD_CROSS;
    if (h.b) p |= PAD_SQUARE;
    if (h.c_right) p |= PAD_CIRCLE;
    if (h.c_up) p |= PAD_TRIANGLE;
    if (h.l) p |= PAD_L1;
    if (h.r) p |= PAD_R1;
    if (h.z) p |= PAD_L2;
    if (h.c_down) p |= PAD_R2;
    if (h.c_left) p |= PAD_SELECT;
    if (h.start) p |= PAD_START;
    return p;
}

static int overlay = 1;      /* 0 = nada, 1 = estado, 2 = estado + texto */
static bool rdp_ok;          /* hay memoria para el backend RDP */

/* ---------- Pantalla de la PS1 -> framebuffer de la N64 ---------- */

static uint16_t xmap[SCREEN_W];
static int xmap_w = -1;

static inline uint16_t bgr555_to_n64(uint16_t c)
{
    return (uint16_t)(((c & 0x1F) << 11) | ((c & 0x3E0) << 1) | ((c >> 9) & 0x3E) | 1);
}

static void blit_psx(surface_t *fb)
{
    gpu_display_t d;
    gpu_get_display(&d);
    uint16_t *dst = (uint16_t *)fb->buffer;
    int stride = fb->stride / 2;

    if (!d.enabled) {
        memset(fb->buffer, 0, fb->stride * fb->height);
        return;
    }
    if (xmap_w != d.w) {
        for (int x = 0; x < SCREEN_W; x++) xmap[x] = (uint16_t)(x * d.w / SCREEN_W);
        xmap_w = d.w;
    }
    const uint16_t *vram = gpu_vram();
    for (int y = 0; y < SCREEN_H; y++) {
        int sy = (d.y + y * d.h / SCREEN_H) & (VRAM_H - 1);
        const uint16_t *row = vram + sy * VRAM_W;
        if (d.rgb24) {
            /* 24 bits: 3 bytes por píxel a partir de d.x */
            for (int x = 0; x < SCREEN_W; x++) {
                int bx = d.x * 2 + xmap[x] * 3;
                uint8_t px[3];
                for (int k = 0; k < 3; k++) {
                    int byte = bx + k;
                    px[k] = (uint8_t)(row[(byte >> 1) & (VRAM_W - 1)] >> ((byte & 1) * 8));
                }
                dst[y * stride + x] = (uint16_t)(((px[0] >> 3) << 11) | ((px[1] >> 3) << 6) | ((px[2] >> 3) << 1) | 1);
            }
        } else {
            uint32_t *out = (uint32_t *)(dst + y * stride);
            for (int x = 0; x < SCREEN_W; x += 2) {
                uint16_t a = row[(d.x + xmap[x]) & (VRAM_W - 1)];
                uint16_t b = row[(d.x + xmap[x + 1]) & (VRAM_W - 1)];
                out[x / 2] = ((uint32_t)bgr555_to_n64(a) << 16) | bgr555_to_n64(b);
            }
        }
    }
}

/* Tiempo real contado en refrescos de vídeo: sigue siendo exacto aunque el
 * overclock de la Analogue 3D acelere el contador del CPU */
static volatile uint32_t vi_count;
static void on_vi(void) { vi_count++; }

/* Reparto del tiempo (%): CPU PS1, GPU PS1 (comandos), vídeo (presentar) */
static uint32_t prof_cpu, prof_gpu, prof_vid;
static int tex_pages, heap_free_kb;
static uint32_t prof_sync, win_syncs, win_conv, win_evict, win_inval;
static uint32_t tex_win[GPU_TEX_STATS];   /* por intervalo de medida */

static void draw_overlay(surface_t *fb, uint32_t speed_pct, bool paused)
{
    if (overlay == 0) return;
    char line[80];
    /* "RDP+T": también las texturas van por el RDP */
    static uint32_t last_tex;
    uint32_t tex = gpu_hw_tex_count();
    bool tex_hw = tex != last_tex;
    last_tex = tex;
    graphics_set_color(0xFFFFFFFF, 0);
    graphics_draw_box(fb, 0, 0, SCREEN_W, 10, graphics_make_color(0, 0, 0, 255));
    snprintf(line, sizeof(line), "%s %s %lu%% %s%lu%s",
             (dr && use_dr) ? "RECOMP" : "INTERP", gpu_hw_target() ? (tex_hw ? "RDP+T" : "RDP") : "SW",
             (unsigned long)speed_pct, disc ? "CD " : "SIN CD ",
             (unsigned long)cdrom_sectors_read(), paused ? " PAUSA" : "");
    graphics_draw_text(fb, 2, 1, line);
    graphics_draw_box(fb, 0, 10, SCREEN_W, 10, graphics_make_color(0, 0, 0, 255));
    snprintf(line, sizeof(line), "CPU %lu%% GPU %lu%% VIDEO %lu%%",
             (unsigned long)prof_cpu, (unsigned long)prof_gpu, (unsigned long)prof_vid);
    graphics_draw_text(fb, 2, 11, line);
    graphics_draw_box(fb, 0, 20, SCREEN_W, 10, graphics_make_color(0, 0, 0, 255));
    snprintf(line, sizeof(line), "TEX%d L%dK HW%lu MEM%lu MASK%lu BIG%lu FUERA%lu", tex_pages, heap_free_kb,
             (unsigned long)tex_win[GPU_TEX_HW], (unsigned long)tex_win[GPU_TEX_NOMEM],
             (unsigned long)tex_win[GPU_TEX_MASK], (unsigned long)tex_win[GPU_TEX_BIG],
             (unsigned long)tex_win[GPU_TEX_RANGE]);
    graphics_draw_text(fb, 2, 21, line);
    graphics_draw_box(fb, 0, 30, SCREEN_W, 10, graphics_make_color(0, 0, 0, 255));
    snprintf(line, sizeof(line), "ESPERA %lu%% x%lu CONV %lu EXP %lu INV %lu",
             (unsigned long)prof_sync, (unsigned long)win_syncs, (unsigned long)win_conv,
             (unsigned long)win_evict, (unsigned long)win_inval);
    graphics_draw_text(fb, 2, 31, line);
    if (overlay == 2) {
        graphics_draw_box(fb, 0, SCREEN_H - 8 * TTY_LINES - 2, SCREEN_W, 8 * TTY_LINES + 2,
                          graphics_make_color(0, 0, 0, 255));
        for (int i = 1; i <= TTY_LINES; i++)
            graphics_draw_text(fb, 2, SCREEN_H - 8 * TTY_LINES + (i - 1) * 8,
                               tty_lines[(tty_row + i) % TTY_LINES]);
    }
}

int main(void)
{
    debug_init_isviewer();
    debug_init_usblog();
    display_init(RESOLUTION_320x240, DEPTH_16_BPP, 2, GAMMA_NONE, FILTERS_RESAMPLE);
    register_VI_handler(on_vi);
    rdpq_init();
    joypad_init();

    if (!debug_init_sdfs("sd:/", -1))
        fatal("No se pudo montar la microSD");
    if (!psx_bus_init(&bus))
        fatal("Sin memoria (Expansion Pak)");

    uint32_t bios_size = 0;
    uint8_t *bios = NULL;
    for (size_t i = 0; i < sizeof(bios_paths) / sizeof(bios_paths[0]) && !bios; i++)
        bios = load_file(bios_paths[i], &bios_size);
    if (!bios) fatal("Copia tu BIOS a sd:/psx/bios.bin");
    if (!psx_bus_load_bios(&bus, bios, bios_size)) fatal("La BIOS debe medir 512 KB");
    free(bios);

    psx_cpu_init(&cpu, &bus);
    cpu.tty = tty_putc;

    /* el RDP primero: si falta memoria, el recompilador cae al intérprete */
    rdp_ok = gpu_rdp_init();
    if (rdp_ok) gpu_set_hw(gpu_rdp_ops());

    dr = malloc(sizeof(dr_t));
    if (dr && !dr_init(dr, &cpu)) { free(dr); dr = NULL; }

    /* la caché de texturas, con lo que sobre (dejando margen para el resto) */
    if (rdp_ok) {
        heap_stats_t hs;
        sys_get_heap_stats(&hs);
        long spare = (long)hs.total - (long)hs.used - 256 * 1024;
        int pages = spare > 0 ? (int)(spare / (256 * 256 * 2)) : 0;
        if (pages < 1) pages = 1;
        tex_pages = gpu_tex_cache_init(pages);
        sys_get_heap_stats(&hs);
        heap_free_kb = (hs.total - hs.used) / 1024;
    }

    scan_discs();
    int choice = choose_disc();
    if (choice >= 0 && !open_disc(disc_names[choice]))
        fatal("No se pudo abrir el disco elegido");

    uint32_t exe_size = 0;
    uint8_t *exe = load_file("sd:/psx/test.exe", &exe_size);
    if (exe) { cpu.sideload_exe = exe; cpu.sideload_size = exe_size; }

    tty_clear();
    bool paused = false;
    uint32_t speed_pct = 0;
    uint64_t emu_us = 0;
    uint32_t last_frame = 0;
    uint32_t last_present = 0, last_speed = 0;
    uint32_t acc_run = 0, acc_vid = 0, acc_gpu0 = 0;

    for (;;) {
        joypad_poll();
        joypad_buttons_t btn = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        joypad_buttons_t hold = joypad_get_buttons(JOYPAD_PORT_1);
        bool combo = hold.l && hold.r;   /* L+R: atajos del emulador */
        if (combo && btn.start) {
            psx_bus_reset(&bus);
            psx_cpu_reset(&cpu);
            if (dr) dr_flush(dr);
            tty_clear();
        }
        if (combo && btn.z) paused = !paused;
        if (combo && btn.b) overlay = (overlay + 1) % 3;
        if (combo && btn.c_down && rdp_ok) gpu_set_hw(gpu_hw_target() ? NULL : gpu_rdp_ops());
        if (combo && btn.a && dr) {
            if (!use_dr) {
                for (int i = 0; i < 4 && (cpu.branch || cpu.delay_slot || cpu.ld_reg); i++)
                    psx_cpu_step(&cpu);
                if (cpu.ld_reg) { cpu.r[cpu.ld_reg] = cpu.ld_val; cpu.ld_reg = 0; }
                cpu.branch = cpu.delay_slot = false;
            }
            use_dr = !use_dr;
        }
        sio_set_pad(0, true, combo ? 0 : map_pad(hold, joypad_get_inputs(JOYPAD_PORT_1)));

        uint32_t t_run0 = C0_COUNT();
        if (!paused) {
            if (dr && use_dr) dr_run(dr, CYCLES_PER_SLICE);
            else psx_cpu_run(&cpu, CYCLES_PER_SLICE);
            emu_us += (uint64_t)CYCLES_PER_SLICE * 1000000u / PSX_CPU_HZ;
        }
        acc_run += C0_COUNT() - t_run0;

        uint32_t now = vi_count;
        /* velocidad real: tiempo PS1 emulado / tiempo real (incluye dibujar) */
        if (now - last_speed >= 30) {
            speed_pct = (uint32_t)(emu_us * 100u / ((uint64_t)(now - last_speed) * VI_US));
            emu_us = 0;
            last_speed = now;
            uint32_t gpu = gpu_prof_ticks - acc_gpu0;
            acc_gpu0 = gpu_prof_ticks;
            uint32_t total = acc_run + acc_vid;
            if (total) {
                if (gpu > acc_run) gpu = acc_run;
                prof_cpu = (uint32_t)((uint64_t)(acc_run - gpu) * 100u / total);
                prof_gpu = (uint32_t)((uint64_t)gpu * 100u / total);
                prof_vid = (uint32_t)((uint64_t)acc_vid * 100u / total);
            }
            {
                static uint32_t p_st, p_s, p_c, p_e, p_i;
                uint32_t st = gpu_prof_sync_ticks - p_st; p_st = gpu_prof_sync_ticks;
                prof_sync = total ? (uint32_t)((uint64_t)st * 100u / total) : 0;
                win_syncs = gpu_prof_syncs - p_s; p_s = gpu_prof_syncs;
                win_conv = gpu_prof_conv - p_c; p_c = gpu_prof_conv;
                win_evict = gpu_prof_evict - p_e; p_e = gpu_prof_evict;
                win_inval = gpu_prof_inval - p_i; p_i = gpu_prof_inval;
            }
            acc_run = acc_vid = 0;
            static uint32_t tex_prev[GPU_TEX_STATS];
            for (int k = 0; k < GPU_TEX_STATS; k++) { tex_win[k] = gpu_tex_stat[k] - tex_prev[k]; tex_prev[k] = gpu_tex_stat[k]; }
        }

        /* Mostrar una imagen nueva cuando la PS1 termina un cuadro */
        uint32_t frame = gpu_frame_count();
        if ((frame != last_frame || paused) && now - last_present >= MIN_FRAME_VI) {
            uint32_t t_vid0 = C0_COUNT();
            surface_t *fb = display_try_get();
            if (fb) {
                gpu_display_t d;
                gpu_get_display(&d);
                if (gpu_hw_target() && !d.rgb24) gpu_rdp_present(fb, &d);
                else blit_psx(fb);
                draw_overlay(fb, speed_pct, paused);
                display_show(fb);
                last_frame = frame;
                last_present = now;
            }
            acc_vid += C0_COUNT() - t_vid0;
        }
    }
}
