/*
 * PSX64 - Emulador de PlayStation para Nintendo 64 / Analogue 3D
 * Etapa 1: CPU R3000A + mapa de memoria + carga de BIOS/EXE desde la SD
 * del SummerCart64. La salida es texto (TTY de la BIOS y estado del CPU).
 *
 * Archivos en la microSD:
 *   sd:/psx/bios.bin    BIOS de PS1 (512 KB, volcada de tu consola)
 *   sd:/psx/test.exe    (opcional) PS-X EXE que se carga al llegar al shell
 *
 * Controles: START = reiniciar, Z = pausar/continuar,
 *            R = cambiar entre recompilador e intérprete
 */
#include <libdragon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "psx/cpu.h"
#include "psx/bus.h"
#include "psx/gpu_stub.h"
#include "psx/dynarec.h"

#define PSX_CPU_HZ       33868800u
#define CYCLES_PER_SLICE 200000u      /* ciclos PSX entre redibujos */

/* ---------- Buffer de pantalla para el TTY ---------- */
#define TTY_COLS  38
#define TTY_LINES 20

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
    (void)user;
    debugf("%c", ch);                    /* también al log USB del SC64 */
    if (ch == '\r') return;
    if (ch == '\n') { tty_newline(); return; }
    if (ch == '\t') {                    /* tabulación: hasta la próxima columna múltiplo de 4 */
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
    console_clear();
    printf("PSX64 - ERROR\n\n%s\n", msg);
    console_render();
    for (;;) {}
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
    "sd:/psx/bios.bin",
    "sd:/psx/scph1001.bin",
    "sd:/psx/scph5501.bin",
    "sd:/psx/scph7001.bin",
    "sd:/psx/scph5502.bin",
    "sd:/psx/scph1002.bin",
};

static psx_bus_t bus;
static psx_cpu_t cpu;
static dr_t *dr;          /* recompilador (NULL si no hay memoria) */
static bool use_dr = true;

static void draw(bool paused, uint32_t speed_pct)
{
    console_clear();
    printf("PSX64 %s %s\n", (dr && use_dr) ? "RECOMPILADOR" : "INTERPRETE", paused ? "[PAUSA]" : "");
    printf("PC %08X  instr %lluK\n", (unsigned)cpu.pc,
           (unsigned long long)(cpu.instr_count / 1000));
    printf("vel %lu%%  GP0 %lu  GTE %lu\n",
           (unsigned long)speed_pct, (unsigned long)gpu_stub_gp0_count(),
           (unsigned long)cpu.gte_warned);
    if (dr && use_dr)
        printf("bloques %lu  enlaces %lu  cod %luK  R=cambiar\n",
               (unsigned long)dr->stat_compiled, (unsigned long)dr->stat_links,
               (unsigned long)(dr->code_used / 1024));
    else
        printf("R=cambiar\n");
    printf("--------------------------------------\n");
    for (int i = 1; i <= TTY_LINES; i++)
        printf("%s\n", tty_lines[(tty_row + i) % TTY_LINES]);
    console_render();
}

int main(void)
{
    debug_init_isviewer();
    debug_init_usblog();

    console_init();
    console_set_render_mode(RENDER_MANUAL);
    joypad_init();

    printf("PSX64 - iniciando...\n");
    console_render();

    if (!debug_init_sdfs("sd:/", -1))
        fatal("No se pudo montar la microSD.\nUsa un SummerCart64 con la SD\nen FAT32 o exFAT.");

    if (!psx_bus_init(&bus))
        fatal("Sin memoria. Hace falta el\nExpansion Pak (8 MB).");

    uint32_t bios_size = 0;
    uint8_t *bios = NULL;
    for (size_t i = 0; i < sizeof(bios_paths) / sizeof(bios_paths[0]) && !bios; i++)
        bios = load_file(bios_paths[i], &bios_size);
    if (!bios)
        fatal("No encontre la BIOS.\nCopia tu BIOS a sd:/psx/bios.bin");
    if (!psx_bus_load_bios(&bus, bios, bios_size))
        fatal("La BIOS debe medir 512 KB\n(524288 bytes).");
    free(bios);

    psx_cpu_init(&cpu, &bus);
    cpu.tty = tty_putc;

    dr = malloc(sizeof(dr_t));
    if (dr && !dr_init(dr, &cpu)) { free(dr); dr = NULL; }

    uint32_t exe_size = 0;
    uint8_t *exe = load_file("sd:/psx/test.exe", &exe_size);
    if (exe) {
        cpu.sideload_exe = exe;
        cpu.sideload_size = exe_size;
    }

    tty_clear();
    bool paused = false;
    uint32_t speed_pct = 0;
    uint32_t last_draw = 0;
    uint64_t emu_us = 0, real_us = 0;   /* para promediar la velocidad */

    for (;;) {
        joypad_poll();
        joypad_buttons_t btn = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        if (btn.start) {
            psx_bus_reset(&bus);
            psx_cpu_reset(&cpu);
            if (dr) dr_flush(dr);
            cpu.sideload_done = false;
            tty_clear();
        }
        if (btn.r && dr) {
            if (!use_dr) {
                /* terminar un salto o carga pendiente antes de cambiar */
                for (int i = 0; i < 4 && (cpu.branch || cpu.delay_slot || cpu.ld_reg); i++)
                    psx_cpu_step(&cpu);
                if (cpu.ld_reg) { cpu.r[cpu.ld_reg] = cpu.ld_val; cpu.ld_reg = 0; }
                cpu.branch = cpu.delay_slot = false;
            }
            use_dr = !use_dr;
        }
        if (btn.z) paused = !paused;

        if (!paused) {
            uint32_t t0 = get_ticks_us();
            if (dr && use_dr) dr_run(dr, CYCLES_PER_SLICE);
            else psx_cpu_run(&cpu, CYCLES_PER_SLICE);
            real_us += get_ticks_us() - t0;
            emu_us  += (uint64_t)CYCLES_PER_SLICE * 1000000u / PSX_CPU_HZ;
        }

        /* Redibujar ~4 veces por segundo: el texto en pantalla es lento */
        uint32_t now = get_ticks_ms();
        if (paused || now - last_draw >= 250) {
            if (real_us) speed_pct = (uint32_t)(emu_us * 100u / real_us);
            emu_us = real_us = 0;
            last_draw = now;
            draw(paused, speed_pct);
        }
    }
}
