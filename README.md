# SupervisorNode — NUC140 Firmware

**Target:** Nuvoton NUC140 (ARM Cortex-M0 @ 48 MHz PLL from 12 MHz HXT)  
**Stack:** Bare-metal + FreeRTOS (`ARM_CM0`, `heap_4`) · `clang` + `arm-none-eabi-ld` + `openocd`  
**Status:** Telemetry clean, zero dropped frames, hardware watchdog active.

---

## Build & Flash

`Makefile` auto-enables `RTOS=1` when `FreeRTOS.h` is included and `SCOPE=1` when `scope.h` is included.

```sh
make                                       # Build default (EXAMPLE=baremetal_blink)
make EXAMPLE=supervised_note_main flash    # Build & flash SupervisorNode
make SOURCE=path/to/file.c flash           # Build & flash custom source
make all-examples                          # Build all examples in parallel
make scope                                 # Serve Web Serial Oscilloscope (:8000)
```

Other targets: `disasm`, `compile_commands`, `reset`, `debug-server` (`:3333`), `clean`.  
Overrides: `EXAMPLE`, `SOURCE`, `EXTRA_SRCS`, `RTOS` (`0`/`1`), `SCOPE` (`0`/`1`), `OPT` (`-O0`), `SWD_SPEED` (`1000`), `SCOPE_PORT` (`8000`).

---

## Examples

| Example | Role | Peripherals / Pins |
| :--- | :--- | :--- |
| [examples/baremetal_blink.c](examples/baremetal_blink.c) | Baseline GPIO LED blink. | `PC.12` (active-low LED) |
| [examples/oscilloscope.c](examples/oscilloscope.c) | 32-sample ping-pong ADC + PDMA scope @ 1 kHz. | `PA.6` (`ADC6`), `PA.12` (`PWM0`), `PB.4`/`PB.5` (`UART1` @ `115384`), `PDMA0`/`1`, `PC.12` |
| [examples/supervised_note_main.c](examples/supervised_note_main.c) | FreeRTOS `ADC7` telemetry node + `UART1` CLI + `WDT` supervisor. | `PA.7` (`ADC7`), `TIMER0`, `PB.4`/`PB.5` (`UART1`), `WDT`, `PC.12` |

---

## SupervisorNode Architecture (`supervised_note_main.c`)

![Supervisor Node Telemetry Architecture](docs/supervised_node_architecture.jpg)

### 1. Boot & Peripheral Init (`main()`)
- **Clocks & IO:** `48 MHz` PLL (`12 MHz` HXT), `PC.12` LED output, `UART1` @ **115384 bps** (`8N1`), `ADC7` @ `2 MHz` (`PA.7`, single mode).
- **Reset Cause Check:** Reads `WDT->WTCR` bit `2` (`WTRF`) right after `UART1_Init()`. If set, prints `[BOOT] WDT reset detected` and clears `WTRF`.
- **Scheduler Launch:** Creates `xConfigMutex`, `sensorTask` (prio `1`), `commandTask` (prio `2`), and `watchdogTask` (prio `1`), arms `WDT_Init()`, and starts FreeRTOS.

### 2. Periodic Sampling (`Timer0` → `sensorTask` → `UART1`)
- `Timer0` fires every `10 ms` default (`1 MHz` tick, `TCMPR = 10000`) and wakes `sensorTask` via `vTaskNotifyGiveFromISR()`.
- `sensorTask` waits with a **`100 ms` bounded timeout**, snapshots `g_cfg` under `xConfigMutex`, and reports `WDT_BIT_SENSOR`—even when paused (`off`) or running at slow `rate <ms>`.
- When `notified > 0` and `streaming == true`, it samples `ADC7` (`12-bit`), timestamps with `xTaskGetTickCount()`, and sends `seq=<seq_id>,ts=<timestamp>,val=<sample>\r\n` outside the lock.

### 3. Command Interface (`UART1_IRQHandler` → `commandTask`)
- `UART1_IRQHandler()` drains `UART1->RBR` into a 64-byte lock-free SPSC ring buffer (`rx_buffer[64]`) and notifies `commandTask`.
- `commandTask` (prio `2`) wakes immediately on RX or every **`100 ms`** on timeout, reports `WDT_BIT_CMD`, echoes input, and updates `g_cfg` under `xConfigMutex`:
  - `on` / `ON` — resume streaming
  - `off` / `OFF` — pause ADC + UART telemetry
  - `rate <ms>` (`1`–`10000`) — update `TIMER0->TCMPR = new_rate * 1000UL`
  - `status` / `STATUS` — print per-task stack high-water marks (words) and FreeRTOS heap (`free` / `min` bytes)
  - `hang` / `HANG` — fault-injection lockup (`for (;;) {}`) to trigger WDT reset recovery

### 4. Watchdog Supervisor (`watchdogTask` → `WDT`)

![Watchdog Supervisor Architecture](docs/watchdog_architecture.png)

- **Hardware WDT (`WDT_Init()`):** `10 kHz` LIRC (`CLK->PWRCON[3]`), `2^12` timeout (**~409.6 ms**), `18`-clock reset delay (**~1.8 ms**), system reset enabled (`WTE | WTRE`).
- **Supervisor Loop (`watchdogTask`):** Wakes every **`150 ms`**. Only calls `WDT_Kick()` if both `WDT_BIT_SENSOR` and `WDT_BIT_CMD` are set in `g_wdt_heartbeats`, then clears `g_wdt_heartbeats = 0`.
- **Fail-Safe:** If either task hangs or deadlocks on `xConfigMutex`, `WDT_Kick()` is withheld and the NUC140 resets cleanly.

### 5. Telemetry & Fault-Recovery Verification

**120 s Continuity Run:**

```sh
make EXAMPLE=supervised_note_main flash
python3 host/check_telemetry.py --port /dev/cu.usbserial-1140
```

```text
--- Telemetry Continuity Summary ---
Elapsed time    : 120.0 s
Frames received : 12001
Seq range       : 6691 -> 18691
Timestamp range : 66920 -> 186920 ticks
Sample range    : 0 .. 0
Dropped frames  : 0
Malformed lines : 0
RESULT: PASS (zero dropped frames)
```

**WDT Fault-Injection Recovery (`HANG` via UART1):**

```text
seq=280,ts=2810,val=570
seq=281,ts=2820,val=570
seq=282,ts=2830,val=570
HANG

[BOOT] WDT reset detected
seq=0,ts=10,val=570
```

**Stack High-Water Mark & Heap Telemetry (`STATUS` via UART1):**

```text
[MEM] stack_free_w: sensor=88 cmd=72 wdt=98 | heap_B: free=1800 min=1800
seq=1580,ts=15811,val=570
seq=1581,ts=15820,val=566
seq=1582,ts=15830,val=566
seq=1583,ts=15840,val=566
```

- Stack margins (out of `128` words / `512 B` per task): `sensor` `88` words (`352 B` free), `cmd` `72` words (`288 B` free), `wdt` `98` words (`392 B` free).
- Heap (`4096 B` total): `1800 B` free, `min == free` (zero runtime leaks/fragmentation).

---

## Drivers, RTOS & Host Tools

- **Scope Driver ([include/scope.h](include/scope.h), [drivers/scope.c](drivers/scope.c)):** Zero-heap 16-sample ping-pong `ADC6` + `PWMA CH0` + `PDMA0/1` + `UART1` (`115384` bps) probe (`10`–`2000` Hz, `48 MHz` HCLK).
- **FreeRTOS ([include/FreeRTOSConfig.h](include/FreeRTOSConfig.h), [rtos/freertos_support.c](rtos/freertos_support.c)):** `1 kHz` tick, preemption on, `5` priorities, `4096 B` heap (`heap_4`), mutexes, stack-overflow (`2`) & malloc-failed hooks, freestanding `string.h` helpers.
- **Startup ([startup/startup_support.c](startup/startup_support.c)):** Weak default `ProcessHardFault()`.
- **Host Tooling:** [host/oscilloscope/](host/oscilloscope/) (Web Serial UI), [host/timing_budget.py](host/timing_budget.py) (Cortex-M0 ELF cycle & UART window analyzer), [host/check_telemetry.py](host/check_telemetry.py) (`seq_id` continuity checker).

---

## Repository Layout

```text
.
├── Makefile                    # Clang + arm-none-eabi-ld + OpenOCD build/flash rules
├── docs/                       # Architecture diagrams
├── drivers/                    # Reusable peripheral drivers (scope.c)
├── examples/                   # baremetal_blink.c, oscilloscope.c, supervised_note_main.c
├── host/                       # Web Serial scope, timing_budget.py, check_telemetry.py
├── include/                    # FreeRTOSConfig.h, scope.h, bit_ops.h, freestanding headers
├── rtos/                       # Trimmed FreeRTOS (ARM_CM0) + freertos_support.c
├── startup/                    # startup_support.c
└── BSP/NUC100BSP/              # Nuvoton NUC100/NUC140 CMSIS, Device & StdDriver BSP
```
