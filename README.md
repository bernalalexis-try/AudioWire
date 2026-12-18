<div align="center">

<img src="docs/icono.png" width="112" alt="AudioWire">

# AudioWire

English · **[Español](README.es.md)**

Stream the audio from your Windows or Linux PC to your Android phone over Wi-Fi.

[![Download for Windows](https://img.shields.io/badge/Windows-Download_.exe-F0651E?style=for-the-badge&logo=windows&logoColor=white)](https://github.com/bernalalexis-try/AudioWire/releases/latest/download/AudioWire.exe)
[![Download for Linux](https://img.shields.io/badge/Linux-Download-F0651E?style=for-the-badge&logo=linux&logoColor=white)](https://github.com/bernalalexis-try/AudioWire/releases/latest/download/audiowire)
[![Download for Android](https://img.shields.io/badge/Android-Download_.apk-F0651E?style=for-the-badge&logo=android&logoColor=white)](https://github.com/bernalalexis-try/AudioWire/releases/latest/download/AudioWire.apk)

<img src="docs/captura.png" width="396" alt="AudioWire on Windows streaming to a phone">

</div>

## Usage

1. Open AudioWire on your PC.
   - **Windows:** when the firewall prompt appears, allow **private networks**.
   - **Linux:** make it executable with `chmod +x audiowire` and open it.
2. Install the APK on your phone (allow "unknown sources").
3. Open the app on your phone: it finds the PC on the network and connects by itself. If it does not find it, enter the IP address shown on the PC and tap **Conectar** (Connect).

If the connection drops, the phone reconnects on its own.

## Pairing a phone

The first time a phone connects, the PC asks whether to let it listen. If you choose **Sí** (Yes), the PC shows a 6-digit code: type it in the phone app and tap **Emparejar** (Pair). From then on the phone connects by itself and proves who it is with a key that only the two of them know. Copying its ID from the network is no longer enough.

- Pair on a network you trust (for example, your home Wi-Fi).
- After 5 wrong codes, reconnect to get a new one.
- Older versions of the app cannot pair: the PC asks on every connection.
- Audio is not encrypted: on a shared network, someone else could still listen to it.

> The app interface is currently in Spanish.

## Connected devices

On the PC, click the status line (`● Conectado · 2 móviles ▾`) or open **Dispositivos** (Devices) in the tray icon menu. Each phone is listed with its name and IP address, with these options:

- **Desactivar audio** (Turn audio off): it stays connected but stops receiving sound, until you pick **Activar audio** (Turn audio on).
- **Renombrar…** (Rename): The PC remembers it even if the phone's IP address changes. Leave it empty to go back to the original name.
- **Bloquear** (Block): the PC ignores it and stops showing up on the network for that phone. Unblock it from **Bloqueados** (Blocked).

The phone sends the name set in its Settings. With an older version of the app, only its IP address is shown.

## Latency and compression

On the phone:

- **Búfer** (Buffer): set the exact size in milliseconds (20 to 200). Below it you see the real buffer Android gave and how much audio is queued. Fewer ms = less delay, but more dropouts if the Wi-Fi stutters.
- **Latencia** (Latency): *Libre* (Free) lets the queue grow and shrink on its own; *Ajustada* (Tight) keeps it at half the buffer; *Muy ajustada* (Very tight) keeps it around 20 ms. With several phones connected, use the same mode on all of them so they play in sync.

On the PC, the tray icon menu has **Compresión** (Compression), for phones that receive Opus:

- **kbps:** more kbps = better quality and more Wi-Fi use. *Automático* (Automatic) uses 128 (stereo) or 64 (mono).
- **Modo rápido** (Fast mode): uses less CPU, with slightly lower quality.
- **Conexión inestable** (Unstable connection): adds backup data to rebuild the audio when packets are lost.

## Requirements

- A Windows PC, or a Linux PC with GTK 3 and PulseAudio or PipeWire (Ubuntu 22.04, Debian 12, Fedora 35 or newer).
- An Android 7.0 or newer phone.
- Both devices on the same Wi-Fi network.
- UDP port 5005 allowed through the PC's firewall.

## Project structure

- `pc/` → Windows app in native C (Win32 + WASAPI), a single `.exe` with no dependencies.
- `linux/` → Linux app in C (GTK 3 + PulseAudio/PipeWire).
- `android/` → phone app, which plays the audio.
