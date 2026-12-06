# PSX64 — emulador de PlayStation para N64 / Analogue 3D

Proyecto homebrew en C con **libdragon**. Se carga desde el **SummerCart64**
y corre sobre el CPU del N64 (o del Analogue 3D, que lo reproduce en FPGA).

## Estado: etapa 1

| Componente | Estado |
|---|---|
| CPU R3000A (todas las instrucciones, delay slots, excepciones, COP0) | ✅ |
| Mapa de memoria (RAM 2 MB, BIOS, scratchpad, espejos KSEG0/KSEG1) | ✅ |
| Interrupciones, timers, VBLANK | ✅ básico |
| DMA (OTC, lista enlazada GPU, bloques) | ✅ básico |
| Carga de BIOS y PS-X EXE desde la microSD | ✅ |
| TTY de la BIOS en pantalla y por USB | ✅ |
| GPU | ⏳ stub (acepta comandos, no dibuja) — etapa 3 |
| GTE (COP2) | ⏳ stub — etapa 4 (microcódigo RSP) |
| CD-ROM, SPU, controles | ⏳ etapas 5+ |

Todavía **no corre juegos**: esta etapa sirve para validar el CPU con la
BIOS y con programas de prueba que escriben texto.

## 1. Probar en el PC (recomendado primero)

Funciona en Linux, macOS o Windows con WSL:

```sh
make -f Makefile.host test               # 47 pruebas del CPU
make -f Makefile.host                    # compila psx_host
./psx_host bios.bin                      # arranca la BIOS, muestra el TTY
./psx_host bios.bin prueba.exe 500       # corre un EXE (500 M instrucciones)
```

## 2. Compilar para el N64

1. Instala Docker y la herramienta de libdragon:
   ```sh
   npm install -g libdragon
   ```
2. En la carpeta del proyecto:
   ```sh
   libdragon init      # descarga el toolchain (rama preview)
   libdragon make      # genera psx64.z64
   ```
   Si ya tienes el toolchain nativo con `N64_INST` definido, basta con `make`.

## 3. Preparar la microSD del SummerCart64

```
/psx/bios.bin     BIOS de PS1, 512 KB (también acepta scph1001.bin, scph5501.bin, scph7001.bin...)
/psx/test.exe     (opcional) un PS-X EXE que se carga al llegar al shell
psx64.z64         la ROM, donde quieras
```

La BIOS tiene derechos de autor: usa un volcado de **tu propia** consola.

## 4. Ejecutar

Abre `psx64.z64` desde el menú del SummerCart64.

- **START**: reiniciar  **Z**: pausar/continuar
- En pantalla: PC actual, instrucciones ejecutadas, velocidad respecto a una
  PS1 real y las últimas líneas de TTY.
- Con el SC64 conectado por USB, `sc64deployer debug` muestra el mismo TTY
  en el PC (más cómodo para leer logs largos).

Con la BIOS sola deberías ver los mensajes del kernel al arrancar. Después se
queda esperando porque todavía no hay GPU ni CD-ROM: eso es lo esperado.

Para confirmar que la carga de EXE funciona, genera `hola.exe` con
`python3 tools/mkhola.py hola.exe`, cópialo como `sd:/psx/test.exe` y debería
aparecer "Hola desde PSX64!" después de los mensajes de la BIOS.

Para probar el CPU de verdad, pon como `test.exe` una suite de pruebas de CPU
para PS1 (por ejemplo las de Amidog). Las pruebas de GTE fallarán hasta la
etapa 4.

## Estructura

```
src/main.c            frontend N64 (SD, pantalla, controles)
src/psx/cpu.c/.h      intérprete R3000A + COP0
src/psx/bus.c/.h      mapa de memoria, IRQ, DMA, timers, E/S
src/psx/gpu_stub.c/.h GPU provisional
src/psx/endian.h      memoria little-endian de la PS1 sobre el N64 big-endian
tests/                pruebas y ejecutor para el PC
```

### Nota de endianness

La PS1 es little-endian y el N64 es big-endian. La memoria se guarda en
palabras de 32 bits nativas y los accesos de 8/16 bits corrigen la dirección
con XOR (`^3` / `^2`). Así las lecturas de 32 bits —las más frecuentes,
incluida la búsqueda de instrucciones— no necesitan byteswap.

## Hoja de ruta

1. ✅ CPU + memoria + BIOS/EXE
2. Pulir el CPU con suites de prueba; medir velocidad real en el hardware
3. GPU: primero por software, luego traducida al RDP
4. GTE en microcódigo para el RSP
5. CD-ROM leyendo .bin/.cue de la SD
6. Controles (mando N64 → mando PS1) y tarjetas de memoria
7. SPU (sonido)
8. Recompilador dinámico MIPS→MIPS para ganar velocidad
