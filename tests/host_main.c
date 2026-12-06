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

static void write_ppm(const char *path, int x0, int y0, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint16_t *v = gpu_vram();
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint16_t c = v[((y0 + y) & 511) * VRAM_W + ((x0 + x) & 1023)];
            uint8_t rgb[3] = { (uint8_t)((c & 31) << 3), (uint8_t)(((c >> 5) & 31) << 3), (uint8_t)(((c >> 10) & 31) << 3) };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
}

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

    uint32_t esize = 0;
    uint8_t *exe = NULL;
    if (argc >= 3 && strcmp(argv[2], "-") != 0) {
        exe = read_file(argv[2], &esize);
        if (!exe) { fprintf(stderr, "no se pudo leer %s\n", argv[2]); return 1; }
        cpu.sideload_exe = exe;
        cpu.sideload_size = esize;
    }

    uint64_t limit = (argc >= 4 ? strtoull(argv[3], NULL, 10) : 200) * 1000000ull;
    while (cpu.instr_count < limit)
        psx_cpu_run(&cpu, 100000);

    if (argc >= 5) {
        char path[512];
        gpu_display_t d;
        gpu_get_display(&d);
        snprintf(path, sizeof(path), "%s_pantalla.ppm", argv[4]);
        write_ppm(path, d.x, d.y, d.w, d.h);
        snprintf(path, sizeof(path), "%s_vram.ppm", argv[4]);
        write_ppm(path, 0, 0, VRAM_W, VRAM_H);
        fprintf(stderr, "pantalla: %s x=%d y=%d %dx%d%s, primitivas %u\n", d.enabled ? "activa" : "apagada",
                d.x, d.y, d.w, d.h, d.rgb24 ? " 24bit" : "", gpu_prims_count());
    }
    fprintf(stderr, "\n--- %llu instrucciones, PC=%08X, GP0=%u, E/S sin manejar: %u lect / %u escr (última %08X), GTE: %u ---\n",
            (unsigned long long)cpu.instr_count, cpu.pc, gpu_gp0_count(),
            bus.unhandled_reads, bus.unhandled_writes, bus.last_unhandled_addr, cpu.gte_warned);
    free(exe);
    psx_bus_free(&bus);
    return 0;
}
