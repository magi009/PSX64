/*
 * gte_tests.c - Pruebas del GTE con resultados calculados a mano.
 *   make -f Makefile.host test
 */
#include <stdio.h>
#include <stdlib.h>
#include "../src/psx/gte.h"

static int fails, passes;
#define CHECK(name, got, exp) do { \
    uint32_t g_ = (uint32_t)(got), e_ = (uint32_t)(exp); \
    if (g_ != e_) { printf("FALLA %-40s obtenido=%08X esperado=%08X\n", name, g_, e_); fails++; } \
    else passes++; } while (0)

#define SF   (1u << 19)
#define LM   (1u << 10)
#define RTPS 0x01
#define RTPT 0x30
#define NCLIP 0x06
#define OP   0x0C
#define MVMVA 0x12
#define SQR  0x28
#define AVSZ3 0x2D
#define AVSZ4 0x2E
#define GPF  0x3D
#define DPCS 0x10
#define NCDS 0x13

static uint32_t xy(int x, int y) { return (uint16_t)x | ((uint32_t)(uint16_t)y << 16); }

static void identity(void)
{
    gte_write_ctrl(0, xy(0x1000, 0));
    gte_write_ctrl(1, xy(0, 0));
    gte_write_ctrl(2, xy(0x1000, 0));
    gte_write_ctrl(3, xy(0, 0));
    gte_write_ctrl(4, 0x1000);
    gte_write_ctrl(5, 0); gte_write_ctrl(6, 0); gte_write_ctrl(7, 0);
}

static void projection(int h)
{
    gte_write_ctrl(24, 160 << 16);   /* OFX */
    gte_write_ctrl(25, 120 << 16);   /* OFY */
    gte_write_ctrl(26, (uint32_t)h); /* H */
    gte_write_ctrl(27, 0);           /* DQA */
    gte_write_ctrl(28, 0);           /* DQB */
}

static int sx(uint32_t v) { return (int16_t)(v & 0xFFFF); }
static int sy(uint32_t v) { return (int16_t)(v >> 16); }

int main(void)
{
    gte_reset();

    /* RTPS: identidad, H = Z -> SX = OFX + X, SY = OFY + Y */
    identity(); projection(1000);
    gte_write_data(0, xy(100, 50)); gte_write_data(1, 1000);
    gte_command(SF | RTPS);
    CHECK("RTPS MAC1", gte_read_data(25), 100);
    CHECK("RTPS MAC3", gte_read_data(27), 1000);
    CHECK("RTPS SZ3", gte_read_data(19), 1000);
    CHECK("RTPS SX2", sx(gte_read_data(14)), 260);
    CHECK("RTPS SY2", sy(gte_read_data(14)), 170);
    CHECK("RTPS sin banderas", gte_read_ctrl(31), 0);

    /* División: X * H / Z con distintos valores (error máximo 1 píxel) */
    int worst = 0;
    for (int z = 200; z < 32768; z += 97) {   /* VZ es de 16 bits con signo */
        for (int x = -1000; x <= 1000; x += 250) {
            identity(); projection(300);
            gte_write_ctrl(24, 0);
            gte_write_data(0, xy(x, 0)); gte_write_data(1, (uint32_t)z);
            gte_command(SF | RTPS);
            double exact = (double)x * 300.0 / (double)z;
            if (exact > 1023 || exact < -1024) continue;
            int got = sx(gte_read_data(14));
            int err = abs(got - (int)(exact < 0 ? exact - 0.0 : exact));
            if (err > worst) worst = err;
        }
    }
    CHECK("División UNR: error <= 1", worst <= 1, 1);

    /* Saturación de pantalla y desborde de la división */
    identity(); projection(1000);
    gte_write_data(0, xy(5000, 0)); gte_write_data(1, 1000);
    gte_command(SF | RTPS);
    CHECK("SX2 saturado a 0x3FF", sx(gte_read_data(14)), 0x3FF);
    CHECK("bandera SX2 (bit 14) + error", gte_read_ctrl(31) & 0x80004000u, 0x80004000u);
    gte_write_data(0, xy(10, 10)); gte_write_data(1, 100);   /* H >= 2*SZ3 */
    gte_command(SF | RTPS);
    CHECK("desborde de división (bit 17)", (gte_read_ctrl(31) >> 17) & 1, 1);

    /* RTPT: tres vértices al FIFO */
    identity(); projection(1000);
    gte_write_data(0, xy(10, 0)); gte_write_data(1, 1000);
    gte_write_data(2, xy(20, 0)); gte_write_data(3, 1000);
    gte_write_data(4, xy(30, 0)); gte_write_data(5, 1000);
    gte_command(SF | RTPT);
    CHECK("RTPT SXY0", sx(gte_read_data(12)), 170);
    CHECK("RTPT SXY1", sx(gte_read_data(13)), 180);
    CHECK("RTPT SXY2", sx(gte_read_data(14)), 190);

    /* NCLIP: área orientada */
    gte_write_data(12, xy(0, 0)); gte_write_data(13, xy(10, 0)); gte_write_data(14, xy(0, 10));
    gte_command(NCLIP);
    CHECK("NCLIP", gte_read_data(24), 100);

    /* AVSZ3 / AVSZ4 */
    gte_write_data(16, 0); gte_write_data(17, 100); gte_write_data(18, 200); gte_write_data(19, 300);
    gte_write_ctrl(29, 0x555); gte_write_ctrl(30, 0x400);
    gte_command(AVSZ3);
    CHECK("AVSZ3 MAC0", gte_read_data(24), 0x555 * 600);
    CHECK("AVSZ3 OTZ", gte_read_data(7), (0x555 * 600) >> 12);
    gte_command(AVSZ4);
    CHECK("AVSZ4 OTZ", gte_read_data(7), (0x400 * 600) >> 12);

    /* SQR y OP */
    gte_write_data(9, 3); gte_write_data(10, 4); gte_write_data(11, 5);
    gte_command(SQR);
    CHECK("SQR MAC1", gte_read_data(25), 9);
    CHECK("SQR MAC3", gte_read_data(27), 25);
    identity();
    gte_write_data(9, 1); gte_write_data(10, 2); gte_write_data(11, 3);
    gte_command(SF | OP);   /* D = (1,1,1) en 4.12: producto vectorial */
    CHECK("OP MAC1 (IR3*D2 - IR2*D3)", gte_read_data(25), 1);
    CHECK("OP MAC2 (IR1*D3 - IR3*D1)", gte_read_data(26), (uint32_t)-2);
    CHECK("OP MAC3 (IR2*D1 - IR1*D2)", gte_read_data(27), 1);

    /* MVMVA: RT * V0 + TR */
    identity();
    gte_write_ctrl(5, 10); gte_write_ctrl(6, 20); gte_write_ctrl(7, 30);
    gte_write_data(0, xy(1, 2)); gte_write_data(1, 3);
    gte_command(SF | MVMVA);  /* mx=0 v=0 cv=0 */
    CHECK("MVMVA MAC1", gte_read_data(25), 11);
    CHECK("MVMVA MAC3", gte_read_data(27), 33);

    /* GPF: IR * IR0 -> color */
    gte_write_data(8, 0x800);                     /* IR0 = 0.5 */
    gte_write_data(9, 0x1000); gte_write_data(10, 0x800); gte_write_data(11, 0);
    gte_write_data(6, 0x2A000000);                /* CODE = 0x2A */
    gte_command(SF | GPF);
    CHECK("GPF color FIFO RGB2", gte_read_data(22), 0x2A000000u | (0x40 << 8) | 0x80);

    /* DPCS con IR0 = 0: el color sale igual */
    gte_write_ctrl(21, 0); gte_write_ctrl(22, 0); gte_write_ctrl(23, 0);
    gte_write_data(8, 0);
    gte_write_data(6, 0x00402010);
    gte_command(SF | DPCS);
    CHECK("DPCS IR0=0 conserva el color", gte_read_data(22) & 0xFFFFFF, 0x402010);

    /* Saturación de IR con lm y bandera */
    gte_write_data(9, 0x7000); gte_write_data(10, 0); gte_write_data(11, 0);
    gte_command(SQR);   /* 0x7000^2 > 0x7FFF -> satura */
    CHECK("SQR IR1 saturado", gte_read_data(9), 0x7FFF);
    CHECK("bandera IR1 (bit 24)", (gte_read_ctrl(31) >> 24) & 1, 1);

    /* LZCR, IRGB/ORGB, H con signo, FLAG */
    gte_write_data(30, 0x00FF0000); CHECK("LZCR ceros", gte_read_data(31), 8);
    gte_write_data(30, 0xFFF00000); CHECK("LZCR unos", gte_read_data(31), 12);
    gte_write_data(30, 0);          CHECK("LZCR de 0", gte_read_data(31), 32);
    gte_write_data(28, (5) | (10 << 5) | (31 << 10));
    CHECK("IRGB -> IR1", gte_read_data(9), 5 * 0x80);
    CHECK("ORGB", gte_read_data(29), (5) | (10 << 5) | (31 << 10));
    gte_write_ctrl(26, 0x8000);
    CHECK("H se lee con signo", gte_read_ctrl(26), 0xFFFF8000u);
    gte_write_ctrl(31, 0x00001000);
    CHECK("FLAG bit 12 sin error", gte_read_ctrl(31), 0x00001000);
    gte_write_ctrl(31, 0x00002000);
    CHECK("FLAG bit 13 con error", gte_read_ctrl(31), 0x80002000u);
    gte_write_data(15, xy(7, 8));
    CHECK("SXYP empuja el FIFO", gte_read_data(14), xy(7, 8));

    printf("GTE: %d pruebas correctas, %d fallas\n", passes, fails);
    return fails ? 1 : 0;
}
