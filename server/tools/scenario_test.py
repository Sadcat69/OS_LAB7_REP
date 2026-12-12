#!/usr/bin/env python3
"""Автоматична перевірка сервера ChatRooms (контрольний сценарій варіанта 6 + T1, T3, T4, T5).

Запуск (сервер уже працює):   python scenario_test.py --port 50707
Python потрібен лише для цього допоміжного тесту, на вимоги лабораторної він не впливає.
T6 (відмова helper) виконується вручну: завершити helper у Диспетчері завдань і надіслати PROBE.
"""
import argparse
import queue
import socket
import sys
import threading
import time


class Client:
    """Мінімальний клієнт: окремий потік читання відокремлює RES від EVT."""

    def __init__(self, port, cid, hello=True):
        self.cid = cid
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.rid = 0
        self.res = queue.Queue()
        self.evt = queue.Queue()
        self.closed = threading.Event()
        self.t = threading.Thread(target=self._reader, daemon=True)
        self.t.start()
        if hello:
            r = self.req("HELLO")
            assert r == ["RES", str(self.rid), "OK"], r

    def _reader(self):
        buf = b""
        try:
            while True:
                d = self.sock.recv(4096)
                if not d:
                    break
                buf += d
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    f = line.decode().split(";")
                    (self.evt if f[0] == "EVT" else self.res).put(f)
        except OSError:
            pass
        self.closed.set()

    def raw(self, text):
        self.sock.sendall(text.encode())

    def req(self, op, *args, timeout=5):
        self.rid += 1
        self.raw(";".join(["REQ", str(self.rid), self.cid, op, *args]) + "\n")
        r = self.res.get(timeout=timeout)
        assert r[1] == str(self.rid), ("RES для іншого запиту", r)
        return r

    def event(self, timeout=3):
        return self.evt.get(timeout=timeout)

    def no_event(self, wait=0.4):
        try:
            e = self.evt.get(timeout=wait)
        except queue.Empty:
            return True
        raise AssertionError(f"{self.cid}: неочікувана подія {e}")

    def abort(self):  # обрив без QUIT (shutdown, бо close() не розриває з'єднання, поки інший потік у recv)
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


OK = 0
FAILS = []


def check(name, cond, extra=""):
    global OK
    if cond:
        OK += 1
        print(f"  [OK]   {name}")
    else:
        FAILS.append(name)
        print(f"  [FAIL] {name} {extra}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=50707)
    port = ap.parse_args().port
    sfx = str(int(time.time()) % 100000)  # унікальні ID повідомлень між запусками

    print("T1. Три клієнти, PROBE через сервер і helper")
    A, B, C = Client(port, "A"), Client(port, "B"), Client(port, "C")
    for cl in (A, B, C):
        r = cl.req("PROBE", f"tok_{cl.cid}")
        check(f"PROBE від {cl.cid}", r[2] == "OK" and r[3] == f"tok_{cl.cid}", r)
    check("повторний HELLO з тим самим ID -> DUPLICATE", Client(port, "A", hello=False).req("HELLO") == ["RES", "1", "ERR", "DUPLICATE"])

    print("T2. Контрольний сценарій варіанта 6")
    m1, m2, m3, m4 = (f"M{i}x{sfx}" for i in (1, 2, 3, 4))
    check("A JOIN study", A.req("JOIN", "study")[2] == "OK")
    check("B JOIN study", B.req("JOIN", "study")[2] == "OK")
    check("A отримав EVT;JOIN;study;B", A.event() == ["EVT", "JOIN", "study", "B"])
    check("C JOIN dev", C.req("JOIN", "dev")[2] == "OK")
    check("A SEND M1 -> OK", A.req("SEND", m1, "study", "Hello")[2] == "OK")
    check("B отримав M1", B.event() == ["EVT", "MESSAGE", "study", m1, "A", "Hello"])
    check("B SEND M2 -> OK", B.req("SEND", m2, "study", "Reply there")[2] == "OK")
    check("A отримав M2 (текст із пробілом)", A.event() == ["EVT", "MESSAGE", "study", m2, "B", "Reply there"])
    check("C SEND M3 dev", C.req("SEND", m3, "dev", "Code")[2] == "OK")
    A.no_event()
    B.no_event()
    check("A і B не отримали M3", True)
    check("A JOIN dev", A.req("JOIN", "dev")[2] == "OK")
    check("C отримав EVT;JOIN;dev;A", C.event() == ["EVT", "JOIN", "dev", "A"])
    r = A.req("HISTORY", "dev")
    check("A HISTORY dev -> M3", r[2] == "OK" and r[3].startswith(f"{m3}:C:Code") and len(r) == 4, r)
    check("B HISTORY dev -> ERR CONFLICT", B.req("HISTORY", "dev") == ["RES", str(B.rid), "ERR", "CONFLICT"])
    B.abort()
    check("A отримав EVT;LEAVE;study;B після обриву B", A.event() == ["EVT", "LEAVE", "study", "B"])
    B2 = Client(port, "B")  # повторне підключення B
    check("B знову підключився (ID вільний)", True)
    check("B SEND M4 -> ERR CONFLICT (членство не відновлено)", B2.req("SEND", m4, "study", "Bye")[2:] == ["ERR", "CONFLICT"])
    r = A.req("HISTORY", "study")
    check("A HISTORY study -> M1,M2", r[2] == "OK" and [e.split(":")[0] for e in r[3:]] == [m1, m2], r)

    print("T3. Конкурентність: 3 клієнти надсилають одночасно")
    for cl in (A, B2, C):
        cl.req("JOIN", "study") if cl.cid != "A" else None
    time.sleep(0.2)
    while True:  # вичерпати події JOIN
        try:
            A.evt.get_nowait()
        except queue.Empty:
            break
    out = {}

    def spam(cl, tag):
        out[cl.cid] = [cl.req("SEND", f"{tag}{i}x{sfx}", "study", f"{tag} msg {i}")[2] for i in range(20)]

    ths = [threading.Thread(target=spam, args=(cl, t)) for cl, t in ((A, "a"), (B2, "b"), (C, "c"))]
    for t in ths: t.start()
    for t in ths: t.join()
    check("усі 60 SEND успішні", all(v == ["OK"] * 20 for v in out.values()), out)
    got = []
    t0 = time.time()
    while time.time() - t0 < 2 and len(got) < 40:
        try:
            got.append(A.evt.get(timeout=0.3))
        except queue.Empty:
            pass
    check("A отримав 40 подій від B і C без втрат/перемішування", len(got) == 40 and all(len(e) == 6 and e[1] == "MESSAGE" for e in got), len(got))
    # у межах одного відправника порядок збережено
    for sender, tag in (("B", "b"), ("C", "c")):
        seq = [int(e[3][1:].split("x")[0]) for e in got if e[4] == sender]
        check(f"порядок повідомлень {sender} збережено", seq == sorted(seq))

    print("T4. Валідація")
    check("невідома команда", A.req("FOO")[2:] == ["ERR", "UNKNOWN_OP"])
    check("JOIN неіснуюча кімната", A.req("JOIN", "nope")[2:] == ["ERR", "NOT_FOUND"])
    check("повторний JOIN", A.req("JOIN", "study")[2:] == ["ERR", "CONFLICT"])
    check("повторний ID повідомлення", A.req("SEND", m1, "study", "x")[2:] == ["ERR", "DUPLICATE"])
    check("текст > 80 символів", A.req("SEND", f"L{sfx}", "study", "я" * 81)[2:] == ["ERR", "BAD_REQUEST"])
    check("текст 80 символів (кирилиця) приймається", A.req("SEND", f"L2{sfx}", "study", "я" * 80)[2] == "OK")
    check("LEAVE без членства", C.req("LEAVE", "nope")[2:] == ["ERR", "NOT_FOUND"])
    check("кількість аргументів", A.req("SEND", "only", "two")[2:] == ["ERR", "BAD_REQUEST"])
    check("чужий client_id у REQ", (lambda: (A.raw(f"REQ;{A.rid + 1};ZZ;PROBE;t\n"), A.res.get(timeout=3))[1])()[2:] == ["ERR", "BAD_REQUEST"])
    A.rid += 1
    A.raw("garbage line\n")
    check("сміття замість REQ -> BAD_REQUEST", A.res.get(timeout=3)[2:] == ["ERR", "BAD_REQUEST"])
    check("сесія A після помилок працює", A.req("PROBE", "after_errors")[2] == "OK")
    pre = Client(port, "P", hello=False)
    pre.rid = 0
    check("команда до HELLO -> BAD_STATE", pre.req("PROBE", "t")[2:] == ["ERR", "BAD_STATE"])
    pre.abort()

    print("Фрагментація та великі кадри")
    F = Client(port, "F")
    F.rid += 1
    rid = F.rid
    for part in (f"REQ;{rid};F;PR", "OBE;frag", "ment\n"):
        F.raw(part)
        time.sleep(0.15)
    r = F.res.get(timeout=3)
    check("запит, розбитий на 3 частини TCP", r == ["RES", str(rid), "OK", "fragment"], r)
    F.rid += 2
    F.raw(f"REQ;{F.rid - 1};F;PROBE;one\nREQ;{F.rid};F;PROBE;two\n")
    r1, r2 = F.res.get(timeout=3), F.res.get(timeout=3)
    check("два запити в одному TCP-сегменті", r1[3] == "one" and r2[3] == "two", (r1, r2))
    F.raw("REQ;99;F;PROBE;" + "x" * 600 + "\n")
    check("надто довгий запит -> BAD_REQUEST і закриття", F.res.get(timeout=3)[2:] == ["ERR", "BAD_REQUEST"] and F.closed.wait(3))

    print("T5. Обрив клієнта без QUIT")
    C.abort()
    ev = A.event()
    check("A отримав EVT;LEAVE від C", ev[:2] == ["EVT", "LEAVE"] and ev[3] == "C", ev)
    check("інші клієнти працюють", A.req("PROBE", "still_alive")[2] == "OK")
    check("QUIT", A.req("QUIT")[2:] == ["OK", "BYE"] and A.closed.wait(3))
    check("STATS (CPU, RAM)", (lambda r: r[2] == "OK" and int(r[3]) >= 0 and int(r[4]) > 0)(B2.req("STATS")))
    B2.req("QUIT")

    print(f"\nПідсумок: {OK} успішно, {len(FAILS)} помилок")
    if FAILS:
        print("Провалені:", *FAILS, sep="\n  - ")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
