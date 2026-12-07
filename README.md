# Cámara OBS

Usa tu celular Android como cámara de máxima calidad en OBS Studio.

- `android/`: app del celular (captura con Camera2 y codifica por hardware en H.265/H.264).
- `obs-plugin/`: plugin de OBS (pendiente): conecta, controla la cámara y muestra el video.
- `tools/test_receiver.py`: receptor de prueba para validar la app sin OBS.
- `docs/PROTOCOL.md`: protocolo entre ambos.

APK: pestaña **Actions → Android APK → Artifacts** (se compila en cada cambio de `android/`).
