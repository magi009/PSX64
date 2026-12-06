/*
 * host_main.c - Ejecuta el núcleo en el PC para depurar más rápido que en
 * la consola. Uso:
 *   ./psx_host <bios.bin> [programa.exe] [millones_de_instrucciones]
 * Imprime el TTY de la BIOS / del programa en la terminal.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/psx/cpu.h"
#include "../src/psx/bus.h"
#include "../src/psx/gpu_stub.h"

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

    fprintf(stderr, "\n--- %llu instrucciones, PC=%08X, GP0=%u, E/S sin manejar: %u lect / %u escr (última %08X), GTE: %u ---\n",
            (unsigned long long)cpu.instr_count, cpu.pc, gpu_stub_gp0_count(),
            bus.unhandled_reads, bus.unhandled_writes, bus.last_unhandled_addr, cpu.gte_warned);
    free(exe);
    psx_bus_free(&bus);
    return 0;
}
