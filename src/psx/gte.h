/*
 * gte.h - Geometry Transformation Engine (COP2) de la PlayStation.
 *
 * Coprocesador de punto fijo para geometría 3D: transformación y
 * proyección de vértices, iluminación, profundidad y colores.
 */
#ifndef PSX_GTE_H
#define PSX_GTE_H

#include <stdint.h>

void     gte_reset(void);
uint32_t gte_read_data(uint32_t reg);           /* MFC2 / SWC2 */
void     gte_write_data(uint32_t reg, uint32_t v);  /* MTC2 / LWC2 */
uint32_t gte_read_ctrl(uint32_t reg);           /* CFC2 */
void     gte_write_ctrl(uint32_t reg, uint32_t v);  /* CTC2 */
void     gte_command(uint32_t cmd);             /* COP2 imm25 */

uint32_t gte_command_count(void);

#endif
