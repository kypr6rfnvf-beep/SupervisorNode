# SupervisorNode — NUC140 Firmware Base & Tooling

Bare-metal and FreeRTOS firmware base, reusable ADC+PDMA oscilloscope driver, and host tooling for the **Nuvoton NUC140** (ARM Cortex-M0 @ 48 MHz PLL from 12 MHz HXT).

---

## Build System

The [Makefile](Makefile) compiles with `clang` (`--target=arm-none-eabi -mcpu=cortex-m0 -mthumb -std=c11 -O0`), links with `arm-none-eabi-ld`, and flashes via `openocd` (`interface/nulink.cfg`, `target/numicro.cfg`). It automatically links FreeRTOS when `$(SOURCE)` includes `FreeRTOS.h` (`RTOS=1`) and [drivers/scope.c](drivers/scope.c) when it includes `scope.h` (`SCOPE=1`).

```sh
# Build the default example (EXAMPLE=baremetal_blink)
make

# Build and flash a specific example or source file
make EXAMPLE=oscilloscope flash
make SOURCE=path/to/file.c flash

# Build every example in examples/*.c in parallel
make all-examples

# Serve the Web Serial Oscilloscope at http://127.0.0.1:8000/
make scope

# Other targets
make disasm             # Generate build/<program>.lst disassembly listing
make compile_commands   # Generate compile_commands.json for clangd/IDE
make reset              # Reset and run MCU via OpenOCD
make debug-server       # Start OpenOCD GDB server on :3333
make clean              # Remove build/
```

Configurable variables: `EXAMPLE`, `SOURCE`, `EXTRA_SRCS`, `RTOS` (`0`/`1`), `SCOPE` (`0`/`1`), `OPT` (default `-O0`), `SWD_SPEED` (default `1000`), and `SCOPE_PORT` (default `8000`).

---

## Examples

| Example | Description | Pins / Peripherals |
| :--- | :--- | :--- |
| [examples/baremetal_blink.c](examples/baremetal_blink.c) | Bare-metal GPIO blink with a busy-wait loop. | `PC.12` (active-low LED) |
| [examples/oscilloscope.c](examples/oscilloscope.c) | Standalone 32-sample ping-pong ADC + PDMA oscilloscope triggered by `PWMA CH0` at 1 kHz (50% duty cycle, output enabled on `PA.12`), streaming ASCII samples over `UART1` (8N1, `115384` bps). | `PA.6` (`ADC6`), `PA.12` (`PWM0`), `PB.4`/`PB.5` (`UART1`), `PDMA0`/`PDMA1`, `PC.12` |
| [examples/supervised_note_main.c](examples/supervised_note_main.c) | FreeRTOS `Timer0`-driven `ADC7` telemetry node streaming `seq=<seq_id>,ts=<timestamp>,val=<sample>` frames over `UART1`, with `UART1` RX interrupt + ring-buffer CLI (`on`, `off`, `rate <ms>`), mutex-protected runtime config, and `WDT` heartbeat supervisor. | `PA.7` (`ADC7`), `TIMER0`, `PB.4`/`PB.5` (`UART1`), `WDT`, `PC.12` |

---

## Supervisor Node Telemetry Design (`supervised_note_main.c`)

![Supervisor Node Telemetry Architecture](docs/supervised_node_architecture.jpg)

1. **System & Peripheral Configuration (`main()`):**
   - `SYS_Clock_Init()` configures the ARM Cortex-M0 core to run at **48 MHz** from the 12 MHz HXT via PLL.
   - `GPIO_Init()` configures `PC.12` as push-pull output, and `UART1_Init()` configures `PB.4`/`PB.5` at **115384 bps** (8N1, `48 MHz / (16 * (24 + 2))`).
   - `ADC_Init()` enables the ADC clock (`48 MHz PLL / 24 = 2 MHz` via `CLK->CLKDIV[23:16] = 23`), routes `PA.7` to `ADC7`, disables the digital input path (`PA->OFFD[23]`), sets Input mode (`PA->PMD[15:14] = 00`), and enables `ADC->ADCR` in Single mode.
   - `main()` checks `WDT->WTCR` `WTRF` (bit `2`) after `UART1_Init()` (printing `[BOOT] WDT reset detected` and clearing the flag if set), creates `xConfigMutex` (`xSemaphoreCreateMutex()`), creates `sensorTask` (priority 1), `commandTask` (priority 2), and `watchdogTask` (priority 1), calls `WDT_Init()`, and starts the FreeRTOS scheduler.
2. **10 ms Periodic Wakeup (`Timer0` & `TMR0_IRQHandler`):**
   - `sensorTask` initializes `Timer0` (`48 MHz / (47 + 1) = 1 MHz` tick, `TCMPR = 10000` -> **10 ms** periodic interrupt) and waits on `ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100))` so it still reports its watchdog heartbeat even when paused (`off`) or running at slow `rate <ms>`.
   - Every 10 ms (or the configured `rate_ms`), `TMR0_IRQHandler()` clears `TIMER0->TISR` and wakes `sensorTask` via `vTaskNotifyGiveFromISR()` + `portYIELD_FROM_ISR()`.
3. **Sample, Format & Stream (`sensorTask` → `ADC` → `UART1`):**
   - On wakeup, `sensorTask` locks `xConfigMutex` only to copy `g_cfg` (`{streaming, rate_ms}`) into a local struct, unlocks immediately, and skips ADC/UART if `!streaming`.
   - When streaming is enabled, `sensorTask` starts a conversion (`ADC->ADCR |= (1 << 11)`), polls `ADC->ADSR[0]` (`ADF`), clears `ADF`, and reads the 12-bit sample from `ADC->ADDR[7] & 0xFFFUL`.
   - It reads the FreeRTOS tick timestamp (`xTaskGetTickCount()`), increments a 16-bit `seq_id`, formats `seq=<seq_id>,ts=<timestamp>,val=<sample>\r\n`, and transmits it over `UART1` outside the lock for verification with `host/check_telemetry.py`.
4. **UART1 RX Ring Buffer & Command Task (`UART1_IRQHandler` → `rx_buffer` → `commandTask`):**
   - `UART1_IRQHandler()` drains `UART1->RBR` while `!(UART1->FSR & (1 << 14))`, pushes bytes into the 64-byte lock-free SPSC ring buffer (`rx_buffer[64]`, `rx_head`, `rx_tail`), and wakes `commandTask` via `vTaskNotifyGiveFromISR()`.
   - `commandTask` (priority 2) waits up to `100 ms` on `ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100))`, pops bytes with `rx_pop()`, echoes them over `UART1`, reports `WDT_BIT_CMD`, and on `\r`/`\n` updates `g_cfg` under `xConfigMutex`:
     - `on` / `ON`: enables `g_cfg.streaming = true`
     - `off` / `OFF`: sets `g_cfg.streaming = false` (pauses ADC conversion + UART telemetry)
     - `rate <ms>` (`1`–`10000`): updates `g_cfg.rate_ms` and reconfigures `TIMER0->TCMPR = new_rate * 1000UL`
5. **Watchdog Supervisor (`watchdogTask` & `WDT`):**

![Watchdog Supervisor Architecture](docs/watchdog_architecture.png)

   - `WDT_Init()` enables the **10 kHz LIRC** (`CLK->PWRCON[3]`), selects LIRC for `WDT` (`CLK->CLKSEL1[1:0] = 0b11`), sets a `2^12` clock timeout (**~409.6 ms**, `WTIS = 0b100`) plus an 18-clock reset delay (**~1.8 ms**, `WTRDSEL = 0b10`), and enables `WDT` + system reset (`WTE` | `WTRE`).
   - `sensorTask` and `commandTask` each call `wdt_report_alive()` to set `WDT_BIT_SENSOR` (`1 << 0`) and `WDT_BIT_CMD` (`1 << 1`) in `g_wdt_heartbeats` under a critical section.
   - `watchdogTask` wakes every **150 ms**, checks that both bits are set, clears `g_wdt_heartbeats = 0`, and calls `WDT_Kick()`. If either task hangs or deadlocks, `WDT_Kick()` is skipped and the hardware `WDT` resets the Cortex-M0.

### Build & Telemetry Verification

```sh
make EXAMPLE=supervised_note_main flash
python3 host/check_telemetry.py --port /dev/cu.usbserial-1140
```

```text
Listening on /dev/cu.usbserial-1140 at 115200 baud for 120 s (Ctrl+C to stop early)...
[ 10.0s] frames=1002 last_seq=7692 dropped=0
[ 20.0s] frames=2003 last_seq=8693 dropped=0
[ 30.0s] frames=3004 last_seq=9694 dropped=0
[ 40.0s] frames=4005 last_seq=10695 dropped=0
[ 50.0s] frames=5006 last_seq=11696 dropped=0
[ 60.1s] frames=6007 last_seq=12697 dropped=0
[ 70.1s] frames=7008 last_seq=13698 dropped=0
[ 80.1s] frames=8009 last_seq=14699 dropped=0
[ 90.1s] frames=9010 last_seq=15700 dropped=0
[100.1s] frames=10011 last_seq=16701 dropped=0
[110.1s] frames=11012 last_seq=17702 dropped=0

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

---

## Drivers, Startup & Runtime

- **Scope Driver ([include/scope.h](include/scope.h), [drivers/scope.c](drivers/scope.c)):** Zero-heap oscilloscope probe (`Scope_Init()` for 1 kHz default, `Scope_InitRate(hz)` clamped to `10`–`2000` Hz) using 16-sample ping-pong double buffering on `PA.6` (`ADC6`), `PWMA CH0` (interrupt only; `PA.12` pin output left disabled), `PDMA0`/`PDMA1`, and `UART1` (`PB.4`/`PB.5` @ `115384` bps). Expects a 48 MHz HCLK/PLL clock.
- **FreeRTOS Config ([include/FreeRTOSConfig.h](include/FreeRTOSConfig.h)):** `configCPU_CLOCK_HZ` = `48000000UL`, `configTICK_RATE_HZ` = `1000`, `configUSE_PREEMPTION` = `1`, `configMAX_PRIORITIES` = `5`, `configMINIMAL_STACK_SIZE` = `64`, `configTOTAL_HEAP_SIZE` = `4096` (`heap_4.c`), `configUSE_MUTEXES` = `1`, `configUSE_MALLOC_FAILED_HOOK` = `1`, `configCHECK_FOR_STACK_OVERFLOW` = `2`, `INCLUDE_vTaskDelay` = `1`, `INCLUDE_xTaskDelayUntil` = `1`, `INCLUDE_uxTaskGetStackHighWaterMark` = `1`.
- **FreeRTOS Kernel ([rtos/FreeRTOS/](rtos/FreeRTOS/)):** Trimmed to `include/`, kernel sources (`tasks.c`, `list.c`, `queue.c`, `timers.c`, `event_groups.c`, `stream_buffer.c`, `croutine.c`), `portable/GCC/ARM_CM0/`, `portable/MemMang/` (`heap_1.c`–`heap_5.c`), and `LICENSE.md`.
- **Runtime Helpers ([rtos/freertos_support.c](rtos/freertos_support.c)):** Freestanding `memset`, `memcpy`, `memmove`, and `strlen`, plus weak default `vApplicationStackOverflowHook()` and `vApplicationMallocFailedHook()`.
- **Startup Support ([startup/startup_support.c](startup/startup_support.c)):** Weak default `ProcessHardFault()` called by the vendor startup's `HardFault_Handler`.
- **Headers ([include/](include/)):** [bit_ops.h](include/bit_ops.h) (`BIT_SET`, `BIT_CLEAR`, `BIT_TOGGLE`, `BIT_CHECK`), plus minimal freestanding [stdlib.h](include/stdlib.h) and [string.h](include/string.h).

---

## Host Tools

- **Web Serial Oscilloscope ([host/oscilloscope/](host/oscilloscope/)):** Browser UI (`index.html`, `app.js`, `style.css`) for viewing `UART1` waveforms. Start with `make scope`. See [host/oscilloscope/README.md](host/oscilloscope/README.md).
- **Timing Budget Analyzer ([host/timing_budget.py](host/timing_budget.py)):** Static Cortex-M0 ELF function cycle/hotspot analyzer (`--elf`, `--func` / `--list-funcs`) and NUC140 UART/window timing budget planner (`--window-ms`, `--bytes`, `--baud`).
- **Telemetry Continuity Checker ([host/check_telemetry.py](host/check_telemetry.py)):** Checks `seq_id` continuity on `seq=<seq_id>,ts=<timestamp>,val=<sample>` UART lines at `115200` baud (uses `pyserial` if installed, or POSIX `termios`).

---

## Repository Structure

```text
.
├── Makefile                    # Clang + arm-none-eabi-ld + OpenOCD build/flash rules
├── LICENSE                     # Project license
├── include/                    # FreeRTOSConfig.h, scope.h, bit_ops.h, freestanding headers
├── docs/                       # Architecture diagrams
├── drivers/                    # Reusable NUC140 peripheral drivers (scope.c)
├── examples/                   # baremetal_blink.c, oscilloscope.c, supervised_note_main.c
├── rtos/                       # Trimmed FreeRTOS kernel (ARM_CM0) + freertos_support.c
├── startup/                    # startup_support.c
├── host/
│   ├── oscilloscope/           # Web Serial Oscilloscope UI + README
│   ├── timing_budget.py        # Static ELF cycle & UART window budget analyzer
│   └── check_telemetry.py      # UART telemetry seq_id continuity checker
└── BSP/NUC100BSP/              # Nuvoton NUC100/NUC140 CMSIS, Device & StdDriver BSP
```
