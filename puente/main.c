/*
 * puente - La consola como pantalla, altavoz y mando de un emulador de PS1
 * que corre en el PC.
 *
 * El PC escribe cada imagen y el sonido en la memoria del SummerCart64 por
 * USB (comando MEMORY_WRITE). La consola copia la imagen por el bus del
 * cartucho, el RDP la escala a la pantalla (640x240) con el filtro elegido,
 * el sonido va al chip de audio, y el mando vuelve al PC por USB.
 *
 * Memoria del SummerCart (desplazamiento desde el inicio de la SDRAM):
 *   0x01000000  cabecera (32 bytes, big-endian):
 *                 'PSXB', número de imagen, ancho, alto, formato, filtro,
 *                 bytes de sonido escritos (contador), reservado
 *               formato 0: RGBA5551, ancho*alto*2 bytes
 *               formato 1: paleta de 256 colores RGBA5551 (512 bytes) +
 *                          ancho*alto índices de 8 bits
 *               filtro 0: nítido (punto), 1: suave (bilineal)
 *   0x01001000  casillas de imagen (6 x 640 KB). La imagen n va en la n % 6.
 *   0x01800000  anillo de sonido (64 KB): estéreo, 16 bits, 44100 Hz.
 *
 * Aviso al PC (USB, tipo RAWBINARY, 16 bytes big-endian):
 *   imagen mostrada, botones (joypad_buttons_t.raw), stick x/y, imágenes/s.
 *
 * Atajo: L+R+B muestra/oculta la información en pantalla.
 */
#include <libdragon.h>
#include <usb.h>
#include <stdio.h>
#include <string.h>
#include <malloc.h>

#define SCR_W 640
#define SCR_H 240
#define MAX_TEX_BYTES (512 + 640 * 480)          /* mayor formato admitido */

#define SC64_SDRAM   0x10000000u
#define HDR_ADDR     (SC64_SDRAM + 0x01000000u)
#define SLOT_ADDR(i) (SC64_SDRAM + 0x01001000u + (uint32_t)(i) * 0xA0000u)
#define NSLOTS 6
#define AUD_ADDR     (SC64_SDRAM + 0x01800000u)
#define AUD_RING     0x10000u
#define MAGIC  0x50535842u                       /* 'PSXB' */

#define PI_DOM1_LAT ((volatile uint32_t *)0xA4600014)
#define PI_DOM1_PWD ((volatile uint32_t *)0xA4600018)
#define PI_DOM1_PGS ((volatile uint32_t *)0xA460001C)
#define PI_DOM1_RLS ((volatile uint32_t *)0xA4600020)

static volatile uint32_t vi_count;
static void on_vi(void) { vi_count++; }

/* ------------------------------------------------------------------ */
/* Aviso al PC                                                         */
/* ------------------------------------------------------------------ */
static uint32_t usb_us;
static bool g_usb_ok;                             /* para avisar al PC desde draw_frame */
static uint32_t g_fps;
static bool acked;                                /* ya avisamos de esta imagen */

static bool need_key;                            /* (ver "bandas" más abajo) */

static void send_status(uint32_t shown, uint32_t fps)
{
    uint64_t t0 = get_ticks_us();
    joypad_inputs_t in = joypad_get_inputs(JOYPAD_PORT_1);
    joypad_buttons_t b = joypad_get_buttons(JOYPAD_PORT_1);
    uint32_t msg[4];
    msg[0] = shown;
    msg[1] = b.raw;
    msg[2] = ((uint32_t)(uint8_t)in.stick_x << 8) | (uint8_t)in.stick_y;
    msg[3] = fps | (need_key ? 0x80000000u : 0);     /* bit 31: mándame una imagen completa */
    usb_write(DATATYPE_RAWBINARY, msg, sizeof(msg));   /* la N64 ya es big-endian */
    usb_us = (uint32_t)(get_ticks_us() - t0);
}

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

/* ------------------------------------------------------------------ */
/* Imagen: el RDP la escala a la pantalla                              */
/* ------------------------------------------------------------------ */
/* Tres búferes: mientras el RDP pinta uno, el bus trae la imagen siguiente a otro */
#define NTEX 3
static uint8_t *tex_bufs[NTEX];
static int tex_cur;
static char overlay_line[128];
static bool overlay_on = true;
#define FONT_ID 1

/* ------------------------------------------------------------------ */
/* Formato 2 ("bandas"): la imagen se parte en franjas de 8 líneas y el PC  */
/* sólo manda las que cambiaron, cada una de la forma más corta posible:   */
/*   0 = igual que antes (0 bytes)                                          */
/*   1 = 16 bits tal cual                                                   */
/*   2 = 256 colores: paleta de 512 bytes + 1 byte por punto                */
/*   3 = 16 colores: paleta de 32 bytes + medio byte por punto              */
/* La consola guarda la imagen entera en "canvas": las franjas de 16 bits  */
/* van directas ahí por DMA y las de paleta las pinta el RDP.              */
/* hdr[7] dice sobre qué imagen va el cambio; si no es la que tenemos,      */
/* pedimos una imagen completa (bit 31 del aviso al PC).                    */
/* ------------------------------------------------------------------ */
#define BAND_H 8
#define KEYFRAME 0xFFFFFFFFu
static surface_t canvas;
static uint32_t canvas_seq = KEYFRAME;
static bool need_key = true;

static bool apply_bands(uint32_t slot, uint32_t w, uint32_t h, uint32_t seq, uint32_t base,
                        uint32_t *dma_us)
{
    if (w == 0 || h == 0 || w > 640 || h > 480 || (w & 1)) return false;
    if (canvas.buffer == NULL || canvas.width != w || canvas.height != h) {
        if (base != KEYFRAME) { need_key = true; return false; }
        rspq_wait();
        if (canvas.buffer) surface_free(&canvas);
        canvas = surface_alloc(FMT_RGBA16, w, h);
        canvas_seq = KEYFRAME;
    }
    if (base != KEYFRAME && base != canvas_seq) { need_key = true; return false; }

    uint32_t nb = (h + BAND_H - 1) / BAND_H;
    uint32_t desc_bytes = (nb * 4 + 7) & ~7u;
    rspq_wait();                               /* el RDP ya no usa canvas ni el búfer */
    uint8_t *st = tex_bufs[0];
    uint64_t t0 = get_ticks_us();
    dma_read(st, SLOT_ADDR(slot), desc_bytes);
    uint32_t d[64];
    memcpy(d, st, nb * 4);

    /* 1) traer los datos: 16 bits directo al canvas, paletas al búfer */
    for (uint32_t b = 0; b < nb; b++) {
        uint32_t kind = d[b] >> 24, off = (d[b] & 0xFFFFFF) << 3;
        uint32_t y = b * BAND_H, rows = (h - y < BAND_H) ? h - y : BAND_H;
        if (kind == 1) {
            uint32_t bytes = w * rows * 2, b2 = b + 1;
            while (b2 < nb && (d[b2] >> 24) == 1 &&            /* juntar franjas seguidas */
                   ((d[b2] & 0xFFFFFF) << 3) == off + bytes) {
                uint32_t r2 = (h - b2 * BAND_H < BAND_H) ? h - b2 * BAND_H : BAND_H;
                bytes += w * r2 * 2;
                b2++;
            }
            dma_read((uint8_t *)canvas.buffer + y * canvas.stride, SLOT_ADDR(slot) + off, bytes);
            b = b2 - 1;
        } else if (kind == 2) {
            dma_read(st + off, SLOT_ADDR(slot) + off, 512 + w * rows);
        } else if (kind == 3) {
            dma_read(st + off, SLOT_ADDR(slot) + off, 32 + w * rows / 2);
        }
    }
    *dma_us = (uint32_t)(get_ticks_us() - t0);
    canvas_seq = seq;
    need_key = false;
    /* Avisar YA: los datos ya están en la consola, así el PC manda la siguiente
     * imagen mientras el RDP pinta ésta (antes esperaba a que se mostrara). */
    if (g_usb_ok) { send_status(seq, g_fps); acked = true; }

    /* 2) el RDP pinta las franjas de paleta dentro del canvas */
    bool any = false;
    for (uint32_t b = 0; b < nb; b++) {
        uint32_t kind = d[b] >> 24, off = (d[b] & 0xFFFFFF) << 3;
        if (kind != 2 && kind != 3) continue;
        uint32_t y = b * BAND_H, rows = (h - y < BAND_H) ? h - y : BAND_H;
        if (!any) {
            rdpq_attach(&canvas, NULL);
            rdpq_set_mode_copy(false);
            rdpq_mode_tlut(TLUT_RGBA16);
            any = true;
        }
        surface_t s;
        if (kind == 2) {
            rdpq_tex_upload_tlut((uint16_t *)(st + off), 0, 256);
            s = surface_make(st + off + 512, FMT_CI8, w, rows, w);
        } else {
            rdpq_tex_upload_tlut((uint16_t *)(st + off), 0, 16);
            s = surface_make(st + off + 32, FMT_CI4, w, rows, w / 2);
        }
        rdpq_tex_blit(&s, 0, y, NULL);
    }
    if (any) rdpq_detach();
    return true;
}

static bool draw_frame(surface_t *fb, uint32_t slot, uint32_t w, uint32_t h, uint32_t fmt,
                       uint32_t filter, uint32_t *dma_us, uint32_t seq, uint32_t base)
{
    if (fmt == 2) {
        /* si no se pudo aplicar (falta la imagen completa), se repite la anterior */
        if (!apply_bands(slot, w, h, seq, base, dma_us) && canvas.buffer == NULL) return false;
        w = canvas.width; h = canvas.height;
        rdpq_attach(fb, NULL);
        rdpq_set_mode_standard();
        rdpq_mode_filter(filter ? FILTER_BILINEAR : FILTER_POINT);
        rdpq_tex_blit(&canvas, 0, 0, &(rdpq_blitparms_t){
            .scale_x = (float)SCR_W / (float)w,
            .scale_y = (float)SCR_H / (float)h,
            .filtering = filter != 0,
        });
        if (overlay_on) {
            rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
            rdpq_fill_rectangle(0, 0, SCR_W, 10);
            rdpq_text_printf(NULL, FONT_ID, 2, 8, "%s", overlay_line);
        }
        rdpq_detach_show();
        return true;
    }
    if (w == 0 || h == 0 || w > 640 || h > 480) return false;
    uint32_t bytes = fmt == 1 ? 512 + w * h : w * h * 2;
    if (bytes > MAX_TEX_BYTES) return false;
    tex_cur = (tex_cur + 1) % NTEX;
    uint8_t *tex_buf = tex_bufs[tex_cur];
    uint64_t t0 = get_ticks_us();
    dma_read(tex_buf, SLOT_ADDR(slot), (bytes + 1) & ~1u);
    *dma_us = (uint32_t)(get_ticks_us() - t0);
    if (g_usb_ok) { send_status(seq, g_fps); acked = true; }

    rdpq_attach(fb, NULL);
    rdpq_set_mode_standard();
    rdpq_mode_filter(filter ? FILTER_BILINEAR : FILTER_POINT);
    surface_t img;
    if (fmt == 1) {
        rdpq_mode_tlut(TLUT_RGBA16);
        rdpq_tex_upload_tlut((uint16_t *)tex_buf, 0, 256);
        img = surface_make(tex_buf + 512, FMT_CI8, w, h, w);
    } else {
        img = surface_make(tex_buf, FMT_RGBA16, w, h, w * 2);
    }
    rdpq_tex_blit(&img, 0, 0, &(rdpq_blitparms_t){
        .scale_x = (float)SCR_W / (float)w,
        .scale_y = (float)SCR_H / (float)h,
        .filtering = filter != 0,
    });
    if (overlay_on) {
        rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
        rdpq_fill_rectangle(0, 0, SCR_W, 10);
        rdpq_text_printf(NULL, FONT_ID, 2, 8, "%s", overlay_line);
    }
    rdpq_detach_show();   /* el RDP termina por su cuenta y muestra la imagen */
    return true;
}

/* ------------------------------------------------------------------ */
/* Sonido: anillo en el cartucho -> cola local -> chip de audio        */
/* ------------------------------------------------------------------ */
/* La cola guarda muestras estéreo (4 bytes). Para que no se oigan chasquidos:
 *  - se espera a juntar TARGET antes de sonar (y otra vez tras quedarse sin datos);
 *  - los relojes del PC y de la consola no van exactamente igual: en vez de
 *    recortar de golpe, se quita o repite UNA muestra por bloque (inaudible);
 *  - si se acaba el sonido, la última muestra baja suave a cero (sin "clic"). */
#define FIFO_FRAMES 32768u                         /* potencia de 2, ~740 ms */
#define MS_FRAMES(ms) (44100u * (ms) / 1000u)
#define TARGET   MS_FRAMES(70)
#define TOO_MUCH MS_FRAMES(300)
static uint32_t *fifo;
static volatile uint32_t fifo_rd, fifo_wr;                /* contadores en muestras estéreo */
static uint32_t aud_rp;                           /* bytes leídos del anillo del cartucho */
static bool aud_synced, aud_playing;
static uint8_t *aud_tmp;
static int16_t last_l, last_r;
static uint32_t aud_underruns, aud_restarts;

static inline uint32_t fifo_fill(void) { return fifo_wr - fifo_rd; }

static void audio_pull(uint32_t wp)
{
    if (!aud_synced) { aud_rp = wp; aud_synced = true; return; }
    uint32_t avail = wp - aud_rp;
    if (avail > AUD_RING - 4096) {                /* el PC nos adelantó: saltar */
        aud_rp = wp - 8192;
        avail = 8192;
    }
    avail &= ~3u;
    while (avail >= 4) {
        uint32_t off = aud_rp % AUD_RING;
        uint32_t chunk = avail;
        if (chunk > AUD_RING - off) chunk = AUD_RING - off;
        if (chunk > 4096) chunk = 4096;
        dma_read(aud_tmp, AUD_ADDR + off, chunk);
        uint32_t n = chunk / 4, w = fifo_wr & (FIFO_FRAMES - 1);
        uint32_t first = n < FIFO_FRAMES - w ? n : FIFO_FRAMES - w;
        memcpy(&fifo[w], aud_tmp, first * 4);
        memcpy(&fifo[0], aud_tmp + first * 4, (n - first) * 4);
        fifo_wr += n;
        aud_rp += chunk;
        avail -= chunk;
    }
    if (fifo_fill() > TOO_MUCH) {                  /* sólo en casos extremos */
        disable_interrupts();
        fifo_rd = fifo_wr - TARGET;
        enable_interrupts();
    }
}

static inline uint32_t fifo_at(uint32_t i) { return fifo[(fifo_rd + i) & (FIFO_FRAMES - 1)]; }

/* Lo llama la propia consola (interrupción del audio) justo cuando necesita el
 * siguiente bloque: así el sonido no depende de cuánto tarde el bucle principal
 * en traer la imagen o en esperar al RDP. Antes, si el bucle se retrasaba más
 * de ~20 ms, el chip de audio se quedaba sin datos y se oía "sucio". */
static volatile uint32_t aud_calls;
static uint32_t aud_frac;                          /* parte fraccionaria de la posición */               /* cuántas veces pidió sonido el chip */

static void audio_fill(short *out, size_t nsamples)
{
    aud_calls++;
    uint32_t *buf = (uint32_t *)out;              /* L<<16 | R, igual que en la cola */
    uint32_t n = (uint32_t)nsamples;
    uint32_t have = fifo_fill();
    if (!aud_playing && have >= TARGET) aud_playing = true;

    if (aud_playing && have >= n + n / 100 + 4) {
        /* ajuste fino del reloj: tomar n-2 .. n+2 muestras de la cola */
        /* Corrección de reloj suave: se mira el nivel MEDIO de la cola (no el de
         * cada instante, que salta con cada envío del PC) y se cambia la velocidad
         * como mucho un 0,5 %, con interpolación lineal entre muestras. */
        static int32_t avg = -1;
        if (avg < 0) avg = (int32_t)have << 4;
        avg += (int32_t)have - (avg >> 4);                 /* media móvil (x16) */
        int32_t diff = (avg >> 4) - (int32_t)TARGET;
        int32_t lim = (int32_t)(n << 16) / 200;            /* 0,5 % en 16.16 */
        int32_t adj = diff * 96;                           /* ganancia suave */
        if (adj > lim) adj = lim;
        if (adj < -lim) adj = -lim;
        uint32_t step = (1u << 16) + (uint32_t)(adj / (int32_t)n);  /* 16.16 por muestra */
        uint32_t pos = aud_frac;
        for (uint32_t i = 0; i < n; i++, pos += step) {
            uint32_t a = fifo_at(pos >> 16), b = fifo_at((pos >> 16) + 1);
            int32_t f = (int32_t)(pos & 0xFFFF);
            int32_t al = (int16_t)(a >> 16), ar = (int16_t)a;
            int32_t bl = (int16_t)(b >> 16), br = (int16_t)b;
            int32_t l = al + (((bl - al) * f) >> 16);
            int32_t r = ar + (((br - ar) * f) >> 16);
            buf[i] = ((uint32_t)(uint16_t)l << 16) | (uint16_t)r;
        }
        fifo_rd += pos >> 16;
        aud_frac = pos & 0xFFFF;
        last_l = (int16_t)(buf[n - 1] >> 16);
        last_r = (int16_t)buf[n - 1];
        return;
    }
    /* sin datos suficientes: lo que haya y luego bajar suave a cero */
    uint32_t i = 0;
    if (aud_playing) {
        for (; i < have && i < n; i++) {
            uint32_t v = fifo_at(i);
            buf[i] = v;
            last_l = (int16_t)(v >> 16);
            last_r = (int16_t)v;
        }
        fifo_rd += i;
        aud_playing = false;
        aud_underruns++;
    }
    for (; i < n; i++) {
        last_l = (int16_t)(last_l * 15 / 16);
        last_r = (int16_t)(last_r * 15 / 16);
        buf[i] = ((uint32_t)(uint16_t)last_l << 16) | (uint16_t)last_r;
    }
}

/* Por si el chip de audio se parara: si en medio segundo no pidió nada, se arranca otra vez. */
static void audio_feed(void)
{
    static uint32_t seen, t0;
    uint32_t now = get_ticks_ms();
    if (aud_calls != seen) { seen = aud_calls; t0 = now; return; }
    if (now - t0 > 500) { audio_write_silence(); t0 = now; aud_restarts++; }
}

/* ------------------------------------------------------------------ */
static void waiting_screen(bool usb_ok, bool was_streaming, uint32_t polls)
{
    surface_t *fb = display_try_get();
    if (!fb) return;
    graphics_fill_screen(fb, graphics_make_color(0, 0, 40, 255));
    graphics_set_color(0xFFFFFFFF, 0);
    graphics_draw_text(fb, 40, 30, "PSX64 - Puente con el PC");
    if (was_streaming) {
        graphics_draw_text(fb, 40, 70, "PC desconectada.");
        graphics_draw_text(fb, 40, 85, "Tu partida se guardo. Se reconecta sola al volver la PC.");
    } else {
        graphics_draw_text(fb, 40, 70, "Esperando al PC...");
        graphics_draw_text(fb, 40, 85, "Abre UNA vez puente_pc.exe en la PC (doble clic):");
        graphics_draw_text(fb, 40, 100, "desde entonces se conecta solo, sin abrir nada.");
    }
    graphics_draw_text(fb, 40, 125, usb_ok ? "USB del SummerCart64: OK" : "USB no disponible");
    char l[64];
    snprintf(l, sizeof(l), "Consultas: %lu", (unsigned long)polls);
    graphics_draw_text(fb, 40, 140, l);
    display_show(fb);
}

int main(void)
{
    display_init(RESOLUTION_640x240, DEPTH_16_BPP, 3, GAMMA_NONE, FILTERS_DISABLED);
    joypad_init();
    rdpq_init();
    audio_init(44100, AUDIO_INIT_LATENCY_MS(60));    /* bloques de ~20 ms */
    for (int i = 0; i < NTEX; i++) tex_bufs[i] = malloc_uncached_aligned(64, MAX_TEX_BYTES);
    rdpq_text_register_font(FONT_ID, rdpq_font_load_builtin(FONT_BUILTIN_DEBUG_MONO));
    fifo = malloc(FIFO_FRAMES * 4);
    aud_tmp = memalign(16, 4096);
    audio_set_buffer_callback(audio_fill);          /* el audio se alimenta solo */
    audio_write_silence();                          /* ¡arrancar el chip de audio! sin esto nunca
                                                       llama a audio_fill y no suena nada */
    register_VI_handler(on_vi);
    bool usb_ok = usb_initialize() && usb_getcart() == CART_SC64;
    g_usb_ok = usb_ok;

    /* bus del cartucho rápido (el "rapido 4" que pasó la prueba del puente) */
    *PI_DOM1_LAT = 0x05; *PI_DOM1_PWD = 0x04; *PI_DOM1_PGS = 0x07; *PI_DOM1_RLS = 0x02;

    uint32_t last_seq = 0xFFFFFFFFu, shown = 0xFFFFFFFFu;
    uint32_t fps = 0, fps_count = 0, fps_vi = vi_count, polls = 0;
    uint32_t last_status_vi = 0, last_frame_vi = 0;
    uint32_t dma_us = 0;
    bool streaming = false, ever_streamed = false;

    for (;;) {
        joypad_poll();
        joypad_buttons_t held = joypad_get_buttons(JOYPAD_PORT_1);
        joypad_buttons_t pressed = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        if (held.l && held.r && pressed.b) overlay_on = !overlay_on;

        uint32_t hdr[8];
        for (int i = 0; i < 8; i++) hdr[i] = io_read(HDR_ADDR + i * 4);
        polls++;

        if (hdr[0] == MAGIC) {
            audio_pull(hdr[6]);
            audio_feed();
        }

        if (hdr[0] == MAGIC && hdr[1] != last_seq) {
            uint32_t seq = hdr[1];
            snprintf(overlay_line, sizeof(overlay_line),
                     "PUENTE %lu img/s  %lux%lu %s %s  bus %lu us  usb %lu us  audio %lu ms cortes %lu/%lu%s",
                     (unsigned long)fps, (unsigned long)hdr[2], (unsigned long)hdr[3],
                     hdr[4] == 2 ? "bandas" : hdr[4] == 1 ? "8b" : "16b", hdr[5] ? "suave" : "nitido",
                     (unsigned long)dma_us, (unsigned long)usb_us,
                     (unsigned long)(fifo_fill() * 1000u / 44100u), (unsigned long)aud_underruns, (unsigned long)aud_restarts, usb_ok ? "" : " SIN USB");
            surface_t *fb = display_get();
            acked = false;
            g_fps = fps;
            if (!draw_frame(fb, seq % NSLOTS, hdr[2], hdr[3], hdr[4], hdr[5], &dma_us, seq, hdr[7])) {
                graphics_fill_screen(fb, 0);
                display_show(fb);
            }
            last_seq = seq;
            shown = seq;
            streaming = ever_streamed = true;
            last_frame_vi = vi_count;
            fps_count++;
            /* aviso al PC en cada imagen: sólo escribe una casilla nueva cuando
             * sabe que la consola ya mostró la anterior */
            (void)pad_changed();
            if (usb_ok && !acked) send_status(shown, fps);
            last_status_vi = vi_count;
        } else {
            if (streaming && vi_count - last_frame_vi > 120) streaming = false;   /* 2 s sin imágenes */
            if (!streaming && (polls & 0x3FF) == 0) waiting_screen(usb_ok, ever_streamed, polls);
            if (usb_ok && (pad_changed() || vi_count - last_status_vi >= 3)) {
                send_status(shown, fps);
                last_status_vi = vi_count;
            }
        }
        audio_feed();

        if (vi_count - fps_vi >= 60) {
            fps = fps_count;
            fps_count = 0;
            fps_vi = vi_count;
        }
    }
}
