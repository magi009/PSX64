/*
 * host_main.c - Ejecuta el núcleo en el PC para depurar más rápido que en
 * la consola. Uso:
 *   ./psx_host <bios.bin> [programa.exe|-] [millones_de_instrucciones] [prefijo_imagen]
 * Imprime el TTY de la BIOS / del programa en la terminal. Con prefijo,
 * guarda <prefijo>_pantalla.ppm (zona visible) y <prefijo>_vram.ppm.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/psx/cpu.h"
#include "../src/psx/bus.h"
#include "../src/psx/gpu.h"
#include "../src/psx/cdrom.h"
#include "../src/psx/sio.h"

static uint8_t *read_file(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    *size = (uint32_t)n;
    return buf;
}

/* ---- Backends de prueba (PSX_HW=1: sólo destino, PSX_HW=2: imitación del RDP) ---- */
static uint16_t hw_target[VRAM_W * VRAM_H];

static void fake_put(int x, int y, int r, int g, int b, const gpu_hw_draw_t *d)
{
    if (x < d->da_x1 || x > d->da_x2 || y < d->da_y1 || y > d->da_y2) return;
    uint16_t c = (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
    hw_target[(y & 511) * VRAM_W + (x & 1023)] = gpu_ps1_to_n64(c);
}

static bool fake_tri(const gpu_hw_vtx_t v[3], bool shaded, const gpu_hw_draw_t *d)
{
    if (d->semi) return false;   /* el RDP real sí lo hace; aquí basta lo opaco */
    long area = (long)(v[1].x - v[0].x) * (v[2].y - v[0].y) - (long)(v[2].x - v[0].x) * (v[1].y - v[0].y);
    if (!area) return true;
    int minx = v[0].x, maxx = v[0].x, miny = v[0].y, maxy = v[0].y;
    for (int i = 1; i < 3; i++) {
        if (v[i].x < minx) minx = v[i].x;
        if (v[i].x > maxx) maxx = v[i].x;
        if (v[i].y < miny) miny = v[i].y;
        if (v[i].y > maxy) maxy = v[i].y;
    }
    for (int y = miny; y <= maxy; y++)
        for (int x = minx; x <= maxx; x++) {
            long w0 = (long)(v[2].x - v[1].x) * (y - v[1].y) - (long)(v[2].y - v[1].y) * (x - v[1].x);
            long w1 = (long)(v[0].x - v[2].x) * (y - v[2].y) - (long)(v[0].y - v[2].y) * (x - v[2].x);
            long w2 = (long)(v[1].x - v[0].x) * (y - v[0].y) - (long)(v[1].y - v[0].y) * (x - v[0].x);
            if (area < 0) { w0 = -w0; w1 = -w1; w2 = -w2; }
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            long A = area < 0 ? -area : area;
            int r = shaded ? (int)((w0 * v[0].r + w1 * v[1].r + w2 * v[2].r) / A) : v[0].r;
            int g = shaded ? (int)((w0 * v[0].g + w1 * v[1].g + w2 * v[2].g) / A) : v[0].g;
            int b = shaded ? (int)((w0 * v[0].b + w1 * v[1].b + w2 * v[2].b) / A) : v[0].b;
            fake_put(x, y, r, g, b, d);
        }
    return true;
}

static bool fake_rect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, const gpu_hw_draw_t *d)
{
    if (d->semi) return false;
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) fake_put(x + i, y + j, r, g, b, d);
    return true;
}

static bool fake_fill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t c = gpu_ps1_to_n64((uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10)));
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) hw_target[(y + j) * VRAM_W + x + i] = c;
    return true;
}

static void fake_sync(void) {}

/* Con textura: misma lógica que el RDP (texels ya convertidos, alfa = visible) */
static int clamp255(int v) { return v > 255 ? 255 : v; }
static void fake_tex_put(int x, int y, uint16_t tn, int r, int g, int b, bool raw, const gpu_hw_draw_t *d)
{
    if (x < d->da_x1 || x > d->da_x2 || y < d->da_y1 || y > d->da_y2) return;
    if (!(tn & 1)) return;
    uint16_t c = gpu_n64_to_ps1(tn) & 0x7FFF;
    int tr = (c & 31), tg = (c >> 5) & 31, tb = (c >> 10) & 31;
    if (!raw) {   /* como el RDP: color * min(2c,255)/255 */
        tr = tr * clamp255(r * 2) / 255; tg = tg * clamp255(g * 2) / 255; tb = tb * clamp255(b * 2) / 255;
    }
    uint16_t *dst = &hw_target[(y & 511) * VRAM_W + (x & 1023)];
    if (d->semi) {
        uint16_t bg = gpu_n64_to_ps1(*dst);
        int br = bg & 31, bgg = (bg >> 5) & 31, bb = (bg >> 10) & 31;
        int m = d->semi_mode;
        #define BL(B, F) (m == 0 ? ((B) + (F)) / 2 : m == 1 ? ((B) + (F) > 31 ? 31 : (B) + (F)) : \
                         m == 2 ? ((B) + (F)) / 2 : ((B) + (F) / 4 > 31 ? 31 : (B) + (F) / 4))
        tr = BL(br, tr); tg = BL(bgg, tg); tb = BL(bb, tb);
        #undef BL
    }
    *dst = gpu_ps1_to_n64((uint16_t)(tr | (tg << 5) | (tb << 10)));
}

static bool fake_tex_tri(const gpu_hw_vtx_t v[3], bool shaded, bool raw, const gpu_hw_tex_t *t, const gpu_hw_draw_t *d)
{
    long area = (long)(v[1].x - v[0].x) * (v[2].y - v[0].y) - (long)(v[2].x - v[0].x) * (v[1].y - v[0].y);
    if (!area) return true;
    long A = area < 0 ? -area : area;
    int minx = v[0].x, maxx = v[0].x, miny = v[0].y, maxy = v[0].y;
    for (int i = 1; i < 3; i++) {
        if (v[i].x < minx) minx = v[i].x;
        if (v[i].x > maxx) maxx = v[i].x;
        if (v[i].y < miny) miny = v[i].y;
        if (v[i].y > maxy) maxy = v[i].y;
    }
    for (int y = miny; y <= maxy; y++)
        for (int x = minx; x <= maxx; x++) {
            long w0 = (long)(v[2].x - v[1].x) * (y - v[1].y) - (long)(v[2].y - v[1].y) * (x - v[1].x);
            long w1 = (long)(v[0].x - v[2].x) * (y - v[2].y) - (long)(v[0].y - v[2].y) * (x - v[2].x);
            long w2 = (long)(v[1].x - v[0].x) * (y - v[0].y) - (long)(v[1].y - v[0].y) * (x - v[0].x);
            if (area < 0) { w0 = -w0; w1 = -w1; w2 = -w2; }
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            int u = (int)((w0 * v[0].u + w1 * v[1].u + w2 * v[2].u + A / 2) / A);
            int vv = (int)((w0 * v[0].v + w1 * v[1].v + w2 * v[2].v + A / 2) / A);
            if (u < t->u0) u = t->u0;
            if (u > t->u1) u = t->u1;
            if (vv < t->v0) vv = t->v0;
            if (vv > t->v1) vv = t->v1;
            int r = shaded ? (int)((w0 * v[0].r + w1 * v[1].r + w2 * v[2].r) / A) : v[0].r;
            int g = shaded ? (int)((w0 * v[0].g + w1 * v[1].g + w2 * v[2].g) / A) : v[0].g;
            int b = shaded ? (int)((w0 * v[0].b + w1 * v[1].b + w2 * v[2].b) / A) : v[0].b;
            fake_tex_put(x, y, t->texels[vv * 256 + u], r, g, b, raw, d);
        }
    return true;
}

static bool fake_tex_rect(int x, int y, int w, int h, int u, int v, uint8_t r, uint8_t g, uint8_t b,
                          bool raw, const gpu_hw_tex_t *t, const gpu_hw_draw_t *d)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            fake_tex_put(x + i, y + j, t->texels[(v + j) * 256 + u + i], r, g, b, raw, d);
    return true;
}

static gpu_hw_ops_t hw_target_only = { NULL, NULL, NULL, fake_sync, hw_target, NULL, NULL };
static gpu_hw_ops_t hw_fake_rdp = { fake_tri, fake_rect, fake_fill, fake_sync, hw_target, NULL, NULL };
static gpu_hw_ops_t hw_fake_rdp_tex = { fake_tri, fake_rect, fake_fill, fake_sync, hw_target, fake_tex_tri, fake_tex_rect };

static void write_ppm(const char *path, int x0, int y0, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint16_t *v = gpu_vram();
    uint16_t *t = gpu_hw_target();
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int i = ((y0 + y) & 511) * VRAM_W + ((x0 + x) & 1023);
            uint16_t c = t ? gpu_n64_to_ps1(t[i]) : v[i];
            uint8_t rgb[3] = { (uint8_t)((c & 31) << 3), (uint8_t)(((c >> 5) & 31) << 3), (uint8_t)(((c >> 10) & 31) << 3) };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
}

/* ---- Disco ---- */
static FILE *disc;
static bool disc_raw;

static bool disc_read(void *user, uint32_t lba, uint8_t *out)
{
    (void)user;
    long sz = disc_raw ? 2352 : 2048;
    if (fseek(disc, (long)lba * sz, SEEK_SET)) return false;
    return fread(out, 1, (size_t)sz, disc) == (size_t)sz;
}

#include <stdarg.h>
static void cdlog(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }

static void tty(char ch, void *u) { (void)u; putchar(ch); fflush(stdout); }

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "uso: %s bios.bin [programa.exe] [millones_de_instrucciones]\n", argv[0]);
        return 1;
    }
    static psx_bus_t bus;
    static psx_cpu_t cpu;
    if (!psx_bus_init(&bus)) return 1;

    uint32_t bsize;
    uint8_t *bios = read_file(argv[1], &bsize);
    if (!bios || !psx_bus_load_bios(&bus, bios, bsize)) {
        fprintf(stderr, "BIOS inválida (debe medir 512 KB)\n");
        return 1;
    }
    free(bios);

    psx_cpu_init(&cpu, &bus);
    cpu.tty = tty;
    const char *hwenv = getenv("PSX_HW");
    if (hwenv && hwenv[0] == '1') gpu_set_hw(&hw_target_only);
    if (hwenv && hwenv[0] == '2') gpu_set_hw(&hw_fake_rdp);
    if (hwenv && hwenv[0] == '3') gpu_set_hw(&hw_fake_rdp_tex);
    if (getenv("PSX_TEXPAGES")) gpu_tex_cache_init(atoi(getenv("PSX_TEXPAGES")));

    uint32_t esize = 0;
    uint8_t *exe = NULL;
    if (argc >= 3 && strcmp(argv[2], "-") != 0) {
        exe = read_file(argv[2], &esize);
        if (!exe) { fprintf(stderr, "no se pudo leer %s\n", argv[2]); return 1; }
        cpu.sideload_exe = exe;
        cpu.sideload_size = esize;
    }

    if (argc >= 6) {
        disc = fopen(argv[5], "rb");
        if (!disc) { fprintf(stderr, "no se pudo abrir el disco %s\n", argv[5]); return 1; }
        fseek(disc, 0, SEEK_END);
        long n = ftell(disc);
        disc_raw = (n % 2352) == 0;
        if (getenv("PSX_CDLOG")) cdrom_set_log(cdlog);
        cdrom_set_disc(disc_read, NULL, disc_raw, (uint32_t)(n / (disc_raw ? 2352 : 2048)));
        fprintf(stderr, "disco: %s, %ld sectores (%s)\n", argv[5], n / (disc_raw ? 2352 : 2048), disc_raw ? "bin" : "iso");
    }

    uint64_t limit = (argc >= 4 ? strtoull(argv[3], NULL, 10) : 200) * 1000000ull;
    /* PSX_PRESS="boton@inicio-fin,..." en millones de instrucciones, p. ej.
     * "down@900-905,cross@960-965". Botones: up down left right cross circle
     * square triangle start select l1 r1 l2 r2 */
    const char *press = getenv("PSX_PRESS");
    sio_set_pad(0, true, 0);
    while (cpu.instr_count < limit) {
        uint16_t pressed = 0;
        if (press) {
            static const struct { const char *n; uint16_t b; } names[] = {
                {"up", PAD_UP}, {"down", PAD_DOWN}, {"left", PAD_LEFT}, {"right", PAD_RIGHT},
                {"cross", PAD_CROSS}, {"circle", PAD_CIRCLE}, {"square", PAD_SQUARE},
                {"triangle", PAD_TRIANGLE}, {"start", PAD_START}, {"select", PAD_SELECT},
                {"l1", PAD_L1}, {"r1", PAD_R1}, {"l2", PAD_L2}, {"r2", PAD_R2} };
            uint64_t m = cpu.instr_count / 1000000ull;
            char buf[512]; strncpy(buf, press, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0;
            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                char name[32]; unsigned a, b;
                if (sscanf(tok, "%31[a-z0-9]@%u-%u", name, &a, &b) == 3 && m >= a && m < b)
                    for (unsigned k = 0; k < sizeof(names) / sizeof(names[0]); k++)
                        if (!strcmp(names[k].n, name)) pressed |= names[k].b;
            }
        }
        sio_set_pad(0, true, pressed);
        psx_cpu_run(&cpu, 100000);
    }

    if (getenv("PSX_IRQ")) {
        memset(bus.irq_count, 0, sizeof(bus.irq_count)); bus.istat_writes = 0;
        memset(bus.dma_runs, 0, sizeof(bus.dma_runs)); memset(bus.dma_words, 0, sizeof(bus.dma_words));
        uint32_t dicr_w = 0;
        for (int i = 0; i < 2000000; i++) { psx_cpu_step(&cpu); if ((i & 127) == 0) psx_bus_tick(&bus, 256); }
        (void)dicr_w;
        fprintf(stderr, "IRQ en 2M instr:");
        for (int i = 0; i < 11; i++) fprintf(stderr, " %d:%u", i, bus.irq_count[i]);
        fprintf(stderr, "  escrituras I_STAT %u  DICR=%08X I_STAT=%03X\n", bus.istat_writes, bus.dicr, bus.i_stat);
        for (int c = 0; c < 7; c++) if (bus.dma_runs[c])
            fprintf(stderr, "  DMA%d: %u transferencias, %u palabras, CHCR=%08X BCR=%08X MADR=%06X\n", c, bus.dma_runs[c],
                    bus.dma_words[c], bus.dma_last_chcr[c], bus.dma_last_bcr[c], bus.dma[c].madr);
    }
    if (getenv("PSX_PCHIST")) {
        static uint32_t hist_ram[PSX_RAM_SIZE / 4], hist_bios[PSX_BIOS_SIZE / 4];
        for (int i = 0; i < 5000000; i++) {
            uint32_t pa = cpu.pc & 0x1FFFFFFF;
            if (pa < PSX_RAM_SIZE) hist_ram[pa / 4]++;
            else if (pa >= 0x1FC00000 && pa < 0x1FC80000) hist_bios[(pa - 0x1FC00000) / 4]++;
            psx_cpu_step(&cpu);
            if ((i & 127) == 0) psx_bus_tick(&bus, 256);
        }
        FILE *f = fopen(getenv("PSX_PCHIST"), "w");
        for (uint32_t i = 0; i < PSX_RAM_SIZE / 4; i++) if (hist_ram[i]) fprintf(f, "%08X %u\n", i * 4, hist_ram[i]);
        for (uint32_t i = 0; i < PSX_BIOS_SIZE / 4; i++) if (hist_bios[i]) fprintf(f, "%08X %u\n", 0xBFC00000 + i * 4, hist_bios[i]);
        fclose(f);
    }
    if (getenv("PSX_DUMPRAM")) {
        FILE *f = fopen(getenv("PSX_DUMPRAM"), "wb");
        if (f) {
            for (uint32_t a = 0; a < PSX_RAM_SIZE; a += 4) {
                uint32_t w = psx_bus_read32(&bus, a);
                fwrite(&w, 4, 1, f);
            }
            fclose(f);
        }
        fprintf(stderr, "regs: ra=%08X sp=%08X a0=%08X v0=%08X SR=%08X CAUSE=%08X I_STAT=%03X I_MASK=%03X\n",
                cpu.r[31], cpu.r[29], cpu.r[4], cpu.r[2], cpu.cop0[COP0_SR], cpu.cop0[COP0_CAUSE], bus.i_stat, bus.i_mask);
    }
    fprintf(stderr, "CD-ROM: %u comandos, %u sectores leídos\n", cdrom_commands(), cdrom_sectors_read());
    if (argc >= 5 && strcmp(argv[4], "-") != 0) {
        char path[512];
        gpu_display_t d;
        gpu_get_display(&d);
        snprintf(path, sizeof(path), "%s_pantalla.ppm", argv[4]);
        write_ppm(path, d.x, d.y, d.w, d.h);
        snprintf(path, sizeof(path), "%s_vram.ppm", argv[4]);
        write_ppm(path, 0, 0, VRAM_W, VRAM_H);
        fprintf(stderr, "pantalla: %s x=%d y=%d %dx%d%s, primitivas %u (hardware %u, con textura %u)\n", d.enabled ? "activa" : "apagada",
                d.x, d.y, d.w, d.h, d.rgb24 ? " 24bit" : "", gpu_prims_count(), gpu_hw_prims_count(), gpu_hw_tex_count());
    }
    fprintf(stderr, "\n--- %llu instrucciones, PC=%08X, GP0=%u, E/S sin manejar: %u lect / %u escr (última %08X), GTE: %u ---\n",
            (unsigned long long)cpu.instr_count, cpu.pc, gpu_gp0_count(),
            bus.unhandled_reads, bus.unhandled_writes, bus.last_unhandled_addr, cpu.gte_warned);
    free(exe);
    psx_bus_free(&bus);
    return 0;
}
