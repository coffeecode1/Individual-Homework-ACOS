#!/usr/bin/env python3
# Запуск из корня проекта: python3 tests/run_tests_udp.py
import os
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

os.chdir(Path(__file__).resolve().parents[1])
OUT = Path(tempfile.mkdtemp(prefix="crossroad-udp-"))
IP = "127.0.0.1"
SIDES = ("north", "east", "south", "west")
processes = []


def start(name, program, *args):
    with (OUT / name).open("w") as output:
        p = subprocess.Popen(["./bin/crossroad-udp-" + program, *args],
                             stdout=output, stderr=subprocess.STDOUT)
    processes.append(p)
    return p


def wait_for(name, text):
    end = time.monotonic() + 10
    while time.monotonic() < end:
        if text in (OUT / name).read_bytes().decode(errors="replace"):
            return
        time.sleep(0.02)
    raise AssertionError(f"В {name} не появилось {text}")


def server(name, *args):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind((IP, 0))
        port = str(probe.getsockname()[1])
    p = start(name, "server", IP, port, "-q", "-d", "0", "-s", "39", *args,
              "-l", str(OUT / (name + ".log")))
    wait_for(name, "UDP READY")
    return p, port


def clients(name, port, sides=SIDES):
    return [start(name + "-" + side, "client", IP, port, side) for side in sides]


def finish(name, p, peers, reason):
    assert p.wait(timeout=30) == 0, (OUT / name).read_text()
    for peer in peers:
        assert peer.wait(timeout=10) == 0
    log = (OUT / (name + ".log")).read_text()
    assert reason in log and "Нарушений инвариантов: 0" in log
    return [line for line in log.splitlines() if line.startswith("[t=") and "] СЕТЬ:" not in line]


def scenarios():
    cases = {"base": "300 тактов", "lanes": "пропущено заданное число участников",
             "overload": "ОТКАЗ", "stress": "400 тактов"}
    for name, expected in cases.items():
        p, port = server(name, "-c", f"data/{name}.cfg")
        events = finish(name, p, clients(name, port), expected)
        if name == "base":
            baseline = events
        print("OK", name, flush=True)

    p, port = server("repeat", "-c", "data/base.cfg")
    watch = start("observer", "observer", IP, port)
    wait_for("observer", "СОСТОЯНИЕ t=0,")
    events = finish("repeat", p, [watch, *clients("repeat", port)], "300 тактов")
    assert events == baseline
    assert "END " in (OUT / "observer").read_text()
    print("OK при одинаковом seed наблюдатель не влияет на события", flush=True)


def reconnect():
    p, port = server("dynamic", "-i", "-d", "30")
    first = start("first", "observer", IP, port)
    second = start("second", "observer", IP, port)
    for name in ("first", "second"):
        wait_for(name, "СОСТОЯНИЕ t=0,")
    workers = clients("dynamic", port)
    wait_for("first", "СОСТОЯНИЕ t=3,")
    first.terminate()
    assert first.wait(timeout=3) == 0
    wait_for("second", "СОСТОЯНИЕ t=5,")
    assert start("duplicate", "client", IP, port, "east").wait(timeout=3) != 0
    workers[0].terminate()
    workers[0].wait(timeout=3)
    wait_for("second", "north отключился")
    third = start("third", "observer", IP, port)
    wait_for("third", "Ждём клиента north")
    assert "СОСТОЯНИЕ t=0," not in (OUT / "third").read_text()
    workers[0] = start("restart", "client", IP, port, "north")
    wait_for("third", "подключился north")
    wait_for("restart", "[t=")
    # При аварийном выходе клиент не успевает послать finished.
    workers[1].kill()
    workers[1].wait(timeout=3)
    wait_for("third", "east отключился")
    workers[1] = start("restart-east", "client", IP, port, "east")
    wait_for("restart-east", "[t=")
    wait_for("third", "подключился east")
    p.send_signal(signal.SIGINT)
    finish("dynamic", p, [*workers, second, third], "прервано пользователем")
    for name in ("second", "third", "restart", "restart-east"):
        assert "END " in (OUT / name).read_text()
    print("OK наблюдатели, занятая роль, перезапуск двух сторон, Ctrl+C", flush=True)


def receive(sock, prefix):
    end = time.monotonic() + 3
    while time.monotonic() < end:
        msg = sock.recv(2048)
        if msg.startswith(prefix):
            return msg
    raise AssertionError(prefix)


def packet_loss():
    p, port = server("loss", "-t", "2")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as north:
        north.settimeout(3)
        north.connect((IP, int(port)))
        north.send(b"WORK 0")
        receive(north, b"OK")
        workers = clients("loss", port, SIDES[1:])
        first = receive(north, b"TICK 0 ")
        # Первый запрос пропускаем. На повторный отвечаем дважды.
        assert receive(north, b"TICK 0 ") == first
        north.send(b"ARRIVE 0 2 0 0")
        north.send(b"ARRIVE 0 2 0 0")
        receive(north, b"TICK 1 ")
        north.send(b"ARRIVE 0 2 0 0")
        north.send(b"ARRIVE 1 4 0 0")
        north.send(b"ARRIVE 1 -1 0 0")
        end = receive(north, b"END ")
        assert receive(north, b"END ") == end
        north.send(b"finished")
    events = finish("loss", p, workers, "2 тактов")
    assert sum("прибыло с севера" in line for line in events) == 1
    text = (OUT / "loss.log").read_text()
    assert "повторных запросов 0," not in text
    assert "пропущено старых и повторных ответов 2" in text
    print("OK потеря TICK и END, повтор, старый такт и неверный манёвр", flush=True)


def saved_answer():
    p, port = server("saved", "-t", "1")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as north, \
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as west:
        for sock, role in ((north, b"WORK 0"), (west, b"WORK 3")):
            sock.settimeout(3)
            sock.connect((IP, int(port)))
            sock.send(role)
            receive(sock, b"OK")
        workers = clients("saved", port, ("east", "south"))
        receive(north, b"TICK 0 ")
        receive(west, b"TICK 0 ")
        north.send(b"ARRIVE 0 -1 0 1")
        north.send(b"finished")
        wait_for("saved.log", "north отключился")
        workers += clients("saved", port, ("north",))
        west.send(b"ARRIVE 0 -1 0 0")
        receive(west, b"END ")
        west.send(b"finished")
    events = finish("saved", p, workers, "1 тактов")
    assert sum("к северному переходу" in line for line in events) == 1
    assert "[t=" not in (OUT / "saved-north").read_text()
    print("OK ответ до отключения учтён ровно один раз", flush=True)


def main():
    print("Журналы", OUT, flush=True)
    scenarios()
    reconnect()
    packet_loss()
    saved_answer()
    p, port = server("paused", "-i")
    watch = start("paused-watch", "observer", IP, port)
    workers = clients("paused", port, ("west",))
    wait_for("paused-watch", "СОСТОЯНИЕ")
    wait_for("paused.log", "подключился west")
    p.terminate()
    finish("paused", p, [watch, *workers], "прервано пользователем")
    print("OK остановка во время ожидания клиентов", flush=True)
    for args in [(IP, "0"), ("bad", "9000"), (IP, "9000", "-c", "data/bad-phase.cfg"),
                 (IP, "9000", "-c", "data/no-file.cfg")]:
        assert start("invalid", "server", *args).wait(timeout=3) != 0
    print("OK неверные параметры", flush=True)


try:
    main()
finally:
    for process in processes:
        if process.poll() is None:
            process.kill()
        process.wait()
