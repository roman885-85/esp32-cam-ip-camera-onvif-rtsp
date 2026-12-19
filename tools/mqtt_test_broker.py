#!/usr/bin/env python3
"""Мінімальний брокер MQTT 3.1.1 для перевірки камери (лише loopback): приймає CONNECT, відповідає CONNACK,
друкує кожен PUBLISH рядком JSON, відповідає на PINGREQ. Запуск: python3 tools/mqtt_test_broker.py 18883 [код_CONNACK]"""
import json, socket, sys, threading, time

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18883
RC = int(sys.argv[2]) if len(sys.argv) > 2 else 0


def read_exact(c, n):
    b = b''
    while len(b) < n:
        d = c.recv(n - len(b))
        if not d:
            raise EOFError
        b += d
    return b


def read_packet(c):
    h = read_exact(c, 1)[0]
    mult, ln = 1, 0
    while True:
        d = read_exact(c, 1)[0]
        ln += (d & 127) * mult
        mult *= 128
        if not d & 128:
            break
    return h, read_exact(c, ln) if ln else b''


def s2(b, o):
    n = (b[o] << 8) | b[o + 1]
    return b[o + 2:o + 2 + n].decode('utf-8'), o + 2 + n


def handle(c, addr):
    try:
        h, body = read_packet(c)
        assert h >> 4 == 1, 'очікував CONNECT'
        proto, o = s2(body, 0)
        level, flags, ka = body[o], body[o + 1], (body[o + 2] << 8) | body[o + 3]
        o += 4
        cid, o = s2(body, o)
        will = None
        if flags & 4:
            wt, o = s2(body, o)
            wm, o = s2(body, o)
            will = (wt, wm, bool(flags & 32))
        user = pw = None
        if flags & 0x80:
            user, o = s2(body, o)
        if flags & 0x40:
            pw, o = s2(body, o)
        print(json.dumps({'ev': 'connect', 'proto': proto, 'level': level, 'cid': cid, 'keepalive': ka, 'will': will,
                          'user': user, 'pw_given': pw is not None}, ensure_ascii=False), flush=True)
        c.sendall(bytes([0x20, 2, 0, RC]))
        if RC:
            return
        while True:
            h, body = read_packet(c)
            t = h >> 4
            if t == 3:
                topic, o = s2(body, 0)
                print(json.dumps({'ev': 'publish', 'topic': topic, 'retain': bool(h & 1), 'qos': (h >> 1) & 3,
                                  'payload': body[o:].decode('utf-8')}, ensure_ascii=False), flush=True)
            elif t == 12:
                c.sendall(bytes([0xD0, 0]))
            elif t == 14:
                print(json.dumps({'ev': 'disconnect'}), flush=True)
                return
    except (EOFError, ConnectionError, OSError) as e:
        print(json.dumps({'ev': 'closed', 'why': str(e)}), flush=True)
    finally:
        c.close()


s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(('127.0.0.1', PORT))
s.listen(4)
print(json.dumps({'ev': 'listening', 'port': PORT}), flush=True)
while True:
    c, a = s.accept()
    threading.Thread(target=handle, args=(c, a), daemon=True).start()
