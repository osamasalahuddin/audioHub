# audioHub on the host

Builds the firmware in `../main` as a 32 bit Linux program and runs it against
simulated ESP32 hardware. The app sources are used as they are. The UART, I2S, DAC
and GPIO drivers are the original ESP-IDF sources, recompiled; they talk to a
register-level model of the peripherals. Bluetooth and WiFi are replaced at the
ESP-IDF API.

## Use

```bash
source host/export.sh     # once per shell
hidf build
hidf run
```

In another shell, also after `source host/export.sh`:

```bash
simctl status
simctl bt.connect name="My Phone"
simctl play music.wav     # or tone:440
telnet 127.0.0.1 5512     # UART2
```

`hidf test` runs the self test (about 20 s). `hidf gdb` debugs. `hidf erase-flash`
blanks the flash image, which otherwise survives restarts. Any other argument goes to
`idf.py`. Needs `gcc-multilib` and ESP-IDF at `$IDF_PATH` or `~/projects/esp/esp-idf`.

App options come from the firmware's own `../sdkconfig`. `host/sdkconfig` only
configures the host side (kernel, logging).

## Ports

All on 127.0.0.1. `SIM_PORT_BASE` (default 5500) moves them, `SIM_NAME` renames the
shared memory; set both to run several simulators.

| Port | What |
|---|---|
| 5500 | Control: one JSON object per line, `{"cmd": "bt.connect", "id": 1}`. Replies and events come back the same way |
| 5510, 5511, 5512 | UART0, 1, 2 as telnet |
| 5520, 5521, 5522 | UART0, 1, 2 as raw bytes; use these from programs |
| 5530, 5531 | I2S0, I2S1: you receive data-out, and send data-in |
| 5540 | DAC: byte pairs, GPIO25 and GPIO26 |
| 5550 | Bluetooth: s16le PCM for the phone to play (then `simctl bt.start`) |

## Shared memory

`/dev/shm/audiohub_sim` holds the live registers, the DMA memory, status counters and
ring buffers for every signal above. The layout is in
[sim_pool.h](components/sim_hw/include/sim_pool.h), which any C or C++ program can
include. From Python:

```python
from simlib import Sim              # host/bin
sim = Sim()
tx = sim.uart_tx(2)                 # from now on
sim.uart_rx(2).write(b"hello")
sim.cmd("bt.connect", name="Pixel", bonded=True)
sim.input("bt.pcm").write(pcm)
sim.cmd("bt.start")
print(tx.read(4096))
print(sim.pool.uart[2].baud, hex(sim.reg(0x3ff6e014)))
```

[selftest/run.py](selftest/run.py) has more examples.

## Commands

`simctl --help` lists them with their arguments.

**Bluetooth.** Pairing (SSP or PIN), abnormal disconnects, SBC rate, channels and
bitpool, packet loss, jitter and packet size, metadata, cover art, volume, keys, play
status, capabilities. `bt.raw` delivers any callback event with any contents. Every API
call the app makes appears in `simctl events`.

**WiFi.** `wifi.join` puts a station on the SoftAP; the app then gets the usual events.
What the app sends to `192.168.4.x:port` arrives at `127.0.0.1:port` (or `host=`), but
only while that station is joined. Without it, UDP vanishes and TCP times out;
`wifi.leave` breaks open connections. A server in the app is on its usual port on
127.0.0.1, and answers only programs whose address is a joined station's `host`; the app
sees them as `192.168.4.x`. To tell several stations apart, give each its own `host`
(127.0.0.2, 127.0.0.3, ...). Commands work once the app has started WiFi: `ap_main()` is commented out
in `main.c` at the moment.

**Wires.** `uart.cts`, `uart.error`, `gpio.set`, `gpio.release`, `gpio.get`.

## How it works

- The peripheral registers are mapped at their real addresses with no access rights. A
  load or store faults, and the handler carries it out on the model while the task
  waits. Register macros the UART driver uses for FIFO bytes skip the fault.
- The hardware runs in one Linux thread (`engine.c`), outside FreeRTOS and invisible to
  the app. It steps every 10 us while data is moving, which keeps one CPU core busy, and
  sleeps when nothing moves (input through shared memory then starts within 1 ms). The
  models work from the clock, so baud and sample rates stay exact if Linux delays a step.
  With too many simulators at once for the PC (about five, on 16 threads) receiving at
  3 Mbaud falls below line rate; nothing is lost, it only takes longer.
- Interrupts are signals to the running task, dispatched to handlers registered with
  `esp_intr_alloc()`. While an ISR is late or draining a FIFO, incoming data is held
  back instead of overflowing, because the delay is the PC's and not the chip's. It then
  arrives at up to twice the line rate until it has caught up.
- `components/` replaces ESP-IDF components of the same name.

## Not simulated

- UART: XON/XOFF, RS485 collision detection, IrDA, autobaud
- I2S: PDM, external clocks. DAC: cosine generator
- WiFi: station mode. Bluetooth: anything but A2DP sink, AVRCP and GAP
- `esp_timer` callbacks (a link error if used); `esp_timer_get_time()` works
- Timing of the CPU: code runs at the PC's speed, on one core, with the PC's stack and
  heap. A stack or memory problem on the chip will not show here
- The console log goes to stdout, not to UART0
