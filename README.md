# Cámara OBS

Usa tu celular Android como cámara de máxima calidad en OBS Studio.

- `android/`: app del celular (captura con Camera2 y codifica por hardware en H.265/H.264).
- `obs-plugin/`: plugin de OBS (fuente "Cámara del celular"): conecta, controla la cámara y muestra el video.
- `tools/test_receiver.py`: receptor de prueba para validar la app sin OBS.
- `docs/PROTOCOL.md`: protocolo entre ambos.

APK: pestaña **Actions → Android APK → Artifacts** (se compila en cada cambio de `android/`).

Plugin: pestaña **Actions → OBS plugin → Artifacts** (zip). Descomprime dentro de `C:\Program Files\obs-studio` (queda `obs-plugins\64bit\camara-obs.dll`).

Uso: instala el APK, abre la app y pulsa "Iniciar servidor". En OBS: Fuentes → **+** → "Cámara del celular". Pon la IP del celular (WiFi, o Anclaje USB: normalmente `192.168.42.129`). Resolución, fps, zoom, enfoque, linterna y No molestar se controlan desde las propiedades de la fuente.
