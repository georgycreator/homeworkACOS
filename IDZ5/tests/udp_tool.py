#!/usr/bin/env python3
"""udp_tool.py — «ручной» UDP-клиент для тестов IDZ5.

Независимо от C-кода реализует транспортный протокол MDP (см. include/net.h):
заголовок 20 байт (big-endian: магия 0xA5, тип, длина, sid, seq, ack, sack), типы
DATA=1 / ACK=2 / RST=3. Предполагается localhost без потерь, поэтому повторной
отправки здесь нет — только нумерация, подтверждения и ответы на PING.

Сценарии:
  garbage HOST PORT   мусор, двоичные данные, строки без '\\n', слишком длинная строка,
                      команды до HELLO, DATA без сеанса (ожидается RST)
  badshots HOST PORT  «ручное» огневое подразделение A: плохие и дублирующие выстрелы
  restart HOST PORT   наблюдатель «перезапускается» с того же адреса (новый sid)
  ghost HOST PORT     запоздавший дубликат HELLO после BYE не воскрешает сеанс; поддельные
                      ack/seq/sid на живом сеансе его не ломают
  overflow HOST PORT  1030 наблюдателей против лимита 1024: лишним — RST, после BYE места освобождаются
"""
import os
import random
import socket
import struct
import sys
import time

MAGIC, DATA, ACK, RST = 0xA5, 1, 2, 3
HDR = struct.Struct(">BBHIIII")   # magic, type, len, sid, seq, ack, sack  (20 байт)
assert HDR.size == 20


class Peer:
    def __init__(self, host, port, sport=0, sid=None):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(("127.0.0.1", sport))
        self.s.setblocking(False)
        self.srv = (host, port)
        self.sid = sid if sid is not None else random.getrandbits(32)
        self.seq = 0
        self.rcv = 0
        self.lines = []
        self.rst = None
        self.sport = self.s.getsockname()[1]

    def raw(self, data):
        self.s.sendto(data, self.srv)

    def send_payload(self, payload, seq=None):
        if seq is None:
            seq, self.seq = self.seq, self.seq + 1
        self.raw(HDR.pack(MAGIC, DATA, len(payload), self.sid, seq, self.rcv, 0) + payload)

    def send_lines(self, *lines):
        self.send_payload(b"".join(l.encode() + b"\n" for l in lines))

    def _ack(self):
        self.raw(HDR.pack(MAGIC, ACK, 0, self.sid, 0, self.rcv, 0))

    def pump(self, timeout=0.2):
        """Принять датаграммы за timeout секунд; строки — в self.lines. PING → PONG."""
        end = time.time() + timeout
        while True:
            left = end - time.time()
            if left <= 0:
                break
            try:
                self.s.settimeout(left)
                data, _ = self.s.recvfrom(65535)
            except (socket.timeout, BlockingIOError):
                break
            except ConnectionRefusedError:
                continue
            if len(data) < 20 or data[0] != MAGIC:
                continue
            _, typ, ln, _sid, seq, _ack, _sack = HDR.unpack(data[:20])
            body = data[20:20 + ln]
            if typ == RST:
                self.rst = body.decode(errors="replace")
            elif typ == DATA:
                if seq == self.rcv:
                    self.rcv += 1
                    for l in body.decode(errors="replace").split("\n")[:-1]:
                        if l == "PING":
                            self.send_lines("PONG")
                        else:
                            self.lines.append(l)
                self._ack()
        return self.lines

    def wait_for(self, prefix, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            for l in self.lines:
                if l.startswith(prefix):
                    return l
            self.pump(0.1)
        return None

    def close(self):
        self.s.close()


def scenario_garbage(host, port):
    ok = True
    # 1. Команда до HELLO: сервер отвечает ERR и закрывает сеанс.
    p = Peer(host, port)
    p.send_lines("SHOT 1 R 0 0 0")
    print("before-hello:", p.wait_for("ERR", 3) or "НЕТ ОТВЕТА"); p.close()
    # 2. Неизвестная роль.
    p = Peer(host, port)
    p.send_lines("HELLO martian")
    print("bad-role:", p.wait_for("ERR", 3) or "НЕТ ОТВЕТА"); p.close()
    # 3. Двоичный мусор разных размеров, обрезанные заголовки, неверная длина, чужая магия.
    g = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for _ in range(300):
        n = random.choice([0, 1, 5, 19, 20, 21, 100, 1419, 1420, 1421, 3000])
        g.sendto(os.urandom(n), (host, port))
    g.sendto(bytes([MAGIC, DATA, 0xFF, 0xFF]) + os.urandom(16), (host, port))          # неверная длина
    g.sendto(HDR.pack(MAGIC, 9, 0, 1, 0, 0, 0), (host, port))                          # неизвестный тип
    g.sendto(HDR.pack(MAGIC, DATA, 4, 1, 0, 0, 0) + b"HELO", (host, port))             # DATA без '\n'
    g.sendto(HDR.pack(MAGIC, DATA, 0, 1, 0, 0, 0), (host, port))                       # пустая DATA
    g.sendto(b"A" * 10000, (host, port))                                               # строка без '\n', огромная
    g.close()
    # 4. Слишком длинная строка внутри корректной датаграммы.
    p = Peer(host, port)
    p.send_payload(b"A" * 1300 + b"\n")
    p.pump(0.5); p.close()
    # 5. HELLO observer, затем ошибочные команды: сервер терпит их, отвечая ERR.
    p = Peer(host, port)
    p.send_lines("HELLO observer", "SHOT", "ACK x", "BOGUS 1 2 3")
    got = p.wait_for("WELCOME", 3)
    p.pump(0.5)
    print("observer-garbage:", "WELCOME получен" if got else "НЕТ WELCOME", "| ERR:", sum(1 for l in p.lines if l.startswith("ERR")))
    ok &= bool(got)
    p.send_lines("BYE"); p.pump(0.3); p.close()
    # 6. DATA с seq != 0 от неизвестного адреса: сервер отвечает RST; одинокий ACK игнорируется.
    p = Peer(host, port)
    p._ack()
    p.send_payload(b"PONG\n", seq=7)
    p.pump(1.0)
    print("unknown-session RST:", p.rst or "НЕТ RST"); ok &= p.rst is not None
    p.close()
    # 7. Молчащий клиент: только первый DATA с пустым HELLO-подобным текстом и тишина.
    p = Peer(host, port)
    p.send_lines("HELLO observer")
    p.pump(0.3); p.close()
    print("GARBAGE_DONE" if ok else "GARBAGE_FAIL")
    return 0 if ok else 1


def scenario_badshots(host, port):
    p = Peer(host, port)
    p.send_lines("HELLO gun-A")
    bad = ["SHOT 0 H 1 1 0 1 1", "SHOT 0 X 0 0 0 1 1", "SHOT 0 R 99 99 0 1 1", "SHOT 0 R 0 0 500 1 1",
           "SHOT 0 R 1 1 0 1 1", "SHOT 0 R 1 1 0 1 1", "SHOT 7 R 1 1 0 1 1", "SHOT abc"]
    seen = 0
    end = time.time() + 60
    while time.time() < end:
        p.pump(0.2)
        while seen < len(p.lines):
            l = p.lines[seen]; seen += 1
            if l.startswith("GUNTICK 0 "):
                p.send_lines(*bad)                     # все плохие запросы одной датаграммой
            elif l.startswith("GUNTICK "):
                p.send_lines("PASS " + l.split()[1])
            elif l.startswith("END"):
                p.send_lines("BYE"); p.pump(0.3)
                return 0
        if p.rst:
            return 1
    return 1


def scenario_restart(host, port):
    a = Peer(host, port)
    a.send_lines("HELLO observer")
    if not a.wait_for("WELCOME ", 3):
        print("RESTART_FAIL: нет WELCOME у первого"); return 1
    sport = a.sport
    a.close()                                          # «процесс умер», адрес освободился
    b = Peer(host, port, sport=sport)                  # новый процесс на том же адресе, другой sid
    b.send_lines("HELLO observer")
    if not b.wait_for("WELCOME ", 3):
        print("RESTART_FAIL: нет WELCOME у перезапущенного"); return 1
    print("RESTART_OK")
    b.send_lines("BYE"); b.pump(0.3)
    return 0


def scenario_ghost(host, port):
    ok = True
    a = Peer(host, port)
    hello = HDR.pack(MAGIC, DATA, len(b"HELLO observer\n"), a.sid, 0, 0, 0) + b"HELLO observer\n"
    a.raw(hello); a.seq = 1
    ok &= bool(a.wait_for("WELCOME ", 3))
    a.send_lines("BYE"); a.pump(0.5)
    time.sleep(0.3)
    a.raw(hello)                       # «задержавшийся в сети» дубликат первой датаграммы закрытого сеанса
    time.sleep(0.5)
    b = Peer(host, port)
    b.send_lines("HELLO observer")
    ok &= bool(b.wait_for("WELCOME ", 3))
    b.raw(HDR.pack(MAGIC, ACK, 0, b.sid, 0, 0xFFFFFFF0, 0xFFFFFFFF))           # ack «из будущего»
    b.raw(HDR.pack(MAGIC, DATA, 5, b.sid, 0xFFFFFF00, 0, 0) + b"PONG\n")        # seq далеко впереди окна
    b.raw(HDR.pack(MAGIC, DATA, 4, b.sid ^ 1, 1, 0, 0) + b"BYE\n")              # чужой sid
    b.raw(HDR.pack(MAGIC, DATA, 4, b.sid, b.seq, b.rcv, 0) + b"PONG")          # без \n
    b.pump(1.5)
    b.send_lines("PONG"); b.pump(0.3)
    ok &= b.rst is None
    b.send_lines("BYE"); b.pump(0.3)
    print("GHOST_OK" if ok else "GHOST_FAIL")
    return 0 if ok else 1


def scenario_overflow(host, port):
    peers = []
    for _ in range(1030):
        p = Peer(host, port); p.send_lines("HELLO observer"); peers.append(p)
    time.sleep(1.0)
    welcome = rst = 0
    for p in peers:
        p.pump(0.005)
        if any(l.startswith("WELCOME") for l in p.lines): welcome += 1
        elif p.rst: rst += 1
    for p in peers[:5]:
        p.send_lines("BYE"); p.pump(0.05)
    time.sleep(0.5)
    q = Peer(host, port); q.send_lines("HELLO observer")
    again = bool(q.wait_for("WELCOME ", 3))
    print(f"welcome={welcome} rst={rst} after_free={again}")
    print("OVERFLOW_OK" if (welcome == 1024 and rst == 6 and again) else "OVERFLOW_FAIL")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 4 or sys.argv[1] not in ("garbage", "badshots", "restart", "ghost", "overflow"):
        print(__doc__); sys.exit(2)
    fn = {"garbage": scenario_garbage, "badshots": scenario_badshots, "restart": scenario_restart,
          "ghost": scenario_ghost, "overflow": scenario_overflow}[sys.argv[1]]
    sys.exit(fn(sys.argv[2], int(sys.argv[3])))
