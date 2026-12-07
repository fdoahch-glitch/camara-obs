# Protocolo Cámara OBS (v0.1)

Alcance del proyecto: **app Android** + **plugin de OBS**. OBS controla todo; la app solo obedece.

Conexión TCP al celular, puerto **5555** (WiFi, o USB con *Anclaje USB*, que no requiere depuración).

## Paquete

`[tipo u8][flags u8][largo u32 big-endian][payload]`

| tipo | sentido | contenido |
|------|---------|-----------|
| 1 video | celular → OBS | 8 bytes de pts (µs, big-endian) + datos Annex-B H.265/H.264. flags: bit0 = config (VPS/SPS/PPS), bit1 = cuadro clave |
| 2 control | OBS → celular | JSON UTF-8 |
| 3 info | celular → OBS | JSON UTF-8 con campo `event` |

## Comandos (tipo 2)

- `{"cmd":"info"}` → responde `event: info` con modelo, cámaras, tamaños/fps máximos por tamaño de video y `dndGranted`.
- `{"cmd":"start","codec":"hevc|h264","width":3840,"height":2160,"fps":30,"bitrate":40000000,"camera":"0"}` → `event: started` (con el códec realmente usado) o `event: error`.
- `{"cmd":"stop"}`
- `{"cmd":"set","zoom":1.0,"torch":false,"exposureComp":0,"autoFocus":true,"focusDistance":0.0}` (cualquier subconjunto).
- `{"cmd":"dnd","on":true}` → activa/restaura No molestar (solo alarmas). Requiere conceder una vez el acceso a No molestar en el celular. `event: dnd`.

Al desconectarse OBS, la app detiene la cámara y restaura No molestar.
