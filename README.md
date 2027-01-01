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
├── drivers/                    # Reusable NUC140 peripheral drivers (scope.c)
├── examples/                   # baremetal_blink.c, oscilloscope.c
├── rtos/                       # Trimmed FreeRTOS kernel (ARM_CM0) + freertos_support.c
├── startup/                    # startup_support.c
├── host/
│   ├── oscilloscope/           # Web Serial Oscilloscope UI + README
│   ├── timing_budget.py        # Static ELF cycle & UART window budget analyzer
│   └── check_telemetry.py      # UART telemetry seq_id continuity checker
└── BSP/NUC100BSP/              # Nuvoton NUC100/NUC140 CMSIS, Device & StdDriver BSP
```
