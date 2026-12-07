# PSX64 — emulador de PlayStation para N64 / Analogue 3D

Proyecto homebrew en C con **libdragon**. Se carga desde el **SummerCart64**
y corre sobre el CPU del N64 (o del Analogue 3D, que lo reproduce en FPGA).

## Estado

| Componente | Estado |
|---|---|
| CPU R3000A: intérprete exacto + recompilador dinámico a código N64 | ✅ 51% de velocidad con la BIOS en Analogue 3D |
| GPU: software + aceleración con el RDP de la N64 | ✅ intro de Sony completa, menú de la BIOS |
| CD-ROM: comandos, interrupciones, lectura de sectores, DMA | ✅ la BIOS arranca un disco (.bin/.iso) hasta ejecutar su programa |
| Mapa de memoria, interrupciones, timers, DMA | ✅ |
| GTE (COP2): todos los comandos, con sus peculiaridades del hardware | ✅ 37 pruebas |
| Mando digital (puerto 1) | ✅ |
| Tarjeta de memoria, SPU (sonido), pistas de audio del CD | ⏳ |

## 1. Probar en el PC (recomendado primero)

Funciona en Linux, macOS o Windows con WSL:

```sh
make -f Makefile.host test               # 47 pruebas del CPU
make -f Makefile.host                    # compila psx_host
./psx_host bios.bin                      # arranca la BIOS, muestra el TTY
./psx_host bios.bin prueba.exe 500       # corre un EXE (500 M instrucciones)
./psx_host bios.bin - 300 captura         # guarda captura_pantalla.ppm y captura_vram.ppm
./psx_host bios.bin - 1500 - disco.bin    # arranca una imagen de disco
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
/psx/Juego.bin    (opcional) imágenes de disco, con el nombre que quieras (.bin 2352 o .iso 2048)
/psx/test.exe     (opcional) un PS-X EXE que se carga al llegar al shell
psx64.z64         la ROM, donde quieras
```

Por ahora se lee un solo archivo .bin (la pista de datos). Si tu copia
tiene varios .bin (pistas de audio aparte), usa el de la pista 1.

Al abrir psx64 aparece un menú con los discos de `/psx`: elige con la cruceta
y arranca con A (o "sin disco" para ir al menú de la BIOS). La BIOS de 512 KB
no aparece en la lista aunque termine en .bin.

**Disco de prueba:** GitHub Actions genera `disco_prueba.bin`, una imagen de
CD con `hola.exe` dentro. Cópiala en `/psx/`: la BIOS la arranca
como si fuera un juego y aparece "Hola desde PSX64!" (con L se ve el texto).
También se puede generar a mano:
`python3 tools/mkhola.py hola.exe && python3 tools/mkdisc.py hola.exe disco.bin`

La BIOS tiene derechos de autor: usa un volcado de **tu propia** consola.

## 4. Ejecutar

Abre `psx64.z64` desde el menú del SummerCart64.

Mando de PlayStation en el mando de N64:

| N64 | PS1 |
|---|---|
| Cruceta o stick | Cruceta |
| A / B | ✕ / □ |
| C-derecha / C-arriba | ○ / △ |
| L / R | L1 / R1 |
| Z / C-abajo | L2 / R2 |
| C-izquierda / START | SELECT / START |

Atajos del emulador (mantén **L+R** y pulsa):

- **START**: reiniciar  **Z**: pausar/continuar
- **A**: recompilador / intérprete  **B**: información en pantalla
- **C-abajo**: dibujo con el RDP / por software
- Arriba: motor, velocidad real respecto a una PS1 y comandos de GPU.
- Con el SC64 conectado por USB, `sc64deployer debug` muestra el mismo TTY
  en el PC (más cómodo para leer logs largos).

Sin disco arranca el menú de la BIOS (tarjeta de memoria / reproductor de CD),
que ya se maneja con el mando.

El GTE (coprocesador 3D de la PS1) está completo, así que los juegos 3D ya
pueden calcular su geometría.

Para confirmar que la carga de EXE funciona, genera `hola.exe` con
`python3 tools/mkhola.py hola.exe`, cópialo como `sd:/psx/test.exe` y debería
aparecer "Hola desde PSX64!" después de los mensajes de la BIOS.

Para probar el CPU de verdad, pon como `test.exe` una suite de pruebas de CPU
para PS1 (por ejemplo las de Amidog). Las de GTE también
deberían pasar.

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

## Puente con el PC (velocidad completa)

La consola hace de pantalla y mando; el PC hace el trabajo pesado y le manda
cada imagen por el USB del SummerCart64.

Fase actual: **prueba de velocidad** con una animación de prueba.

1. Copia `puente.z64` (artefacto `puente_consola`) a la SD y ábrela en la consola.
2. Conecta el SummerCart64 al PC con un cable USB **de datos**.
3. En el PC ejecuta `puente_pc.exe` (artefacto `puente_pc`). También funciona
   `python tools/puente_pc.py` con `pip install pyserial`.
4. El PC muestra cada segundo las imágenes enviadas, las mostradas por la
   consola, los MB/s y los botones pulsados en el mando.

Juegos: pon los juegos (`.cue`+`.bin`, `.chd`, `.pbp`...) en una carpeta junto
con `puente_pc.exe` y una BIOS de PS1 (cualquier `.bin` de 512 KB, se llame como
se llame), abre `puente_pc.exe` y elige en el menú de la consola:

- **A**: jugar (continúa la partida guardada)  **B**: desde el inicio
- **START**: opciones de imagen  **L/R**: página
- En el juego, **L+R+START**: guardar y volver al menú
- **Puente automático (como un driver):** abre `puente_pc.exe` con doble clic **una sola vez**. Se instala para arrancar escondido con Windows (`puente_segundo_plano.exe`) y desde entonces basta con abrir *PSX64 Puente PC* en la consola: se conecta solo a la carpeta de `puente_pc.exe` y muestra tus juegos. Si apagas la consola o cambias de juego, guarda la partida y espera. `puente_pc.exe --ventana` lo muestra con estadísticas; `puente_automatico_quitar.bat` lo quita. Registro en `puente_registro.txt`.
- Los juegos se buscan solos en la carpeta de `puente_pc.exe` y en sus subcarpetas (hasta 2 niveles), da igual desde dónde lo abras.
- **L+R+C-izquierda**: guardado rápido · **L+R+C-derecha**: cargar el guardado rápido (aparte del guardado automático)

Opciones (se guardan en `puente_config.json`): emulador (Beetle PSX o PCSX
ReARMed), resolución 3D interna 1x-8x (supermuestreo: antialiasing), PGXP (3D
sin temblores), tramado, imagen enviada (320x240 16 bits / 640x240 8 bits /
automática), escalado en el PC (Lanczos, promedio, bilineal), suavizado de bordes
(FXAA), nitidez, filtro de la consola (suave/nítido) y fluidez/retraso.

El sonido va por el mismo USB. Las partidas se guardan solas en `guardados/`
(al volver al menú, cada minuto y al cerrar la ventana): si apagas el PC, al
volver a abrir el puente continúas donde estabas. El juego corre en el PC, así
que sin el PC encendido no puede seguir corriendo.

Opciones de línea de comandos: `--prueba`, `--puerto COM5`, `--listar`, `--diag`,
`--nucleo otro.dll`.
En la consola, L+R+B oculta o muestra la línea de información.
