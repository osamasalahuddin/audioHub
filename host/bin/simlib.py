"""simlib - talk to the simulated audioHub chip from Python. Standard library only.

    from simlib import Sim
    sim = Sim()                                 # waits until the simulator is up
    sim.cmd("bt.connect", name="Pixel")         # any control command
    sim.wait_event("bt.call", fn="esp_a2d_sink_connect")
    sim.uart_tx().read(1000)                    # bytes on UART2's TX pin
    sim.reg(0x3ff6e014)                         # a live register, without side effects

The memory layout is documented in components/sim_hw/include/sim_pool.h.
"""
import ctypes
import json
import mmap
import os
import queue
import socket
import threading
import time

U32, I32 = ctypes.c_uint32, ctypes.c_int32


def _struct(name, fields):
    return type(name, (ctypes.LittleEndianStructure,), {"_fields_": fields})


def _u32(names):
    return [(n, U32) for n in names.split()]


Ring = _struct("Ring", [("name", ctypes.c_char * 24), *_u32("capacity data_off wr rd"), ("reserved", U32 * 6)])
Uart = _struct("Uart", [*_u32("enabled baud data_bits parity stop_bits_x2"), ("tx_pin", I32), ("rx_pin", I32),
                        *_u32("tx_fifo rx_fifo tx_bytes rx_bytes rx_overflows tx_unrouted cts"),
                        ("reserved", U32 * 2)])
I2s = _struct("I2s", [*_u32("tx_running tx_rate tx_bits tx_channels"), ("dout_pin", I32), ("bck_pin", I32),
                      ("ws_pin", I32), *_u32("tx_bytes tx_dma_errors dac_mode rx_running rx_rate rx_bits rx_channels"),
                      ("din_pin", I32), ("rx_bytes", U32)])
Dac = _struct("Dac", [*_u32("enabled rate"), ("level", U32 * 2), ("samples", U32), ("reserved", U32 * 3)])
Bt = _struct("Bt", [*_u32("stack_up connectable discoverable connected streaming sample_rate channels packets "
                          "packets_lost pcm_bytes underruns reserved"), ("device_name", ctypes.c_char * 32)])
Wifi = _struct("Wifi", [*_u32("ap_started channel stations udp_tx udp_dropped tcp_tx_bytes"),
                        ("reserved", U32 * 2), ("ssid", ctypes.c_char * 33), ("pad", ctypes.c_char * 15)])
Pool = _struct("Pool", [*_u32("magic version pool_size pid port_base engine_ticks reg_traps reg_fast irqs ring_count"),
                        ("reserved", U32 * 6), ("uart", Uart * 3), ("i2s", I2s * 2), ("dac", Dac), ("bt", Bt),
                        ("wifi", Wifi), ("pad", ctypes.c_uint8 * 512), ("ring", Ring * 23)])

MAGIC, VERSION = 0x42554841, 1
REGS_BASE, REGS_SIZE, REGS_OFF = 0x3FF00000, 0x80000, 0x4000
DRAM_BASE, DRAM_SIZE, DRAM_OFF = 0x3FFAE000, 0x52000, REGS_OFF + REGS_SIZE


class SimError(Exception):
    pass


def as_dict(s):
    """A status struct as a plain dictionary."""
    out = {}
    for name, _ in s._fields_:
        if name in ("reserved", "pad"):
            continue
        v = getattr(s, name)
        if isinstance(v, bytes):
            v = v.decode("utf-8", "replace")
        elif isinstance(v, ctypes.Array):
            v = list(v)
        out[name] = v
    return out


class Out:
    """Reads what the chip puts out, from the moment this object is created."""

    def __init__(self, sim, ring):
        self._mem, self._ring, self._pos, self.lost = sim.mem, ring, ring.wr, 0

    def read_now(self, limit=1 << 30):
        r = self._ring
        have = (r.wr - self._pos) & 0xFFFFFFFF
        if have > r.capacity:
            skip = have - r.capacity // 2
            self.lost += skip
            self._pos = (self._pos + skip) & 0xFFFFFFFF
            have -= skip
        n = min(have, limit)
        at = self._pos % r.capacity
        first = min(n, r.capacity - at)
        data = self._mem[r.data_off + at:r.data_off + at + first] + self._mem[r.data_off:r.data_off + n - first]
        self._pos = (self._pos + n) & 0xFFFFFFFF
        return data

    def read(self, count, timeout=5.0):
        """Exactly `count` bytes, or fewer if `timeout` seconds pass first."""
        out, end = bytearray(), time.monotonic() + timeout
        while len(out) < count and time.monotonic() < end:
            data = self.read_now(count - len(out))
            out += data
            if not data:
                time.sleep(0.001)
        return bytes(out)


class In:
    """Feeds one of the chip's inputs. Only one writer per input, please."""

    def __init__(self, sim, ring):
        self._mem, self._ring = sim.mem, ring

    @property
    def queued(self):
        return (self._ring.wr - self._ring.rd) & 0xFFFFFFFF

    def write(self, data, timeout=30.0):
        r, end = self._ring, time.monotonic() + timeout
        data = memoryview(bytes(data))
        while data:
            n = min(r.capacity - self.queued, len(data))
            if n == 0:
                if time.monotonic() > end:
                    raise SimError(f"{r.name.decode()}: the chip is not taking any input")
                time.sleep(0.001)
                continue
            at = r.wr % r.capacity
            first = min(n, r.capacity - at)
            self._mem[r.data_off + at:r.data_off + at + first] = data[:first]
            self._mem[r.data_off:r.data_off + n - first] = data[first:n]
            r.wr = (r.wr + n) & 0xFFFFFFFF      # only now can the chip see it
            data = data[n:]
            end = time.monotonic() + timeout


class Sim:
    def __init__(self, name=None, timeout=5.0):
        self.path = "/dev/shm/" + (name or os.environ.get("SIM_NAME") or "audiohub_sim")
        end = time.monotonic() + timeout
        while not self._open():
            if time.monotonic() > end:
                raise SimError(f"no simulator at {self.path}; start it with 'hidf run'")
            time.sleep(0.05)
        self._sock = None
        self._ids = 0
        self._replies, self._events = {}, queue.Queue()
        self._lock = threading.Lock()

    def _open(self):
        try:
            with open(self.path, "r+b") as f:
                if os.fstat(f.fileno()).st_size < DRAM_OFF:
                    return False
                self.mem = mmap.mmap(f.fileno(), 0)
        except OSError:
            return False
        self.pool = Pool.from_buffer(self.mem)
        if self.pool.magic != MAGIC or not os.path.exists(f"/proc/{self.pool.pid}"):
            return False        # starting up, or left behind by one that was killed
        if self.pool.version != VERSION:
            raise SimError(f"{self.path} has layout version {self.pool.version}, simlib expects {VERSION}")
        return True

    # ---- shared memory ----

    def ring(self, name):
        for r in self.pool.ring:
            if r.name == name.encode():
                return r
        raise SimError(f"no ring called {name}; there are " +
                       ", ".join(r.name.decode() for r in self.pool.ring))

    def out(self, name):
        return Out(self, self.ring(name))

    def input(self, name):
        return In(self, self.ring(name))

    def uart_tx(self, n=2):
        """What the chip sends."""
        return self.out(f"uart{n}.tx")

    def uart_rx(self, n=2):
        """What the chip receives."""
        return self.input(f"uart{n}.rx")

    def reg(self, addr):
        """A peripheral register, or a word of DMA memory, by its chip address."""
        if addr % 4 == 0 and 0 <= addr - REGS_BASE < REGS_SIZE:
            off = REGS_OFF + addr - REGS_BASE
        elif addr % 4 == 0 and 0 <= addr - DRAM_BASE < DRAM_SIZE:
            off = DRAM_OFF + addr - DRAM_BASE
        else:
            raise SimError(f"0x{addr:08x} is not a peripheral register or a word of DMA memory")
        return int.from_bytes(self.mem[off:off + 4], "little")

    def port(self, offset):
        return self.pool.port_base + offset

    def connect(self, offset):
        """A TCP connection to one of the simulator's ports, e.g. 12 = UART2 telnet."""
        return socket.create_connection(("127.0.0.1", self.port(offset)))

    # ---- control channel ----

    def _start(self):
        if self._sock is None:
            self._sock = self.connect(0)
            threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        try:
            for line in self._sock.makefile("r", encoding="utf-8", errors="replace"):
                m = json.loads(line)
                if "evt" in m:
                    self._events.put(m)
                elif m.get("id") in self._replies:
                    self._replies[m["id"]].put(m)
        except (OSError, ValueError):
            pass
        self._events.put(None)
        for q in list(self._replies.values()):
            q.put(None)

    def cmd(self, cmd, timeout=40.0, **args):
        """Run a control command. Returns the reply; raises SimError if it failed."""
        with self._lock:
            self._start()
            self._ids += 1
            args.update(cmd=cmd, id=self._ids)
            q = self._replies[self._ids] = queue.Queue()
            self._sock.sendall((json.dumps(args) + "\n").encode())
        try:
            reply = q.get(timeout=timeout)
        except queue.Empty:
            raise SimError(f"{cmd}: no answer; is the app stuck in a callback?") from None
        finally:
            del self._replies[args["id"]]
        if reply is None:
            raise SimError(f"{cmd}: the simulator went away")
        del reply["id"]
        if not reply.pop("ok"):
            raise SimError(f"{cmd}: {reply.get('error')}")
        return reply

    def events(self, timeout=None):
        """Yield events; stops after `timeout` seconds without one, or when the simulator exits."""
        self._start()
        while True:
            try:
                e = self._events.get(timeout=timeout)
            except queue.Empty:
                return
            if e is None:
                return
            yield e

    def wait_event(self, name, timeout=5.0, **match):
        """The next event with this name and these fields. Skips others."""
        end = time.monotonic() + timeout
        while (left := end - time.monotonic()) > 0:
            for e in self.events(left):
                if e["evt"] == name and all(e.get(k) == v for k, v in match.items()):
                    return e
                break
        raise SimError(f"no {name} {match or ''} event within {timeout} s")
