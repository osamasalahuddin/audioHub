#!/usr/bin/env python3
"""The outside half of the self test. Usually started by "hidf test".

usage: run.py FIRMWARE_ELF SELFTEST_ELF

Runs the real firmware and the self test firmware side by side, each with its own
shared memory pool and ports, and checks what goes in against what comes out.
"""
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bin"))
from simlib import Sim, SimError  # noqa: E402

results = []


def check(name, ok, detail=""):
    results.append((name, bool(ok)))
    print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f"  ({detail})" if detail != "" else ""), flush=True)


def wait(condition, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if condition():
            return True
        time.sleep(0.01)
    return bool(condition())


class Chip:
    """A simulator process with its own pool and ports."""

    def __init__(self, elf, tag, port_base):
        self.name = f"audiohub_test_{tag}_{os.getpid()}"
        self.log_file = tempfile.NamedTemporaryFile("w+", prefix=self.name + "_", suffix=".log", delete=False)
        self.proc = subprocess.Popen([elf], stdout=self.log_file, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                     env={**os.environ, "SIM_NAME": self.name, "SIM_PORT_BASE": str(port_base),
                                          "SIM_FLASH": self.log_file.name + ".flash"})
        try:
            self.sim = Sim(self.name)
        except SimError:
            self.proc.kill()
            sys.exit(f"{elf} did not start:\n{self.log()}")

    def log(self):
        with open(self.log_file.name, errors="replace") as f:
            return f.read()

    def saw(self, text, timeout=5.0):
        return wait(lambda: text in self.log() or self.dead(), timeout) and text in self.log()

    def dead(self):
        return self.proc.poll() is not None

    def stop(self):
        check(f"{self.name.split('_')[2]}: still running at the end", self.proc.poll() is None,
              f"log: {self.log_file.name}" if self.proc.poll() is not None else "")
        self.proc.send_signal(signal.SIGKILL)
        self.proc.wait()
        for path in ("/dev/shm/" + self.name, self.log_file.name + ".flash"):
            if os.path.exists(path):
                os.unlink(path)
        if all(ok for _, ok in results):
            os.unlink(self.log_file.name)


class Collector(threading.Thread):
    """Keeps reading a source until stopped."""

    def __init__(self, read):
        super().__init__(daemon=True)
        self.read, self.data, self.running = read, bytearray(), True
        self.start()

    def run(self):
        while self.running:
            got = self.read()
            if got is None:
                return
            self.data += got
            if not got:
                time.sleep(0.001)

    def stop(self):
        self.running = False
        self.join(2)
        return bytes(self.data)


def from_socket(s):
    s.settimeout(0.05)

    def read():
        try:
            return s.recv(65536) or None
        except socket.timeout:
            return b""
        except OSError:
            return None
    return read


def firmware(chip):
    """The unmodified audioHub application: Bluetooth in, UART2 both ways."""
    sim = chip.sim
    uart = sim.pool.uart[2]
    check("firmware: boots", chip.saw("Set delay report value: success"))
    check("firmware: UART2 set up", (uart.tx_pin, uart.rx_pin) == (17, 16) and abs(uart.baud / 3e6 - 1) < 0.01,
          f"{uart.baud} baud")

    tel, raw = sim.connect(12), sim.connect(22)
    time.sleep(0.1)
    log = sim.out("uart2.rxlog")
    tel.sendall(b"he\xff\xffllo\xff\xfd\x01!")      # an escaped 0xff, then the option IAC DO ECHO
    got = log.read(7, 2)
    check("uart2: receives from telnet", got == b"he\xffllo!", got)

    # Receive at line rate.
    data, col = os.urandom(300000), Collector(log.read_now)
    start = time.monotonic()
    sim.uart_rx().write(data)
    wait(lambda: len(col.data) >= len(data), 5)
    rate = len(data) / (time.monotonic() - start)
    check("uart2: receive data", col.stop() == data)
    check("uart2: receive rate", abs(rate / (uart.baud / 10) - 1) < 0.05, f"{rate:.0f} bytes/s")

    # Stream, with the radio jittering, while the receiver is kept busy too.
    sim.cmd("bt.config", cover_art=True)
    sim.cmd("bt.connect", name="Runner")
    check("bt: pairs and connects", chip.saw("authentication success: Runner") and chip.saw("state: Connected"))
    pcm = os.urandom(2560 * 69 * 4)                 # 4 s
    tel.settimeout(0.2)
    try:
        while tel.recv(4096):                       # the telnet greeting
            pass
    except socket.timeout:
        pass
    shm, t, r = (Collector(f) for f in (sim.uart_tx().read_now, from_socket(tel), from_socket(raw)))
    busy = threading.Event()

    def flood():
        while not busy.is_set():
            sim.uart_rx().write(os.urandom(3000))
    threading.Thread(target=flood, daemon=True).start()
    feed = sim.input("bt.pcm")
    feed.write(pcm[:100000])
    sim.cmd("bt.link", jitter_ms=25)
    sim.cmd("bt.start")
    start = time.monotonic()
    threading.Thread(target=lambda: feed.write(pcm[100000:]), daemon=True).start()
    sim.cmd("bt.metadata", title="Second Song")
    sim.cmd("bt.volume", volume=100)
    wait(lambda: len(shm.data) >= len(pcm), 8)
    seconds = time.monotonic() - start
    busy.set()
    time.sleep(0.2)
    check("bt to uart2: data", shm.stop() == pcm, f"{len(shm.data)} of {len(pcm)} bytes")
    check("bt to uart2: pace", 3.9 < seconds < 4.4, f"{seconds:.2f} s for 4.00 s of audio")
    check("bt to uart2: raw port", r.stop() == pcm)
    check("bt to uart2: telnet port", t.stop().replace(b"\xff\xff", b"\xff") == pcm)
    check("uart2: no overflow", uart.rx_overflows == 0)
    check("bt: track change", chip.saw("Second Song"))
    check("bt: cover art arrives", chip.saw("image size: 14118 bytes"))
    check("bt: volume", chip.saw("Volume is set by remote controller to: 78%"))

    sim.cmd("bt.suspend")
    sim.cmd("bt.config", rate=48000, channels=1)
    check("bt: codec change", chip.saw("sample rate: 48000"))
    sim.cmd("bt.link", loss_pct=50, jitter_ms=0, frames_per_packet=1)
    before, lost = sim.pool.bt.packets, sim.pool.bt.packets_lost
    feed.write(bytes(48000 * 2))
    sim.cmd("bt.start")
    wait(lambda: feed.queued == 0, 3)
    time.sleep(0.05)
    got, lost = sim.pool.bt.packets - before, sim.pool.bt.packets_lost - lost
    check("bt: packet loss", got + lost == 375 and 0.35 < lost / 375 < 0.65, f"{lost} of {got + lost} lost")
    sim.cmd("bt.disconnect", abnormal=True)
    check("bt: disconnect", chip.saw("state: Disconnected"))
    for i in range(10):
        sim.cmd("bt.connect")
        sim.cmd("bt.start")
        sim.cmd("bt.disconnect", abnormal=bool(i % 2))
    check("bt: ten reconnects", not sim.pool.bt.connected)
    try:
        sim.cmd("bt.start")
        check("bt: no stream without a connection", False)
    except SimError as e:
        check("bt: no stream without a connection", "not connected" in str(e))


def selftest_audio(chip):
    sim = chip.sim
    i2s, dac = sim.pool.i2s, sim.pool.dac
    i2s0, dac_out, echo = (Collector(sim.out(n).read_now) for n in ("i2s0.tx", "dac", "i2s1.tx"))

    check("i2s1: starts", wait(lambda: i2s[1].tx_running and i2s[1].rx_running, 5))
    data = b"".join(struct.pack("<I", 0x80000000 | i) for i in range(48000 * 2))     # one second
    sim.input("i2s1.rx").write(data)
    check("i2s1: echoes what it hears", wait(lambda: data in echo.data, 5))
    check("i2s1: 48 kHz, 32 bit", (i2s[1].tx_rate, i2s[1].tx_bits, i2s[1].rx_rate) == (48000, 32, 48000),
          f"{i2s[1].tx_rate} Hz")

    check("i2s0: 44.1 kHz, 16 bit, pins", wait(lambda: i2s[0].tx_running, 5) and
          abs(i2s[0].tx_rate - 44100) <= 5 and (i2s[0].tx_bits, i2s[0].dout_pin, i2s[0].bck_pin, i2s[0].ws_pin) ==
          (16, 25, 26, 22), f"{i2s[0].tx_rate} Hz")
    a, start = i2s[0].tx_bytes, time.monotonic()
    time.sleep(1)
    rate = (i2s[0].tx_bytes - a) / 4 / (time.monotonic() - start)
    check("i2s0: pace", abs(rate / 44100 - 1) < 0.03, f"{rate:.0f} frames/s")

    check("dac: oneshot level", wait(lambda: dac.enabled == 1 and dac.level[0] == 200 and dac.rate == 0, 8))
    wait(lambda: not i2s[0].tx_running, 1)
    words = struct.unpack(f"<{len(i2s0.data) // 4}I", i2s0.data[:len(i2s0.data) // 4 * 4])
    words = [w for w in words if w]
    total = 44100 * 4 // 512 * 512
    breaks = [(i, words[i - 1], words[i]) for i in range(1, len(words)) if words[i] != words[i - 1] + 1]
    # After the last frame the DMA ring goes round and repeats what is still in it, as on the chip.
    check("i2s0: every frame, in order", words[:total] == list(range(1, total + 1)) and
          all(w > total - 6 * 240 for w in words[total:]), f"{len(words)} frames, breaks (at, from, to): {breaks[:4]}")

    check("dac: continuous starts", wait(lambda: dac.rate and dac.enabled == 3, 5) and
          abs(dac.rate - 44100) < 50, f"{dac.rate} Hz")
    check("dac: finishes", chip.saw("audio done", 8))
    pairs = bytes(dac_out.stop())
    pattern = b"".join(bytes((i % 256, 255 - i % 256)) for i in range(512))
    at = pairs.find(pattern)
    want = pattern * (44100 * 2 // 512)
    check("dac: every sample, in order", at >= 0 and pairs[at:at + len(want)] == want, f"{len(pairs) // 2} pairs")
    i2s0.stop()
    echo.stop()


def selftest_pins(chip):
    sim = chip.sim
    check("uart1: ready for pattern", chip.saw("send +++ now"))
    time.sleep(0.05)
    sim.uart_rx(1).write(b"hello")
    time.sleep(0.05)
    sim.uart_rx(1).write(b"+++")
    time.sleep(0.1)
    sim.cmd("uart.error", port=1, kind="break")
    chip.saw("uart1 break")
    for level in (0, 1, 0):
        sim.cmd("gpio.set", pin=4, level=level)
        check(f"gpio: output follows input {level}",
              wait(lambda: sim.cmd("gpio.get", pin=5)["level"] == level, 1))


def packets(stream):
    """The TCP stream of tcp_audio.c as (sequence number, payload)."""
    out, at = [], 0
    while at + 16 <= len(stream):
        seq, _, size, _, _ = struct.unpack_from("<IIIHH", stream, at)
        if size != 2560:
            return None
        if at + 16 + size > len(stream):
            break
        out.append((seq, stream[at + 16:at + 16 + size]))
        at += 16 + size
    return out


def pcm_ok(payload):
    """selftest.c: left counts up, right is its complement."""
    s = struct.unpack("<1280H", payload)
    return all(s[i] ^ s[i + 1] == 0xffff for i in range(0, 1280, 2)) and \
        all((s[i + 2] - s[i]) & 0xffff == 1 for i in range(0, 1278, 2))


def echo(sim, here, kind):
    """What the app's echo server answers to a program at address `here`."""
    with socket.socket(socket.AF_INET, kind) as s:
        s.settimeout(0.5)
        s.bind((here, 0))
        try:
            s.connect(("127.0.0.1", sim.port(90)))
            s.sendall(b"echo")
            return s.recv(100) or None
        except OSError:
            return None


def selftest_net(chip):
    sim, wifi = chip.sim, chip.sim.pool.wifi
    here = f"127.77.{os.getpid() % 250}.2"      # all of 127/8 is this computer; stay out of others' way
    server = socket.create_server((here, 12345))
    server.settimeout(0)
    udp = []
    for port in (12345, 12346):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind((here, port))
        s.settimeout(0.05)
        udp.append(s)

    check("wifi: access point starts", wait(lambda: wifi.ap_started, 5) and wifi.ssid == b"myssid")
    check("net: a connection to nobody times out", chip.saw("Connection timeout", 8))
    check("net: datagrams to nobody are dropped", wait(lambda: wifi.udp_dropped > 0, 8) and wifi.udp_tx == 0)
    try:
        sim.cmd("wifi.join", password="not it")
        check("wifi: wrong password", False)
    except SimError as e:
        check("wifi: wrong password", "wrong password" in str(e))
    check("tcp server: deaf to outsiders", echo(sim, here, socket.SOCK_STREAM) is None)
    check("udp server: deaf to outsiders", echo(sim, here, socket.SOCK_DGRAM) is None)
    ip = sim.cmd("wifi.join", password="mypassword", host=here)["ip"]
    check("wifi: first address", ip == "192.168.4.2", ip)
    check("wifi: app sees the station", chip.saw("join, AID=1"))

    check("tcp server: hears a station", echo(sim, here, socket.SOCK_STREAM) == b"echo" and
          chip.saw("tcp from 192.168.4.2"))
    check("udp server: hears a station", echo(sim, here, socket.SOCK_DGRAM) == b"echo" and
          chip.saw("udp from 192.168.4.2"))
    held = socket.create_connection(("127.0.0.1", sim.port(90)), 2, (here, 0))
    chip.saw("echo connection over: closed")
    conn = []

    def accept():
        try:
            conn.append(server.accept()[0])
            return True
        except OSError:
            return False
    check("tcp: connects once the station is there", wait(accept, 15))
    if not conn:
        return
    tcp = Collector(from_socket(conn[-1]))
    left = Collector(from_socket(udp[0]))
    time.sleep(2)
    p = packets(bytes(tcp.data)) or []
    check("tcp: audio arrives", len(p) > 50 and all(pcm_ok(d) for _, d in p) and
          [n for n, _ in p] == list(range(p[0][0], p[0][0] + len(p))), f"{len(p)} packets")
    check("udp: left channel arrives", len(left.data) > 20000, f"{len(left.data)} bytes")

    sim.cmd("wifi.leave", ip=ip)
    check("wifi: app sees it leave", chip.saw("leave, AID=1"))
    check("tcp server: loses the station", chip.saw("echo connection over: Connection reset"))
    held.close()
    check("tcp: connection is lost with the station", chip.saw("Connection lost"))
    time.sleep(0.2)
    n = len(left.data)
    time.sleep(0.5)
    check("udp: silent after leaving", len(left.data) == n)
    sim.cmd("wifi.join", host=here)
    check("tcp: reconnects", wait(accept, 15))
    left.stop()
    for i in range(3):
        sim.cmd("wifi.join")
    try:
        sim.cmd("wifi.join")
        check("wifi: fifth station is refused", False)
    except SimError as e:
        check("wifi: fifth station is refused", "max_connection" in str(e))


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.strip())
    base = 20000 + os.getpid() % 60 * 200
    chips = [Chip(sys.argv[1], "firmware", base)]
    try:
        chips.append(Chip(sys.argv[2], "selftest", base + 100))
    except SystemExit:
        chips[0].stop()
        raise
    jobs = [(firmware, chips[0]), (selftest_audio, chips[1]), (selftest_pins, chips[1]), (selftest_net, chips[1])]
    failures = []

    def run(job, chip):
        try:
            job(chip)
        except Exception as e:      # noqa: BLE001 - report it, let the others finish
            failures.append(job.__name__)
            check(f"{job.__name__} ran to the end", False, repr(e))
    threads = [threading.Thread(target=run, args=j) for j in jobs]
    try:
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        for ok, name in re.findall(r"selftest: (PASS|FAIL): (.*)", chips[1].log()):
            check(f"on chip: {name}", ok == "PASS")
    finally:
        for c in chips:
            c.stop()
    bad = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(bad)} passed, {len(bad)} failed" + (": " + ", ".join(bad) if bad else ""))
    if bad:
        print("logs: " + " ".join(c.log_file.name for c in chips))
    sys.exit(bool(bad))


main()
