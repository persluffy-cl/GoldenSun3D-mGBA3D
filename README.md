# Golden Sun 3D + mGBA 3D

**Español** · [English](#english)

**Golden Sun 3D** es una edición especial para **Golden Sun** y **Golden Sun: La Edad Perdida** en **Nintendo 3DS**, construida sobre **mGBA 3D**: un fork de [mGBA](https://mgba.io) que muestra cualquier juego de Game Boy Advance con **3D estereoscópico real**.

| | |
|:-:|:-:|
| ![Título de Golden Sun en 3D](screenshots/gs1-title-3d.gif) | ![Título de La Edad Perdida en 3D](screenshots/gs2-title-3d.gif) |
| ![Batalla de La Edad Perdida con el estado del grupo y el menú en la pantalla inferior](screenshots/gs2-battle-3d.gif) | ![Mapa del mundo de Golden Sun con el mapa completo en la pantalla inferior](screenshots/gs1-worldmap-3d.gif) |
| *La Edad Perdida: batalla con el estado del grupo y el menú abajo* | *Golden Sun: mapa del mundo, con el mapa completo abajo* |
| ![Santuario con el minimapa abajo, caminando con Garet](screenshots/gs1-field-minimap-3d.gif) | ![Batalla contra un jefe, con el estado del grupo y el menú abajo](screenshots/gs1-boss-battle-3d.gif) |
| *Minimapa abajo, y caminando con **Garet** en vez de Hans* | *Batalla contra un jefe: estado del grupo y menú abajo* |

*Las capturas alternan la imagen del ojo izquierdo y la del derecho: así se ve la profundidad sin lentes.*

## Instalar en 3 pasos

<img src="screenshots/qr-cia.png" width="200" align="right" alt="Código QR para instalar Golden Sun 3D con FBI">

1. **Instala el CIA:** en la 3DS abre **FBI** → *Remote Install* → *Scan QR Code* y escanea este código. FBI descarga e instala **Golden Sun 3D** directo desde GitHub. También puedes descargar [`GoldenSun3D.cia`](https://github.com/persluffy-cl/GoldenSun3D-mGBA3D/releases/latest/download/GoldenSun3D.cia), copiarlo a la SD e instalarlo con FBI.
2. **Copia tu ROM** de Golden Sun o La Edad Perdida (en español o en inglés) a `sd:/roms/gba/`. No incluimos ROMs: tiene que ser una copia de tu propio cartucho.
3. **Abre "Golden Sun 3D"** desde el menú HOME: encuentra la ROM solo, pregunta el idioma y entra al juego con todas las mejoras.

Necesitas una 3DS con [custom firmware (Luma3DS)](https://3ds.hacks.guide/) y FBI. Para el sonido, la SD debe tener `sd:/3ds/dspfirm.cdc`, que se crea una sola vez con [DSP1](https://github.com/zoogie/DSP1). Para actualizar, instala el CIA nuevo encima: tus partidas y tu configuración se mantienen.

> ⚠️ **Beta (v0.1).** Funciona y se puede jugar, pero no está todo pulido. Necesitamos ayuda para probarlo en más consolas y juegos (ver [Cómo ayudar](#cómo-ayudar)).

## Qué tiene

**Para cualquier juego de GBA (mGBA 3D):**
- **3D estereoscópico:** los fondos y los sprites se separan en capas a distinta profundidad. Funciona con el deslizador 3D de la consola.
- Optimizaciones del emulador para la 3DS: el código del juego se emula más rápido, con perfil PGO y mejor distribución del código en memoria.

**Golden Sun 3D (Golden Sun 1 y La Edad Perdida, ROM española o inglesa de USA/Europa):**
- **Pantalla de título en 3D:** el logo flota sobre el fondo, y el "TM" pasa a ser nuestro sello **"3D"**. También en el menú de título y en el logo de la pantalla inferior durante las batallas.
- **Las dos pantallas en uso:**
  - minimapa en la pantalla inferior (mapa del mundo y zonas);
  - diálogos y menús abajo;
  - menús de batalla abajo.
- **Batallas:** efectos de batalla flotando en 3D y opción de fondo de batalla completo, sin franjas.
- **Cambiar el personaje con el que caminas:** en vez de Hans (Isaac) en GS1 o Félix en La Edad Perdida, el personaje del campo puede ser **el primero del grupo**. Cambias el orden del grupo en el menú del juego y el que quede primero es el que camina. *Limitación:* algunas animaciones que solo existen para el protagonista no tienen equivalente, así que en escaleras, escalas y algunas escenas **vuelve a aparecer Hans** (o se ve al personaje de espaldas). Con la opción "First, Isaac on stairs" es Hans quien aparece en esos momentos.
- **Password de transferencia automático (GS1 → La Edad Perdida):** ya no hace falta anotar ni escribir las 260 letras del password de oro. Funciona con los originales y con Reloaded → Reloaded 2.
  1. **En Golden Sun 1:** en el menú de título, toca el botón de la pantalla inferior *"Toca aquí para transferir a Golden Sun 2 (Enviar)"*. Abre la opción de enviar, que normalmente se esconde detrás de Izquierda + R + B. Elige tu partida y el password **de oro**. Cuando aparece en pantalla, se copia solo a la SD.
  2. **En La Edad Perdida:** al empezar una partida nueva, en la parte de la transferencia por password elige **oro**. No escribas ni toques nada: deja el password **vacío** y dale a **Aceptar**. El juego toma solo el password de oro guardado en la SD.

  | Golden Sun: botón de transferencia | La Edad Perdida |
  |:-:|:-:|
  | ![Menú de título de GS1 con el sello 3D y el botón "Toca aquí para transferir a Golden Sun 2 (Enviar)"](screenshots/gs1-title-menu-transfer.gif) | ![Menú de título de La Edad Perdida con el sello 3D](screenshots/gs2-title-menu-3d.gif) |
  | *El menú de título, con el "3D" en lugar del TM* | *También con su "3D"* |
- **Batallas aleatorias y recompensas, desde la pantalla inferior:** en el campo y en el mapa del mundo, abajo a la derecha, hay dos letreros táctiles. Los dos quedan guardados y funcionan en GS1, La Edad Perdida, Reloaded y Reloaded 2.
  - **"Batallas"**: **ON** (verde) → **50%** (amarillo) → **25%** (naranjo) → **OFF** (rojo). Con 50% o 25% las batallas aleatorias salen dos o cuatro veces menos; con OFF no salen. Las batallas de la historia y los jefes siguen siempre. También en *Configure* → *Random battles*.
  - **"Recompensas"**: **x1 → x1.5 → x2 → x3 → x4**. Multiplica la experiencia y las monedas de cada batalla; el juego muestra los totales ya multiplicados. También en *Configure* → *Battle rewards*.
  - Para un ritmo tipo "modo historia", por ejemplo: **Batallas 25% + Recompensas x4** (cuatro veces menos batallas, el mismo nivel de personajes).
  - Si prefieres no ver los letreros: *Configure* → *Switches on bottom screen* → **Hide**. Los ajustes siguen funcionando y se cambian desde *Configure*.
- **Audio lento para Old 3DS:** cuando el juego no llega a velocidad completa, el audio puede ir con pausas, ralentizado o estirado.
- Natives (código nativo escrito para las partes más pesadas del juego) que hacen correr **GS1 a velocidad completa en New 3DS**.

### ¿Qué es Golden Sun Reloaded?

**Golden Sun Reloaded** y **Golden Sun Reloaded 2** son *hacks* hechos por fans, creados por **Caledor**, sobre Golden Sun y La Edad Perdida. Son versiones adaptadas para ser **más difíciles**, con batallas y mecánicas retrabajadas y mejoras de jugabilidad. Golden Sun 3D los reconoce y les da las mismas funciones: 3D, las dos pantallas y el password de transferencia de Reloaded a Reloaded 2. En el selector aparecen como dificultad **Difícil (Reloaded)**. El parche se descarga desde su fuente oficial y se aplica a tu propia ROM (ver [Instalación](#instalación)). Todo el mérito de esos hacks es de Caledor.

## Cómo se usa

**Elegir el juego:** al abrir mGBA 3D aparece el explorador de archivos de la SD. Si tienes juegos de Golden Sun, se agrupan en una sola entrada **"Golden Sun"**. Al elegirla:
1. Si tienes juegos en español y en inglés, pregunta el **idioma**: *Espanol* o *English*.
2. Si tienes los originales y también Reloaded, pregunta la **dificultad**: *Normal (originales)* o *Difícil (Reloaded)*.
3. Después eliges **Golden Sun 1** o **Golden Sun 2: La Edad Perdida**.

| Lista de juegos | Elegir dificultad |
|:-:|:-:|
| ![Explorador de archivos con la entrada Golden Sun](screenshots/menu-game-list.png) | ![Menú de dificultad: Normal (originales) o Difícil (Reloaded)](screenshots/menu-difficulty.png) |

**Botones de mGBA 3D durante el juego:**

| Botón | Qué hace |
|---|---|
| **X** | Abre el menú de pausa: *Unpause*, *Save state* / *Load state* (estados 1–9), *Take screenshot*, *Cheats*, *Configure*, *Reset game*, *Exit game*. |
| **Y** | Cambia el modo de pantalla (tamaño de la imagen y en qué pantalla se ve). |
| **C-Stick ↑ / ↓** (New 3DS) | Sube o baja el brillo. |
| **Deslizador 3D** | Ajusta la profundidad del 3D; abajo del todo, sin 3D. |

En los menús: **A** elige, **B** vuelve.

**Opciones:** menú de pausa (**X**) → **Configure**. Los nombres están en inglés:

| Configure (opciones de mGBA) | Configure (opciones de Golden Sun) |
|:-:|:-:|
| ![Menú Configure, primera parte](screenshots/menu-configure-1.gif) | ![Menú Configure, opciones de Golden Sun](screenshots/menu-configure-2.gif) |
| *Capturas de una Old 3DS* | |

| Opción | Valores | Para qué |
|---|---|---|
| Sync | Loose / Strict | *Loose* es más rápido (puede cortar la imagen); *Strict* tiene menos retraso. |
| Screen mode | Pixel-Accurate / Aspect-Ratio Fit / Stretched, arriba o abajo | Tamaño de la imagen y pantalla. |
| Filtering | Bilinear (smoother / pixelated / ultrasharp) | Suavizado de la imagen. |
| Screen darkening | None / Dark / Very dark / Grayed | Oscurece la pantalla que no se usa. |
| Color correction | Off / Soft / Medium / GBA LCD | Colores como en la pantalla de una GBA. |
| Map on bottom screen | Off / On (Golden Sun) | Minimapa abajo. |
| Map sprites | None / Objects / Objects and people | Qué se dibuja en el minimapa. |
| Dialog boxes | Normal / No background / Text only / Semi-transparent | Estilo de los diálogos. |
| Windows on bottom screen | Off / Dialogs / Dialogs and menus / Menus only | Qué ventanas del campo pasan abajo. |
| Battle windows on bottom | Off / Menus (messages on top) / Menus and messages | Qué ventanas de batalla pasan abajo. |
| Battle effects in 3D | Off / Floating effects | Efectos de batalla flotando en 3D. |
| Battle letterbox | Original / Full background | Fondo de batalla con o sin franjas. |
| Random battles | On / 50% / 25% / Off | Batallas aleatorias; también con el letrero táctil "Batallas" de la pantalla inferior. |
| Battle rewards | x1 / x1.5 / x2 / x3 / x4 | Experiencia y monedas por batalla; también con el letrero táctil "Recompensas". |
| Switches on bottom screen | Show / Hide | Muestra u oculta los letreros "Batallas" y "Recompensas" (ocultos, los ajustes siguen activos). |
| Field leader | Isaac / First in party / First, Isaac on stairs | Personaje que camina (ver arriba). |
| Auto frameskip | Off / When slow | Salta cuadros cuando el juego va lento. |
| Slow audio | Gaps / Slowed down / Stretched | Cómo suena cuando no llega a velocidad completa (recomendado: *Gaps*). |

Las opciones de Golden Sun no afectan a otros juegos.

## Compatibilidad

| Consola | Golden Sun 1 | La Edad Perdida | Otros juegos de GBA |
|---|---|---|---|
| New 3DS / New 2DS XL | ✅ Optimizado casi por completo: velocidad completa | 🟡 Optimización en proceso: casi completa | ✅ 3D genérico |
| Old 3DS / 2DS | 🟡 Optimización en proceso: ~20-27 fps (el audio lento ayuda) | ⏸️ Optimización en espera: funciona, pero más lento | 🟡 Según el juego |

**Estado de la optimización:**
- **New 3DS:** Golden Sun 1 es el único optimizado casi por completo. La Edad Perdida está en proceso.
- **Old 3DS / 2DS:** estamos optimizando Golden Sun 1. La Edad Perdida queda en espera hasta terminar con GS1.

Los cuatro juegos (GS1, La Edad Perdida, Reloaded y Reloaded 2) abren y se juegan en Old y New 3DS.

**Versiones en inglés (USA/Europa, sirve también la del Reino Unido):** tienen las mismas funciones: 3D, las dos pantallas, minimapa, menús abajo y la transferencia del password de oro. Las partidas guardadas (`.sav`) en español se pueden usar en inglés y al revés, pero los *save states* no. En La Edad Perdida en inglés, la pantalla del password de oro se ve vacía aunque ya está cargado: pulsa **Start** y sale *"Password accepted"*.

| ROM | Código | SHA-1 | Estado |
|---|---|---|---|
| Golden Sun (España) | AGSS | `de0bdc889594b012cad213ca83707feb81ada28b` | ✅ Todo (incluidas las optimizaciones) |
| Golden Sun: La Edad Perdida (España) | AGFS | — | ✅ Funciones de 3D e interfaz |
| Golden Sun (USA, Europa) | AGSE | `5c4695205413df7db52b9a184815a07783999971` | ✅ 3D, interfaz y casi todas las optimizaciones |
| Golden Sun: The Lost Age (USA, Europa) | AGFE | `b500663220cb9bf56b9f8e8c0c544f1d6fa3a824` | 🟡 3D e interfaz; todavía sin las optimizaciones de La Edad Perdida (más lento) |
| Golden Sun Reloaded (parche aplicado) | AGSI | `a74fae720f6e30a4efe58699957a26dd713bc232` | 🟡 3D e interfaz; parte de las optimizaciones |
| Golden Sun Reloaded 2 (parche aplicado) | AGFI | `bd9cad7f0dae74b664e67f3f2decbbb9a9856a6b` | 🟡 3D e interfaz |
| Otras regiones | — | — | 🟡 3D genérico, sin las optimizaciones de Golden Sun |

**Otros juegos probados con el 3D genérico:**

| Juego | Tipo |
|---|---|
| Pokémon Esmeralda | Original |
| Pokémon Rojo Fuego | Original |
| Pokémon Mundo Misterioso: Equipo de Rescate Rojo | Original |
| Pokémon Quetzal (alpha 8, en español) | **Hack ROM** |
| Mario & Luigi: Superstar Saga | Original |
| The Legend of Zelda: The Minish Cap | Original |
| Metroid: Zero Mission | Original |
| Mega Man Zero | Original |
| Final Fantasy Tactics Advance | Original |
| Dragon Ball Z: The Legacy of Goku II | Original |
| Dragon Ball Z: Buu's Fury (traducción al español) | Traducción de fans |

Las **hack ROMs** y traducciones de fans (como Pokémon Quetzal) funcionan igual que el juego en el que se basan. **Todavía no les mapeamos las dos pantallas:** ahí es donde más puede ayudar la comunidad. Si pruebas otro juego, cuéntanos en un *issue*.

## Instalación

**Con el CIA (lo más fácil):** ver [Instalar en 3 pasos](#instalar-en-3-pasos). Aparece en el menú HOME como **Golden Sun 3D** y busca solo las ROMs de Golden Sun en `sd:/roms/gba/`, `sd:/roms/`, `sd:/gba/` o la última carpeta que usaste. Si no encuentra ninguna, te dice dónde copiarla.

**Con el Homebrew Launcher (`.3dsx`):**
1. Necesitas una 3DS con [custom firmware (Luma3DS)](https://3ds.hacks.guide/) y el Homebrew Launcher.
2. Descarga `mgba.3dsx` de [Releases](../../releases) y cópialo a `sd:/3ds/mgba/` en la tarjeta SD.
3. Copia **tu propia ROM** a la SD. **No incluimos ROMs ni archivos del juego:** tienes que hacer una copia de tu cartucho original.
4. Para el audio, la SD debe tener `sd:/3ds/dspfirm.cdc`. Se obtiene con [DSP1](https://github.com/zoogie/DSP1).
5. Abre **mGBA 3D** desde el Homebrew Launcher.

El CIA y el `.3dsx` comparten las partidas y la configuración (`sd:/3ds/mgba/` y la carpeta de tus ROMs): puedes usar cualquiera de los dos.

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
- **Golden Sun Recompiled (GSRecomp):** de **Shmargus** ([github.com/Shmargus/GSRecomp](https://github.com/Shmargus/GSRecomp)). Sus notas y tablas de direcciones sobre el contador de batallas aleatorias y el cálculo de experiencia y monedas de Golden Sun y La Edad Perdida hicieron posibles los letreros "Batallas" y "Recompensas". ¡Muchas gracias!
- **Golden Sun Reloaded y Reloaded 2:** hacks de **Caledor**, versiones más difíciles de Golden Sun y La Edad Perdida, junto a la comunidad [Golden Sun Hacking](http://forum.goldensunhacking.net/). Gracias por mantener vivo Golden Sun.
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

**Golden Sun 3D (GS1 and The Lost Age, Spanish or English USA/Europe ROMs; UK copies are the same ROM):**
- 3D title screen, with the "TM" replaced by our **"3D"** mark (also on the title menu and the bottom-screen logo in battles);
- minimap, dialogs, menus and battle menus on the bottom screen;
- floating battle effects and full-screen battle backgrounds;
- **walk as another character:** the field sprite can be the first party member instead of Isaac (GS1) or Felix (The Lost Age). Reorder the party in the game's menu to choose. *Limitation:* animations that only exist for the hero (stairs, ladders, some scenes) have no equivalent, so Isaac shows up again there;
- automatic Gold password transfer from GS1 to The Lost Age (also Reloaded → Reloaded 2). In GS1, touch the bottom-screen button on the title menu to open the hidden Send option and show the **Gold** password: it is copied to the SD. In The Lost Age, at the password transfer choose **Gold**, leave the password **empty** and press **Accept**: the saved password is used;
- **random battles and battle rewards from the bottom screen:** in the field, touch "Batallas" to cycle random battles On / 50% / 25% / Off (story battles and bosses still happen), and "Recompensas" to multiply experience and coins x1 / x1.5 / x2 / x3 / x4 (also in *Configure*). For example, 25% + x4 means a quarter of the battles at the same character level. *Configure* → *Switches on bottom screen* → *Hide* removes the two labels (the settings stay on);
- a slow-audio mode for the Old 3DS;
- natives (native code for the game's heaviest routines) that run **GS1 at full speed on the New 3DS**.

**Golden Sun Reloaded:** *Golden Sun Reloaded* and *Reloaded 2* are fan-made hacks by **Caledor** of GS1 and The Lost Age: harder versions with reworked battles and mechanics and gameplay improvements. Golden Sun 3D supports them with the same features; they show up as the *Difícil (Reloaded)* difficulty. Get the patch from its official source and apply it to your own ROM. All credit for the hacks goes to Caledor.

**How to use:**
- Screenshots above: the field with the minimap below while walking as **Garet**, a boss battle, the title-screen transfer button and the *Configure* menu.
- The file browser groups your Golden Sun ROMs under one **"Golden Sun"** entry. Pick the language (*Espanol* / *English*) and the difficulty (*Normal* = originals, *Difícil* = Reloaded) when you have both, then GS1 or GS2. See the screenshots above.
- **In game:** **X** opens the pause menu (states, screenshot, cheats, *Configure*, reset, exit); **Y** changes the screen mode; the C-Stick (New 3DS) sets brightness; the 3D slider sets depth.
- **Options:** pause menu → **Configure**. The table above lists them all.

**Games tested with generic 3D:** Pokémon Emerald, FireRed and Mystery Dungeon: Red Rescue Team; **Pokémon Quetzal (ROM hack)**; Mario & Luigi: Superstar Saga; Minish Cap; Metroid: Zero Mission; Mega Man Zero; FFTA; DBZ: Legacy of Goku II; DBZ: Buu's Fury (fan translation). ROM hacks and fan translations work like the game they're based on.

**Compatibility:**
- **New 3DS:** GS1 is the only game optimized almost completely (full speed); The Lost Age is in progress (nearly full speed).
- **Old 3DS / 2DS:** GS1 optimization in progress (~20–27 fps); The Lost Age is on hold until GS1 is done (it runs, slower).
- All four games (GS1, The Lost Age, Reloaded, Reloaded 2) boot and play on Old and New 3DS.
- **English (USA/Europe) versions:** same features, including the Gold password transfer. GS1 has almost all the speed-ups; The Lost Age doesn't have its speed-ups yet (slower in places). Spanish `.sav` saves work in English and vice versa; save states don't. In The Lost Age the Gold password screen looks empty though the password is loaded: press **Start** to get *"Password accepted"*.
- **Other GBA games:** generic 3D works (list above); their dual-screen layouts are not mapped yet.
- **ROM hashes:** see the table above.

**Install in 3 steps (CIA):**

<img src="screenshots/qr-cia.png" width="200" align="right" alt="QR code to install Golden Sun 3D with FBI">

1. **Install the CIA:** on the 3DS open **FBI** → *Remote Install* → *Scan QR Code* and scan this code; FBI downloads and installs **Golden Sun 3D** straight from GitHub. Or download [`GoldenSun3D.cia`](https://github.com/persluffy-cl/GoldenSun3D-mGBA3D/releases/latest/download/GoldenSun3D.cia), copy it to the SD card and install it with FBI.
2. **Copy your ROM** of Golden Sun or The Lost Age (Spanish or English) to `sd:/roms/gba/`. No ROMs are included: use a dump of your own cartridge.
3. **Open "Golden Sun 3D"** from the HOME menu: it finds the ROM by itself, asks the language and starts the game with all the features.

You need a 3DS with [custom firmware (Luma3DS)](https://3ds.hacks.guide/) and FBI. For sound, the SD card needs `sd:/3ds/dspfirm.cdc` (made once with [DSP1](https://github.com/zoogie/DSP1)). To update, install the new CIA over it: your saves and settings stay.

**Homebrew Launcher instead:** copy `mgba.3dsx` from [Releases](../../releases) to `sd:/3ds/mgba/` and open **mGBA 3D**. The CIA and the 3dsx share saves and settings.

**Golden Sun Reloaded:** get the patch from its official source and apply it to your own ROM.

**Help wanted:**
- Old 3DS / 2DS testing;
- performance logs from the measurement build (`perf_det.log`);
- dual-screen and depth layouts for other games;
- design and UI ideas for Golden Sun.

See [docs/3d/CONTRIBUTING.md](docs/3d/CONTRIBUTING.md).

**Credits:**
- **mGBA** by **Vicki Pfau (endrift)** and contributors (MPL-2.0, kept by this fork);
- **Golden Sun** © **Nintendo / Camelot Software Planning**;
- **Golden Sun Reloaded / Reloaded 2** (harder versions of GS1 and The Lost Age) by **Caledor**, with the Golden Sun Hacking community;
- **Golden Sun Recompiled (GSRecomp)** by **Shmargus**: its notes and address tables on the random encounter counter and the battle reward tally made the "Batallas" and "Recompensas" switches possible, thank you;
- **devkitPro / libctru / citro3d**;
- **mGBA 3D / Golden Sun 3D** by [persluffy-cl](https://github.com/persluffy-cl).

**Legal:** a non-profit fan project, not affiliated with Nintendo, Camelot or the mGBA authors. No ROMs, BIOS or game assets are included; Golden Sun features work on your own copy's data at run time.
