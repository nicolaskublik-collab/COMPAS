# COMPAS (Compás)

Reproductor multitrack local para preparar canciones y setlists.

## Usar la app en cualquier computadora

No hace falta compilar nada para tocar con COMPAS:

1. Descarga `Compas-Setup-<versión>-x64.exe` de la sección **Releases** del repositorio en GitHub.
2. Ejecútalo. Como el instalador no está firmado, Windows SmartScreen puede avisar: elige «Más información» → «Ejecutar de todas formas».
3. Instala el driver ASIO de tu interfaz de audio. Si no tiene, usa WASAPI.
4. Para llevar un setlist, expórtalo como `.compas` y copia también la carpeta de multitracks. Al importarlo, o si la app avisa que faltan archivos, elige la carpeta donde están ahora.

Visual Studio Build Tools, CMake y Node.js solo hacen falta para modificar el código (ver abajo).

## Ejecutar en Windows (desarrollo)

1. Instala Node.js.
2. Instala Visual Studio Build Tools con **Desarrollo para el escritorio con C++** y CMake.
3. Desde esta carpeta, ejecuta `npm install`.
4. Ejecuta `npm start`. Esto compila el motor de audio nativo antes de abrir la aplicación.

`npm run check` comprueba la sintaxis de JavaScript y compila el motor nativo.
`npm run test:native` comprueba pitch y su alineación exacta con el click, sincronía de tempo opcional, protección de guías, ruteo y salidas faltantes, transiciones, bucles, fundidos de pausa y búsqueda, caché de análisis en 16 bits, caché de canciones transportadas y el generador de pads (fundidos, transición entre notas, ruteo e independencia del transporte).
`npm run test:js` comprueba la detección de pistas guía, la relocalización de archivos movidos y el límite de tamaño de la caché.
`npm run dist:win` compila el motor y genera un instalador Windows x64 en `dist`.

## Uso inicial

- Al abrir la app, crea o elige un setlist para el servicio o evento, por ejemplo **Culto domingo AM**, **Culto domingo PM** o **Culto sábado**.
- Dentro del setlist, usa **Explorar canciones** para agregar canciones de la biblioteca. Cada setlist mantiene su propia selección y orden.
- Selecciona una canción dentro del setlist para abrir su mezcla y reproducirla. Puedes quitarla del setlist sin quitarla de la biblioteca.
- Ordena las canciones con las flechas del detalle del setlist; esos números también permiten saltar directamente con las teclas 1–9.
- Con la música detenida, al elegir una canción (cola, flechas o números) el motor la carga en segundo plano; Espacio la inicia al instante.
- Con la música sonando, elegir otra canción **no corta la actual**: la deja «en espera» y la precarga. Espacio (o «Iniciar ahora») la arranca con un fundido corto; Esc la cancela. Si la canción actual termina o la detienes, la que estaba en espera queda lista para Espacio.
- Unos segundos después de iniciar una canción, la siguiente del setlist se carga sola en segundo plano y aparece como «SIGUIENTE · CARGADA»: pasar a ella con → y Espacio es inmediato. Una canción que pongas en espera tiene prioridad sobre esta precarga.
- El motor sigue respondiendo a Pausa, Detener y Búsqueda mientras carga otra canción.
- El botón «Setlist actual» abre rápidamente el detalle de la lista seleccionada.
- Usa **Exportar setlist** para guardar un archivo `.compas` con el orden, la mezcla y las rutas relativas de las pistas; al exportar, elige una carpeta raíz que contenga todos los stems. **Importar .compas** incorpora una copia del setlist y, si las pistas no se encuentran, permite elegir otra carpeta raíz conservando la estructura de subcarpetas.
- El visor muestra picos de forma de onda por pista calculados y cacheados al decodificar el audio. Un Web Worker prepara el dibujo fuera del hilo principal; haz clic en el visor para buscar. Agrega puntos, marca inicio y fin de regiones y activa la repetición de una región.
- El transporte conserva el contador, Play/Pausa, Reiniciar y Detener; la posición se cambia desde el visor de onda.
- Por defecto, Espacio reproduce/pausa, las flechas recorren el setlist y los números 1–9 abren esa posición. En Configuración, Key Learn permite personalizar teclas del teclado integrado o externo.
- En **Explorar**, importa canciones con nombre, artista, BPM (30–300) y tonalidad americana —mayor o menor— y selecciona todas sus pistas.
- Busca por nombre/artista y filtra la biblioteca por artista, BPM y tonalidad.
- Usa el botón de papelera para quitar una canción de la biblioteca. Esto también la quita de los setlists, pero **no borra los archivos de audio originales**.
- El motor admite audio WAV, MP3, FLAC y OGG/Vorbis. Convierte Opus, AAC/M4A o AIFF antes de importarlos.
- También puedes crear en **Explorar** una canción solo con click y agregarla a cualquier setlist.
- Usa reproducir, pausa, detener y la barra de posición desde la mezcla de una canción.
- Las pistas aparecen como canales verticales; ajusta volumen, paneo, solo, mute y salida por pista. Desactiva **DSP canción** en el click y la guía hablada para que no cambien de tono; al importar, las pistas llamadas Click, Guía, Guide, Cues o Count ya quedan protegidas (una «Voz guía» cantada sí sigue el tono). El click del metrónomo nunca cambia de tono.
- Si una pista o el click están asignados a una salida que la interfaz conectada no tiene, suenan por el master y la app lo avisa; la asignación original se conserva para la interfaz de siempre. La interfaz se recuerda por nombre.
- El canal **Click** aparece como otro fader y también permite elegir el master o una salida física mono/estéreo. Su nivel de salida es más fuerte y su volumen, activación y ruta se guardan por canción.
- Usa **MASTER CANCIÓN** para el nivel de las pistas y **MASTER SETLIST** para controlar todo el audio, incluido el click, en todas las canciones de ese setlist.
- **Ajustar pistas al BPM** está apagado por defecto, porque los stems de un multitrack ya vienen al mismo tempo. Actívalo solo si las pistas se grabaron a otro tempo: estima un único BPM para la canción y estira todas las pistas por igual, incluidas las guías protegidas, para que no se desfasen. Diferencias menores al 1 % se consideran error de medición y no se aplican.
- Al cambiar de tono con la música sonando, sigue sonando el tono anterior hasta que el nuevo está listo y el cambio continúa desde donde va la canción.
- «Repetir» en una región hace el bucle dentro del motor, exacto y con un fundido de 5 ms. Pausa, Detener y los saltos también usan fundidos cortos para no generar «pops».
- Si faltan archivos (carpeta movida, otro disco u otra computadora), aparece un aviso con **Ubicar archivos**: elige la carpeta donde están ahora y la app vuelve a enlazar cada pista por su nombre y su carpeta, sin mover ni borrar nada.
- Elige la tonalidad destino desde la tonalidad original de la canción; el pitch se procesa para conservar la duración y sincronía. La primera vez que usas un tono se procesa (unos segundos); esa versión queda guardada en la caché y las siguientes veces carga casi al instante. Las pistas transportadas quedan alineadas a la muestra con el click y las guías protegidas: el cambio de tono no cambia la duración ni el tempo.
- Cada canción guarda su propia configuración de click: activación, BPM, compás y volumen.
- El metrónomo de cada canción, incluida una canción solo con click, sigue hasta que pulses **Detener**.
- En **Configuración** elige un dispositivo ASIO o WASAPI, una frecuencia admitida por ese dispositivo y el tamaño del búfer. Los búferes pequeños reducen latencia, pero pueden requerir una computadora más rápida.
- Cada pista se puede asignar al master estéreo, a una salida mono o a un par estéreo.
- Asigna MIDI Learn a Reproducir, Detener y Siguiente canción.
- **Pad ambiental** (columna derecha del reproductor): un colchón continuo para tocar entre canciones o debajo de la secuencia. Tiene su propio encendido con fundido de entrada y salida, las 12 notas, textura cálida o brillante, volumen, brillo (filtro paso bajo), transición de 1 a 3 segundos entre notas y salida propia (master, mono o par estéreo, como las pistas). Sigue sonando aunque detengas o cambies la canción. Con «Seguir la tonalidad de la canción» cambia solo a la nota de la canción que eliges o inicias. «Encender o apagar el pad» se puede asignar en Key Learn y MIDI Learn.

La biblioteca, las mezclas y la caché de audio/forma de onda/tempo se guardan localmente en los datos de usuario de la aplicación (`audio-cache`). La caché guarda en 16 bits el audio decodificado de cada pista y cada versión de tono o tempo que se reprodujo. Se invalida si cambia el archivo fuente o el sample rate, y la app la mantiene por debajo de 12 GB borrando lo que lleva más tiempo sin usarse (nunca lo de las canciones cargadas en ese momento). Los archivos de audio originales permanecen en su ubicación y nunca se modifican.

## Instalador y GitHub

El instalador NSIS de Windows se genera en `dist/Compas-Setup-<versión>-x64.exe`. El workflow de GitHub Actions compila y prueba el motor en Windows; al publicar una etiqueta `v*` crea un Release y adjunta el instalador. Los audios locales, la biblioteca, la caché del usuario y el SDK ASIO no se incluyen en el repositorio ni en el instalador.

Para continuar el proyecto desde otra PC, clona el repositorio, instala Node.js y Visual Studio Build Tools con C++/CMake y ejecuta `npm ci`, `npm run check` y `npm start`. Las instrucciones de contexto para Copilot están en `.github/copilot-instructions.md`.

## Alcance actual

El motor nativo usa RtAudio para ASIO/WASAPI, miniaudio para decodificar audio y Signalsmith Stretch para cambiar el pitch sin cambiar la duración. Para conservar el ruteo y los faders independientes, el pitch/time-stretch todavía se procesa por pista; el bus DSP compartido no está implementado aún. El pad se sintetiza dentro del motor (`native/src/pad_synth.h`): osciladores con un leve desafinado, filtro paso bajo de 24 dB/octava y una reverb estéreo, sin archivos de audio. Las fuentes y licencias están en `native/vendor`; el proyecto se distribuye bajo GPLv3. Un tono nuevo requiere tiempo de preparación la primera vez (las pistas se procesan en paralelo, en segundo plano, con menos hilos y menor prioridad mientras suena música para no afectar el audio) y el consumo de CPU depende de la cantidad de pistas. El audio se reproduce desde memoria en 16 bits: cada canción cargada ocupa unos 11 MB por minuto por pista, y con una canción sonando y otra lista, el doble.

MIDI Learn usa Web MIDI cuando Windows y el dispositivo lo permiten; debe probarse con el controlador real. Antes de usarla en un servicio, prueba las canciones, la sincronía y los niveles con tu equipo de audio.

## Preparación del motor nativo

Se instalaron Visual Studio Build Tools 2022 con C++ y CMake 4.4.4. El build actual usa los adaptadores ASIO de RtAudio 6.0.1; el SDK oficial ASIO 2.3 descargado se conserva bajo la opción GPLv3 elegida, pero sus archivos no forman parte del build actual. No se debe distribuir bajo la licencia propietaria de Steinberg sin el acuerdo escrito correspondiente. Ver `native/vendor/README.md` para las dependencias, sus licencias y procedencia.
