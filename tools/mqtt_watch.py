#!/usr/bin/env python3
"""Watch the Home Hub's MQTT topics (Python standard library only).

Prints each <prefix>/state message with its "ts" as local time and its age,
plus <prefix>/status and a summary of <prefix>/history. Retained messages
come first.

usage: python3 tools/mqtt_watch.py [-n COUNT] [--broker HOST] [--prefix PREFIX]
"""
import argparse
import datetime
import json
import os
import socket
import struct
import time


def enc_str(s):
    b = s.encode()
    return struct.pack("!H", len(b)) + b


def packet(ptype, body):
    out, n = bytearray([ptype]), len(body)
    while True:
        byte, n = n % 128, n // 128
        out.append(byte | (0x80 if n else 0))
        if not n:
            return bytes(out) + body


def read_packet(sock):
    hdr = sock.recv(1)
    if not hdr:
        raise ConnectionError("broker closed the connection")
    mult, length = 1, 0
    while True:
        b = sock.recv(1)[0]
        length += (b & 0x7F) * mult
        mult *= 128
        if not b & 0x80:
            break
    body = b""
    while len(body) < length:
        chunk = sock.recv(length - len(body))
        if not chunk:
            raise ConnectionError("broker closed the connection")
        body += chunk
    return hdr[0], body


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-n", "--count", type=int, default=3, help="state messages to print (0 = forever)")
    ap.add_argument("--broker", default="broker.hivemq.com")
    ap.add_argument("--port", type=int, default=1883)
    ap.add_argument("--prefix", default="bbzorba/home-hub/v1")
    a = ap.parse_args()

    sock = socket.create_connection((a.broker, a.port), timeout=60)
    cid = "hub-watch-" + os.urandom(4).hex()
    sock.sendall(packet(0x10, enc_str("MQTT") + bytes([4, 0x02]) + struct.pack("!H", 60) + enc_str(cid)))
    ptype, body = read_packet(sock)
    if ptype != 0x20 or body[1] != 0:
        raise SystemExit(f"broker refused the connection: {body!r}")
    topics = [a.prefix + "/state", a.prefix + "/status", a.prefix + "/history"]
    sub = struct.pack("!H", 1) + b"".join(enc_str(t) + b"\x00" for t in topics)
    sock.sendall(packet(0x82, sub))
    print(f"subscribed to {', '.join(topics)} on {a.broker}:{a.port}")

    seen, last_ping = 0, time.time()
    while a.count == 0 or seen < a.count:
        if time.time() - last_ping > 30:
            sock.sendall(b"\xc0\x00")
            last_ping = time.time()
        ptype, body = read_packet(sock)
        if ptype >> 4 != 3:
            continue
        tlen = struct.unpack("!H", body[:2])[0]
        topic = body[2:2 + tlen].decode()
        off = 2 + tlen + (2 if (ptype >> 1) & 3 else 0)
        payload = body[off:].decode(errors="replace")
        retained = " (retained)" if ptype & 1 else ""
        if topic.endswith("/status"):
            print(f"status{retained}: {payload}")
            continue
        if topic.endswith("/history"):
            try:
                h = json.loads(payload)
            except ValueError:
                print(f"history{retained}: not JSON ({len(payload)} bytes)")
                continue
            temps = h.get("temp_c", [])
            vals = [i for i, v in enumerate(temps) if v is not None]
            end = datetime.datetime.fromtimestamp(h.get("end", 0))
            span = ""
            if vals:
                first = h["end"] - (len(temps) - 1 - vals[0]) * h["step"]
                span = f", values from {datetime.datetime.fromtimestamp(first):%H:%M} to {end:%H:%M}"
            print(f"history{retained}: {len(payload)} bytes, {len(temps)} buckets of {h.get('step')} s, "
                  f"{len(vals)} with a temperature, "
                  f"{sum(v is not None for v in h.get('co2_ppm', []))} with CO2{span}")
            continue
        seen += 1
        try:
            st = json.loads(payload)
        except ValueError:
            print(f"state{retained}: not JSON: {payload[:200]}")
            continue
        env, hub = st.get("env", {}), st.get("hub", {})
        if "ts" in st:
            t = datetime.datetime.fromtimestamp(st["ts"])
            age = time.time() - st["ts"]
            when = f"ts={st['ts']} ({t:%Y-%m-%d %H:%M:%S} local, {age:.0f} s ago)"
        else:
            when = "ts MISSING (clock not synced yet, or old firmware)"
        print(f"state{retained}: {when} | uptime {hub.get('uptime_s')} s, last reset {hub.get('reset', '?')} | "
              f"{env.get('temp_c')} °C, {env.get('humidity')} %, {env.get('pressure_hpa')} hPa"
              f"{'' if env.get('ok') else ' (no BME688)'} | CO2 "
              f"{str(env.get('co2_ppm')) + ' ppm' if env.get('co2_ok') else 'n/a'}")
    sock.sendall(b"\xe0\x00")


if __name__ == "__main__":
    main()
