# Compás 0.9.0 — versión para Mac

- Versión para Mac con procesador Intel (macOS 13 Ventura o posterior), con Core Audio. Mismo código que la de Windows.
- Los setlists `.compas` y la biblioteca pasan de Windows a Mac y al revés: las carpetas y los acentos se reconocen en los dos sistemas.
- Una interfaz desconectada también se detecta cuando el sistema cierra el audio por su cuenta.

## Compás 0.8.0 — asistente de salidas

- **Configurar salidas** (en Configuración, y solo la primera vez que se abre): elige una interfaz ASIO o WASAPI conectada, prueba cada salida con tres pitidos y asigna música, click y guía a cualquiera de las salidas que tenga la interfaz.
- **Perfiles** (por ejemplo, Iglesia y Casa): al conectar otra interfaz se activa su perfil y cambian las salidas de todas las canciones. Una salida elegida a mano en una pista se respeta al cambiar de perfil.
- Con un perfil en uso, si su interfaz no está conectada la app lo avisa y no suena por los parlantes de la PC.
- Las canciones nuevas o importadas usan las salidas del perfil activo.

## Compás 0.7.1 — estabilidad para uso en vivo

Parte de la 0.7.0 (versión corregida). No cambia el formato de la biblioteca.

| Problema | Qué pasa ahora |
|---|---|
| Con atajos de pads de la 0.6.1 la app no abría | Se conservan; lo que no se reconoce se ignora |
| Biblioteca o ajustes dañados impedían abrir | Se recupera la última copia buena (`.bak`) y se guarda el archivo dañado aparte |
| Guardados simultáneos podían pisarse | Se escriben de a uno; un cambio hecho mientras guarda no se pierde |
| Los pedales MIDI exigían entrar a Configuración cada vez | Se activan solos al abrir y se reconocen por nombre si cambian de puerto USB |
| Si la interfaz se desconectaba, nadie avisaba | Se detecta a los 3 s, avisa, y Reproducir sigue desde donde quedó |
| Cerrar la ventana cortaba la música | Pide confirmación mientras suena |
| La PC podía suspenderse | No se suspende ni apaga la pantalla mientras suena |
| Abrir la app dos veces | Se muestra la ventana que ya estaba abierta |
| "Ajustar pistas al BPM" podía calcular mal la velocidad | El click decide; si no hay, la batería; el resto solo como último recurso |
| La 0.7.0 no tenía un control por nota para el pad | Vuelven las 12 notas por teclado o MIDI, y "Apagar el pad" |

Falta probar con Windows, una interfaz ASIO real y un pedal MIDI real.
