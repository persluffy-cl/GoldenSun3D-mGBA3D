# Cómo ayudar a mGBA 3D / Golden Sun 3D

**Español** · [English](#english)

Gracias por querer ayudar. No hace falta saber programar para la mayoría de estas tareas.

## 1. Probar en tu consola

Lo más valioso ahora: **Old 3DS, 2DS y New 2DS XL**.

1. Instala `mgba.3dsx` (versión normal) desde Releases y juega.
2. Si algo falla (gráficos, audio, cuelgues, lentitud), abre un *issue* con la plantilla **Reporte de prueba**: consola, juego y región, versión, qué hacías y, si puedes, una captura.
3. **Capturas en 3D:** en la New 3DS, Rosalina (L + abajo + Select) → *Take screenshot* con el 3D activado guarda la imagen de cada ojo en `sd:/luma/screenshots/`. En la Old 3DS hemos visto que el juego puede quedarse pegado al salir de Rosalina (problema conocido).

## 2. Perfiles de rendimiento

La **versión de medición** (`mgba-medicion.3dsx`, aparece como "mGBA 3D (medicion)") anota tiempos por frame y *hashes* de exactitud.

1. Instálala en lugar de la normal.
2. Carga un savestate (por ejemplo, en el mapa del mundo o en una batalla). Al cargarlo empieza una medición de unos segundos.
3. Si en `sd:/3ds/mgba/` pones un archivo `repeat.on` con un número (por ejemplo `7`), repite la medición sola ese número de veces. Así basta con cargar una vez.
4. Sube `sd:/3ds/mgba/perf_det.log` y `sd:/3ds/mgba/determinism.log` en un *issue*. No contienen datos del juego ni personales.

Con eso sabemos cuánto cuesta cada parte (CPU del juego, video, audio) en tu consola, y qué optimizar.

## 3. Mapear las dos pantallas y el 3D de otros juegos

El 3D genérico ya funciona en cualquier juego de GBA, pero repartir el juego entre las dos pantallas (menús, mapas o diálogos abajo) hoy está escrito a mano solo para Golden Sun. Ideas que nos sirven:
- qué parte de la pantalla (filas o capas BG0–BG3 y sprites) debería ir abajo, y cuándo (menú abierto, batalla, mapa);
- a qué profundidad debería ir cada capa para que el 3D se vea bien;
- capturas mostrando cómo lo imaginas.

Estamos preparando un sistema de **perfiles por juego** (un archivo de texto por juego) para que esto se pueda aportar sin tocar C. Mientras tanto, propónlo en un *issue* con la etiqueta *dos pantallas*.

## 4. Código

- Compilar: `tools/gs3d/build.ps1` (ver README).
- Los natives de Golden Sun están en `src/gba/gs_*.c`. Los generados salen de `tools/gs3d/gen_native.py`, que traduce funciones Thumb a C con la temporización exacta del intérprete de mGBA.
- **Regla de oro: los natives deben ser exactos.** Con la versión de medición, el mismo savestate debe dar los mismos *hashes* en `determinism.log` con y sin tu cambio (los archivos `actab.on` alternan cada native entre corridas).
- En la Old 3DS el límite es la caché de instrucciones: el código nativo grande o poco repetido puede ser **más lento** que el intérprete. Mide siempre en la consola real.
- No subas ROMs, BIOS, savestates ni gráficos o datos extraídos de un juego.

---

<a name="english"></a>
## English

Thanks for helping. Most of this needs no programming.

1. **Test on your console** (Old 3DS, 2DS and New 2DS XL especially).
   - Report problems with the **Test report** issue template: console, game and region, version, what you were doing, and a screenshot if you can.
   - **3D screenshots:** Rosalina's *Take screenshot* saves both eyes with 3D on. Known issue: on the Old 3DS the game may hang after leaving Rosalina.
2. **Performance logs:**
   - Install the measurement build, *"mGBA 3D (medicion)"*.
   - Load a savestate: each load measures a few seconds. A `sd:/3ds/mgba/repeat.on` file holding a number repeats the run that many times.
   - Attach `perf_det.log` and `determinism.log` to an issue. They hold no game or personal data.
3. **Dual-screen and depth layouts for other games:**
   - Say which screen parts or layers belong on the bottom screen and when, and how deep each layer should sit.
   - A per-game profile file format is planned, so this won't need C.
4. **Code:**
   - Build with `tools/gs3d/build.ps1`.
   - Natives must be **exact**: same `determinism.log` hashes with and without the change, checked with the `actab.on` A/B in the measurement build.
   - Always measure on real hardware; on the Old 3DS big or rarely reused native code can be slower than the interpreter (icache).
   - Never commit ROMs, BIOS, savestates or data extracted from a game.
