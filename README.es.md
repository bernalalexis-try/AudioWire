<div align="center">

<img src="docs/icono.png" width="112" alt="AudioWire">

# AudioWire

**[English](README.md)** · Español

Envía el audio de tu PC con Windows o Linux a tu móvil Android por Wi-Fi.

[![Descargar para Windows](https://img.shields.io/badge/Windows-Descargar_.exe-F0651E?style=for-the-badge&logo=windows&logoColor=white)](https://github.com/bernalalexis-try/AudioWire/releases/latest/download/AudioWire.exe)
[![Descargar para Linux](https://img.shields.io/badge/Linux-Descargar-F0651E?style=for-the-badge&logo=linux&logoColor=white)](https://github.com/bernalalexis-try/AudioWire/releases/latest/download/audiowire)
[![Descargar para Android](https://img.shields.io/badge/Android-Descargar_.apk-F0651E?style=for-the-badge&logo=android&logoColor=white)](https://github.com/bernalalexis-try/AudioWire/releases/latest/download/AudioWire.apk)

<img src="docs/captura.png" width="396" alt="AudioWire en Windows transmitiendo a un móvil">

</div>

## Uso

1. Abre AudioWire en el PC.
   - **Windows:** cuando pregunte por el firewall, permite **redes privadas**.
   - **Linux:** dale permiso de ejecución con `chmod +x audiowire` y ábrelo.
2. Instala el APK en el móvil (acepta "orígenes desconocidos").
3. Abre la app en el móvil: encuentra el PC en la red y se conecta sola. Si no lo encuentra, escribe la IP que muestra el PC y pulsa **Conectar**.

Si se corta, el móvil se reconecta solo.

## Emparejar un móvil

La primera vez que un móvil se conecta, el PC pregunta si lo dejas escuchar. Si eliges **Sí**, el PC muestra un código de 6 números: escríbelo en la app del móvil y pulsa **Emparejar**. Desde ahí, el móvil se conecta solo y demuestra que es él con una llave que solo conocen los dos. Copiar su identificación desde la red ya no alcanza.

- Empareja en una red de confianza (por ejemplo, la de tu casa).
- Si el código se escribe mal 5 veces, hay que volver a conectar para recibir uno nuevo.
- Con una versión anterior de la app no se puede emparejar: el PC pregunta en cada conexión.
- El audio viaja sin cifrar: en una red compartida, otra persona podría escucharlo.

## Dispositivos conectados

En el PC, haz clic en la línea de estado (`● Conectado · 2 móviles ▾`) o abre **Dispositivos** en el menú del ícono de la bandeja. Cada móvil aparece con su nombre y su IP, y tiene estas opciones:

- **Desactivar audio:** sigue conectado pero deja de recibir sonido, hasta que elijas **Activar audio**.
- **Renombrar…:** El PC lo recuerda aunque el móvil cambie de IP. Déjalo vacío para volver al nombre original.
- **Bloquear:** el PC lo ignora y deja de aparecer en la red para ese móvil. Se desbloquea desde **Bloqueados**.

El móvil envía el nombre que tiene en Ajustes. Con una versión anterior de la app solo se ve su IP.

## Latencia y compresión

En el móvil:

- **Búfer:** elige el tamaño exacto en milisegundos (de 20 a 200). Debajo se ve el búfer real que dio Android y cuánto audio hay en cola. Menos ms = menos retraso, pero más cortes si el Wi-Fi tironea.
- **Latencia:** *Libre* deja que la cola suba y baje sola; *Ajustada* la mantiene en la mitad del búfer; *Muy ajustada* la mantiene en unos 20 ms. Si conectas varios móviles, ponlos en el mismo modo para que suenen parejos.

En el PC, el menú del ícono tiene **Compresión** (para los móviles que reciben Opus):

- **kbps:** más kbps = mejor calidad y más uso del Wi-Fi. *Automático* usa 128 (estéreo) o 64 (mono).
- **Modo rápido:** usa menos CPU, con algo menos de calidad.
- **Conexión inestable:** agrega datos de respaldo para reconstruir el audio cuando se pierden paquetes.

## Requisitos

- PC con Windows, o con Linux con GTK 3 y PulseAudio o PipeWire (Ubuntu 22.04, Debian 12, Fedora 35 o más nuevos).
- Móvil con Android 7.0 o superior.
- Los dos conectados a la misma red Wi-Fi.
- El puerto UDP 5005 permitido en el firewall del PC.

## Estructura

- `pc/` → app de Windows en C nativo (Win32 + WASAPI), un solo `.exe` sin dependencias.
- `linux/` → app de Linux en C (GTK 3 + PulseAudio/PipeWire).
- `android/` → app del móvil, que reproduce el audio.
