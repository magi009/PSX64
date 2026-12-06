/*
 * puente - La consola como pantalla y mando de un emulador que corre en el PC.
 *
 * El PC escribe cada imagen (320x240, RGBA5551, big-endian) en la memoria del
 * SummerCart64 por USB (comando MEMORY_WRITE). La consola la copia por el bus
 * del cartucho a la pantalla y le devuelve al PC, también por USB, qué imagen
 * mostró y qué botones están pulsados.
 *
 * Memoria del SummerCart (desplazamiento desde el inicio de la SDRAM):
 *   0x01000000  cabecera: 'PSXB', número de imagen, ancho, alto
 *   0x01001000  casilla 0 de imagen   (cada casilla: 256 KB)
 *   ...         casillas 1..5
 * La imagen número n está en la casilla n % 6. El PC sólo reescribe una
 * casilla cuando la consola ya confirmó haber mostrado esa imagen (o una
 * posterior), así nunca se lee una imagen a medio escribir.
 *
 * Aviso al PC (USB, tipo RAWBINARY, 16 bytes big-endian):
 *   número de imagen mostrada, botones (joypad_buttons_t.raw), stick x/y,
 *   imágenes mostradas en el último segundo.
 *
 * Atajo: L+R+B muestra/oculta la información en pantalla.
 */
#include <libdragon.h>
#include <usb.h>
#include <stdio.h>
#include <string.h>

#define W 320
#define H 240
#define FRAME_BYTES (W * H * 2)

#define SC64_SDRAM   0x10000000u          /* dirección PI del inicio de la SDRAM */
#define HDR_ADDR     (SC64_SDRAM + 0x01000000u)
#define SLOT_ADDR(i) (SC64_SDRAM + 0x01001000u + (uint32_t)(i) * 0x40000u)
#define NSLOTS 6
#define MAGIC  0x50535842u                 /* 'PSXB' */

#define PI_DOM1_LAT ((volatile uint32_t *)0xA4600014)
#define PI_DOM1_PWD ((volatile uint32_t *)0xA4600018)
#define PI_DOM1_PGS ((volatile uint32_t *)0xA460001C)
#define PI_DOM1_RLS ((volatile uint32_t *)0xA4600020)

static volatile uint32_t vi_count;
static void on_vi(void) { vi_count++; }

static uint32_t usb_us;   /* lo que tardó el último aviso al PC */

static void send_status(uint32_t shown, uint32_t fps)
{
    uint64_t t0 = get_ticks_us();
    joypad_inputs_t in = joypad_get_inputs(JOYPAD_PORT_1);
    joypad_buttons_t b = joypad_get_buttons(JOYPAD_PORT_1);
    uint32_t msg[4];
    msg[0] = shown;
    msg[1] = b.raw;
    msg[2] = ((uint32_t)(uint8_t)in.stick_x << 8) | (uint8_t)in.stick_y;
    msg[3] = fps;
    usb_write(DATATYPE_RAWBINARY, msg, sizeof(msg));   /* la N64 ya es big-endian */
    usb_us = (uint32_t)(get_ticks_us() - t0);
}

/* ¿Cambió el mando desde el último aviso? */
static bool pad_changed(void)
{
    static uint16_t last_raw;
    static int8_t last_x, last_y;
    joypad_inputs_t in = joypad_get_inputs(JOYPAD_PORT_1);
    joypad_buttons_t b = joypad_get_buttons(JOYPAD_PORT_1);
    bool ch = b.raw != last_raw || in.stick_x != last_x || in.stick_y != last_y;
    last_raw = b.raw; last_x = in.stick_x; last_y = in.stick_y;
    return ch;
}

static void waiting_screen(const char *line2, uint32_t polls)
{
    surface_t *fb = display_try_get();
    if (!fb) return;
    graphics_fill_screen(fb, graphics_make_color(0, 0, 40, 255));
    graphics_set_color(0xFFFFFFFF, 0);
    graphics_draw_text(fb, 24, 40, "PSX64 - Puente con el PC");
    graphics_draw_text(fb, 24, 70, "Esperando imagenes del PC...");
    graphics_draw_text(fb, 24, 90, line2);
    char l[64];
    snprintf(l, sizeof(l), "Consultas: %lu", (unsigned long)polls);
    graphics_draw_text(fb, 24, 120, l);
    graphics_draw_text(fb, 24, 180, "En el PC ejecuta: puente_pc");
    display_show(fb);
}

int main(void)
{
    display_init(RESOLUTION_320x240, DEPTH_16_BPP, 3, GAMMA_NONE, FILTERS_RESAMPLE);
    joypad_init();
    register_VI_handler(on_vi);
    bool usb_ok = usb_initialize() && usb_getcart() == CART_SC64;

    /* bus del cartucho rápido (el "rapido 4" que pasó la prueba del puente) */
    *PI_DOM1_LAT = 0x05; *PI_DOM1_PWD = 0x04; *PI_DOM1_PGS = 0x07; *PI_DOM1_RLS = 0x02;

    uint32_t last_seq = 0xFFFFFFFFu, shown = 0xFFFFFFFFu;
    uint32_t fps = 0, fps_count = 0, fps_vi = vi_count, polls = 0;
    uint32_t last_status_vi = 0, last_frame_vi = 0;
    uint32_t dma_us = 0;
    bool overlay = true, streaming = false;

    for (;;) {
        joypad_poll();
        joypad_buttons_t held = joypad_get_buttons(JOYPAD_PORT_1);
        joypad_buttons_t pressed = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        if (held.l && held.r && pressed.b) overlay = !overlay;

        uint32_t magic = io_read(HDR_ADDR);
        uint32_t seq = io_read(HDR_ADDR + 4);
        polls++;

        if (magic == MAGIC && seq != last_seq) {
            surface_t *fb = display_get();
            uint64_t t0 = get_ticks_us();
            dma_read(fb->buffer, SLOT_ADDR(seq % NSLOTS), FRAME_BYTES);
            dma_us = (uint32_t)(get_ticks_us() - t0);
            last_seq = seq;
            shown = seq;
            streaming = true;
            last_frame_vi = vi_count;
            if (overlay) {
                char l[80];
                graphics_set_color(0xFFFFFFFF, 0);
                graphics_draw_box(fb, 0, 0, W, 10, graphics_make_color(0, 0, 0, 255));
                snprintf(l, sizeof(l), "PUENTE %lu img/s bus %lu usb %lu #%lu%s",
                         (unsigned long)fps, (unsigned long)dma_us, (unsigned long)usb_us,
                         (unsigned long)seq, usb_ok ? "" : " SIN USB");
                graphics_draw_text(fb, 2, 1, l);
            }
            display_show(fb);
            fps_count++;
            /* aviso al PC: si cambió el mando o cada 2 imágenes (el PC necesita saber
             * qué casillas puede reutilizar; tiene 6) */
            if (usb_ok && (pad_changed() || (seq & 1) == 0)) { send_status(shown, fps); last_status_vi = vi_count; }
        } else {
            if (streaming && vi_count - last_frame_vi > 120) streaming = false;   /* 2 s sin imágenes */
            if (!streaming && (polls & 0x3FF) == 0)
                waiting_screen(usb_ok ? "USB del SummerCart64: OK" : "USB no disponible (?)", polls);
            /* mando y latido aunque no lleguen imágenes */
            if (usb_ok && vi_count - last_status_vi >= 3) { send_status(shown, fps); last_status_vi = vi_count; }
        }

        if (vi_count - fps_vi >= 60) {
            fps = fps_count;
            fps_count = 0;
            fps_vi = vi_count;
        }
    }
}
