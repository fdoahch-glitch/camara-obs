#!/usr/bin/env python3
"""Receptor de prueba: se conecta a la app, pide video y lo guarda en un archivo.

Uso:  python test_receiver.py IP_DEL_CELULAR --seg 10 --codec hevc --ancho 3840 --alto 2160 --fps 30
Luego reproducir:  ffplay salida.h265   (o VLC)
"""
import argparse
import json
import socket
import struct
import time

T_VIDEO, T_CONTROL, T_INFO = 1, 2, 3


def send(s, obj):
    b = json.dumps(obj).encode()
    s.sendall(struct.pack(">BBI", T_CONTROL, 0, len(b)) + b)


def recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("cerrado")
        buf += chunk
    return buf


def main():
    p = argparse.ArgumentParser()
    p.add_argument("ip")
    p.add_argument("--puerto", type=int, default=5555)
    p.add_argument("--codec", default="hevc", choices=["hevc", "h264"])
    p.add_argument("--ancho", type=int, default=1920)
    p.add_argument("--alto", type=int, default=1080)
    p.add_argument("--fps", type=int, default=30)
    p.add_argument("--mbps", type=int, default=30)
    p.add_argument("--seg", type=int, default=10)
    p.add_argument("--dnd", action="store_true", help="activar No molestar")
    a = p.parse_args()

    s = socket.create_connection((a.ip, a.puerto), timeout=10)
    s.settimeout(15)
    if a.dnd:
        send(s, {"cmd": "dnd", "on": True})
    send(s, {"cmd": "start", "codec": a.codec, "width": a.ancho, "height": a.alto,
             "fps": a.fps, "bitrate": a.mbps * 1_000_000})

    salida = f"salida.{'h265' if a.codec == 'hevc' else 'h264'}"
    t0, frames, total = None, 0, 0
    with open(salida, "wb") as f:
        while True:
            t, flags, ln = struct.unpack(">BBI", recv_exact(s, 6))
            payload = recv_exact(s, ln)
            if t == T_INFO:
                msg = json.loads(payload)
                if msg.get("event") == "info":
                    print("Modelo:", msg.get("model"), "| DND permitido:", msg.get("dndGranted"))
                    for c in msg["cameras"]:
                        top = max(c["sizes"], key=lambda z: z["w"] * z["h"], default=None)
                        print(f"  cámara {c['id']} ({c['facing']}): máx {top}")
                else:
                    print("Evento:", msg)
                    if msg.get("event") == "error":
                        return
            elif t == T_VIDEO:
                if t0 is None:
                    t0 = time.time()
                f.write(payload[8:])
                total += ln
                if not flags & 1:
                    frames += 1
                if time.time() - t0 >= a.seg:
                    break
    send(s, {"cmd": "stop"})
    dur = time.time() - t0
    print(f"Guardado {salida}: {frames} cuadros en {dur:.1f}s = {frames/dur:.1f} fps, {total*8/dur/1e6:.1f} Mbps")


if __name__ == "__main__":
    main()
