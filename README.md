# Golden Sun 3D + mGBA 3D

**Español** · [English](#english)

**Golden Sun 3D** es una edición especial para **Golden Sun** y **Golden Sun: La Edad Perdida** en **Nintendo 3DS**, construida sobre **mGBA 3D**: un fork de [mGBA](https://mgba.io) que muestra cualquier juego de Game Boy Advance con **3D estereoscópico real**.

| | |
|:-:|:-:|
| ![Título de Golden Sun en 3D](screenshots/gs1-title-3d.gif) | ![Título de La Edad Perdida en 3D](screenshots/gs2-title-3d.gif) |
| ![Pueblo con el diálogo en la pantalla inferior](screenshots/gs1-town-3d.gif) | ![Batalla con el menú en la pantalla inferior](screenshots/gs1-battle-3d.gif) |

*Las capturas alternan la imagen del ojo izquierdo y la del derecho: así se ve la profundidad sin lentes.*

> ⚠️ **Beta (v0.1).** Funciona y se puede jugar, pero no está todo pulido. Necesitamos ayuda para probarlo en más consolas y juegos (ver [Cómo ayudar](#cómo-ayudar)).

## Qué tiene

**Para cualquier juego de GBA (mGBA 3D):**
- **3D estereoscópico:** los fondos y los sprites se separan en capas a distinta profundidad. Funciona con el deslizador 3D de la consola.
- Optimizaciones del emulador para la 3DS: el código del juego se emula más rápido, con perfil PGO y mejor distribución del código en memoria.

**Golden Sun 3D (Golden Sun 1 y La Edad Perdida, ROM española):**
- **Pantalla de título en 3D:** el logo flota sobre el fondo, y el "TM" pasa a ser nuestro sello **"3D"**.
- **Las dos pantallas en uso:**
  - minimapa en la pantalla inferior (mapa del mundo y zonas);
  - diálogos y menús abajo;
  - menús de batalla abajo.
- **Batallas:** efectos de batalla flotando en 3D y opción de fondo de batalla completo, sin franjas.
- **Personaje principal en el campo:** Isaac, el primero del grupo, o el primero con Isaac en las escaleras.
- **Audio lento para Old 3DS:** cuando el juego no llega a velocidad completa, el audio puede ir con pausas, ralentizado o estirado.
- Natives (código nativo escrito para las partes más pesadas del juego) que hacen correr **GS1 a velocidad completa en New 3DS**.

Todo se configura en el menú de pausa de mGBA, sección **Golden Sun**.

## Compatibilidad

| Consola | Golden Sun 1 | La Edad Perdida | Otros juegos de GBA |
|---|---|---|---|
| New 3DS / New 2DS XL | ✅ Optimizado casi por completo: velocidad completa | 🟡 Optimización en proceso: casi completa | ✅ 3D genérico |
| Old 3DS / 2DS | 🟡 Optimización en proceso: ~20-27 fps (el audio lento ayuda) | ⏸️ Optimización en espera: funciona, pero más lento | 🟡 Según el juego |

**Estado de la optimización:**
- **New 3DS:** Golden Sun 1 es el único optimizado casi por completo. La Edad Perdida está en proceso.
- **Old 3DS / 2DS:** estamos optimizando Golden Sun 1. La Edad Perdida queda en espera hasta terminar con GS1.

Los cuatro juegos (GS1, La Edad Perdida, Reloaded y Reloaded 2) abren y se juegan en Old y New 3DS.

| ROM | Código | SHA-1 | Estado |
|---|---|---|---|
| Golden Sun (España) | AGSS | `de0bdc889594b012cad213ca83707feb81ada28b` | ✅ Todo (incluidas las optimizaciones) |
| Golden Sun: La Edad Perdida (España) | AGFS | — | ✅ Funciones de 3D e interfaz |
| Golden Sun Reloaded (parche aplicado) | AGSI | `a74fae720f6e30a4efe58699957a26dd713bc232` | 🟡 3D e interfaz; parte de las optimizaciones |
| Golden Sun Reloaded 2 (parche aplicado) | AGFI | `bd9cad7f0dae74b664e67f3f2decbbb9a9856a6b` | 🟡 3D e interfaz |
| Otras regiones | — | — | 🟡 3D genérico, sin las optimizaciones de Golden Sun |

Juegos en los que ya probamos el 3D genérico: Mario & Luigi: Superstar Saga, The Legend of Zelda: The Minish Cap, Metroid: Zero Mission, Pokémon Esmeralda y Rojo Fuego, Dragon Ball Z: The Legacy of Goku II, Final Fantasy Tactics Advance y Mega Man Zero. **Todavía no les mapeamos las dos pantallas:** ahí es donde más puede ayudar la comunidad.

## Instalación

1. Necesitas una 3DS con [custom firmware (Luma3DS)](https://3ds.hacks.guide/) y el Homebrew Launcher.
2. Descarga `mgba.3dsx` de [Releases](../../releases) y cópialo a `sd:/3ds/mgba/` en la tarjeta SD.
3. Copia **tu propia ROM** a la SD. **No incluimos ROMs ni archivos del juego:** tienes que hacer una copia de tu cartucho original.
4. Para el audio, la SD debe tener `sd:/3ds/dspfirm.cdc`. Se obtiene con [DSP1](https://github.com/zoogie/DSP1).
5. Abre **mGBA 3D** desde el Homebrew Launcher.

**Golden Sun Reloaded:** descarga el parche desde la página oficial del hack (comunidad [Golden Sun Hacking](http://forum.goldensunhacking.net/)), aplícalo a tu ROM original siguiendo sus instrucciones y compara el SHA-1 con la tabla. No distribuimos el parche ni ROMs parchadas.

## Cómo ayudar

¡Toda ayuda suma! Lo que más necesitamos:
- **Pruebas en Old 3DS y 2DS:** cuánto rinde, si hay errores gráficos o de audio, o si se cuelga.
- **Perfiles de rendimiento:** con la versión de medición (`mgba-medicion.3dsx` en Releases) la consola anota tiempos en `sd:/3ds/mgba/perf_det.log`. Súbelo en un *issue*.
- **Mapear las dos pantallas en otros juegos:** decidir qué parte va arriba y qué parte abajo, y a qué profundidad va cada capa.
- **Mejoras de diseño e interfaz para Golden Sun:** ideas, capturas y propuestas.

Detalles en [docs/3d/CONTRIBUTING.md](docs/3d/CONTRIBUTING.md). Para reportar un problema usa la plantilla de *issues*.

## Compilar

Con [devkitPro](https://devkitpro.org/) (devkitARM, libctru, citro3d) instalado, en Windows desde PowerShell:

```powershell
tools\gs3d\build.ps1            # versión normal, con el perfil PGO de pgo/
tools\gs3d\build.ps1 -Perf      # versión de medición (logs, hashes, A/B)
```

El generador de natives (`tools/gs3d/gen_native.py`) traduce funciones Thumb del juego a C con la temporización exacta del intérprete. Necesita **tu ROM** (`--rom`). Ver [docs/3d/CONTRIBUTING.md](docs/3d/CONTRIBUTING.md).

## Créditos y agradecimientos

- **mGBA:** creado por **Vicki Pfau (endrift)** y sus colaboradores. Este proyecto es un fork de mGBA y mantiene su licencia, la **Mozilla Public License 2.0** (ver [LICENSE](LICENSE)). El README original de mGBA está en [README.mgba.md](README.mgba.md).
- **Golden Sun** y **Golden Sun: La Edad Perdida:** © 2001–2002 **Nintendo / Camelot Software Planning**. Gracias por estos juegos.
- **Golden Sun Reloaded:** hack de **Caledor** y la comunidad [Golden Sun Hacking](http://forum.goldensunhacking.net/). Gracias por mantener vivo Golden Sun.
- **devkitPro, libctru y citro3d:** las herramientas con las que se compila para 3DS.
- **mGBA 3D / Golden Sun 3D:** [persluffy-cl](https://github.com/persluffy-cl).

## Aviso legal

Proyecto de fans, **sin fines de lucro y no afiliado a Nintendo, Camelot ni a los autores de mGBA**. Golden Sun es marca registrada de Nintendo. **Este repositorio no contiene ROMs, BIOS ni recursos gráficos o de audio de ningún juego.** Las funciones específicas de Golden Sun trabajan sobre los datos de tu propia copia, en tiempo de ejecución.

---

<a name="english"></a>
## English

**Golden Sun 3D** is a special edition for **Golden Sun** and **Golden Sun: The Lost Age** on the **Nintendo 3DS**, built on **mGBA 3D**: a fork of [mGBA](https://mgba.io) that shows any Game Boy Advance game in **real stereoscopic 3D**.

> ⚠️ **Beta (v0.1).** Playable, not everything is polished yet. We need help testing it on more consoles and games.

**Any GBA game (mGBA 3D):** stereoscopic 3D (backgrounds and sprites on separate depth layers, following the 3D slider), plus emulator speed-ups for the 3DS (faster CPU emulation, PGO profile, hot/cold code layout).

**Golden Sun 3D (GS1 and The Lost Age, Spanish ROMs):**
- 3D title screen, with the "TM" replaced by our **"3D"** mark;
- minimap, dialogs, menus and battle menus on the bottom screen;
- floating battle effects and full-screen battle backgrounds;
- choice of field leader;
- a slow-audio mode for the Old 3DS;
- natives (native code for the game's heaviest routines) that run **GS1 at full speed on the New 3DS**.

All options are in mGBA's menu, under **Golden Sun**.

**Compatibility:**
- **New 3DS:** GS1 is the only game optimized almost completely (full speed); The Lost Age is in progress (nearly full speed).
- **Old 3DS / 2DS:** GS1 optimization in progress (~20–27 fps); The Lost Age is on hold until GS1 is done (it runs, slower).
- All four games (GS1, The Lost Age, Reloaded, Reloaded 2) boot and play on Old and New 3DS.
- **Other GBA games:** generic 3D works (tried: Mario & Luigi, Minish Cap, Metroid: Zero Mission, Pokémon Emerald/FireRed, DBZ: Legacy of Goku II, FFTA, Mega Man Zero); their dual-screen layouts are not mapped yet.
- **ROM hashes:** see the table above.

**Install:**
1. Copy `mgba.3dsx` from [Releases](../../releases) to `sd:/3ds/mgba/` (needs Luma3DS + the Homebrew Launcher, and `sd:/3ds/dspfirm.cdc` for sound).
2. Add **your own legally dumped ROM**. No ROMs or game files are included.
3. **Golden Sun Reloaded:** get the patch from its official source and apply it to your own ROM.

**Help wanted:**
- Old 3DS / 2DS testing;
- performance logs from the measurement build (`perf_det.log`);
- dual-screen and depth layouts for other games;
- design and UI ideas for Golden Sun.

See [docs/3d/CONTRIBUTING.md](docs/3d/CONTRIBUTING.md).

**Credits:**
- **mGBA** by **Vicki Pfau (endrift)** and contributors (MPL-2.0, kept by this fork);
- **Golden Sun** © **Nintendo / Camelot Software Planning**;
- **Golden Sun Reloaded** by **Caledor** and the Golden Sun Hacking community;
- **devkitPro / libctru / citro3d**;
- **mGBA 3D / Golden Sun 3D** by [persluffy-cl](https://github.com/persluffy-cl).

**Legal:** a non-profit fan project, not affiliated with Nintendo, Camelot or the mGBA authors. No ROMs, BIOS or game assets are included; Golden Sun features work on your own copy's data at run time.
