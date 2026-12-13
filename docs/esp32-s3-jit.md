# ESP32-S3 JIT: Executable Memory and Safety Nets

The 68k-to-Xtensa burst JIT needs memory that the CPU can both **write** (to
install freshly translated blocks) and **execute**. On the ESP32-S3 neither is
available by default, and the reasons are chip-specific enough to be worth
writing down.

## 1. Memory protection must be off

`CONFIG_ESP_SYSTEM_MEMPROT` is enabled by default on the S3 (PMS, the
Permission Control Module). It splits internal RAM at a fixed address:

- below the split: read + execute
- above the split: read + write

and, as the IDF Kconfig help says, "allocating memory with `MALLOC_CAP_EXEC`
capability is not possible when this config is enabled". A writable, executable
region simply does not exist.

The probe in `jit_execmem_esp32.c` caught this immediately on hardware:

```text
m68kjit: JIT exec pool: 64KB static, dram 0x3fcb4480 / iram 0x403a4480
Guru Meditation Error: Core 0 panic'ed (Memory protection fault).
  memory type: IRAM0_SRAM
  faulting address: 0x403a4480
  world: PMS_WORLD_0
  operation type: EXEC
```

The write had succeeded (the pool sits above the split, so it is R+W); only the
instruction fetch was denied. `sdkconfig.defaults` therefore sets
`CONFIG_ESP_SYSTEM_MEMPROT=n`. This is a deliberate trade-off: Dragonfruit-S3 is
an emulator, not a secure appliance, and no W^X scheme can host a classic JIT.

## 2. Where the code lives

On the S3 the executable heap is also not available even with memory protection
off unless the image exposes one, so the cache is a **static array**:

```c
#define JIT_CACHE_BYTES (96 * 1024)
static uint32_t s_pool[JIT_CACHE_BYTES / 4] __attribute__((aligned(16)));
```

It lands in internal DRAM (`.bss`), and is executed through its **D/IRAM
instruction alias**:

```
DRAM alias  0x3fcb44b0   writable, not executable
IRAM alias  0x403a44b0   executable
offset      0x6f0000     (SOC_DIRAM_IRAM_LOW - SOC_DIRAM_DRAM_LOW)
```

Unlike the classic ESP32, the two aliases are **not word-inverted** on the S3
(`SOC_DIRAM_INVERTED` is undefined), so a word written through the data alias is
fetched unmodified. `esp_ptr_diram_dram_to_iram()` / `..._iram_to_dram()` handle
both cases, and `jit_exec_write_word()` writes via the data alias while the JIT
cache holds instruction addresses. After installing a block,
`jit_exec_icache_sync()` (`isync`) flushes the instruction pipeline; internal RAM
is not cached, so no cache writeback is involved.

The 96 KB pool leaves ~160 KB of internal heap for FreeRTOS stacks, DMA
descriptors and drivers (the 64 KB pool it replaced reported 191 835 bytes free
after the reserve). The boot line reports the exact figure:

```text
m68kjit: internal heap free after JIT reserve: 159835
```

## 3. The boot probe

Before any translated block runs, `jit_execmem_esp32.c` writes and calls a
three-instruction function:

```text
36 41 00   entry a1, 32
22 A0 2A   movi  a2, 42        ; (0xA << 12) | (42 << 16) | (2 << 4) | 2
1D F0      retw.n
```

It must return 42; otherwise the JIT stays disabled and the interpreter runs.
The bytes are stored as a byte array rather than pre-packed words because the
24-bit Xtensa encoding is easy to get wrong by hand — the first version had the
`movi` opcode nibble one byte too low, which decoded as a 16-bit load and
produced a `LoadProhibited` fault at `pool + 3` with `EXCVADDR=0x79`. Verify any
change with the toolchain itself:

```bash
printf '\x36\x41\x00\x22\xa0\x2a\x1d\xf0' > /tmp/probe.bin
xtensa-esp32s3-elf-objdump -D -b binary -m xtensa /tmp/probe.bin
```

## 4. Failure must not brick the device

The probe faults before any task exists, so a wrong executable-memory assumption
would reboot-loop. A counter in RTC no-init memory allows two consecutive
attempts; after that the JIT is skipped for the rest of the boot and the
interpreter runs:

```text
m68kjit: exec probe failed 2 boots in a row; JIT stays off (power-cycle to retry)
```

The magic word embeds a probe generation (`0x4A495431` = "JIT1"). Bump it
whenever the probe changes: RTC memory survives a flash reset, so a stale
counter would otherwise keep a fixed build from ever trying the JIT again.

## 5. What is translated, and the measured result

Only ROM is compiled. Palm applications are loaded into emulated RAM, so their
code stays on the interpreter and there is no self-modifying-code invalidation
problem to solve.

Measured on hardware with Palm OS 3.1 booting to the launcher:

| | interpreter | JIT |
|---|---:|---:|
| executing speed | ~11 MHz (67% of real) | **14.86 MHz (90%)** |
| native share at boot | 0% | 87% |
| steady-state native share | 0% | ~71-76% |

`blocks=346 evict=7` after ~15 s with a 64 KB pool (8 x 8 KB segments), which is
why the pool was later raised to 96 KB; watch `evict` in the periodic
`native_cyc=...` line to tune it. That line prints every ~5 s.

Note that the `EMU x.xx MHz` readout is cycles per wall-clock second, so it drops
while a panel refresh is scanning: the M5GFX panel-writer task (priority 6)
pauses the emulator for ~0.2-0.3 s per push.
