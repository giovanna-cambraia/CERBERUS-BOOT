# ICD-002: Flash controller (simulation)

Status: draft for v2. Scope: the emulated platform only. Nothing here describes
real hardware; the hardware port (ESP32 or STM32) replaces this block with the
vendor's flash controller and keeps the driver interface of the firmware.

## 1. Purpose

Until now the emulated flash was plain memory: any store changed it, a store
could never fail, and power could never be lost in the middle of an erase or a
program. This controller gives the firmware a command interface for erasing and
programming, with NOR semantics, and gives the test harness a way to cut the
power at an exact byte operation, leaving the byte in flight torn.

It exists so that the power-loss properties shown by the host-side sweeps
(`firmware/bl2_rust/tests/power_loss.rs`, `firmware/app_c/test/test_power_loss.c`
and `firmware/app_c/test/test_agent_power_loss.c`) can be shown again on the
firmware as built for RV32, running in Renode.

## 2. Placement

| | |
|---|---|
| Base address | `0x0003_0000` |
| Size | `0x1000` |
| Access | 32-bit, aligned. Byte and halfword accesses are not supported (reads give 0, writes are ignored). |
| Not in ASM-003 | A platform addition, like the OTA mailboxes. |

Reads of flash stay direct: the flash windows remain memory-mapped, so images
execute in place and the drivers read flash by loading from its address. Only
erase and program go through the controller.

## 3. Flash windows

| Window | Base | Size | Controller may erase and program it |
|---|---|---|---|
| BL2 partition | `0x4000_0000` | `0x2_0000` | no (read-only after provisioning) |
| Slot A | `0x4002_0000` | `0xE_0000` | yes |
| Slot B | `0x4010_0000` | `0xE_0000` | yes |
| NV state | `0x401E_0000` | `0x2_0000` | yes |

The platform description is `sim/renode/platform/cerberus.repl.in`. The sector
size is 4096 bytes. All writable windows start on, and are a multiple of, a
sector.

## 4. Registers

| Offset | Name | Access | Description |
|---|---|---|---|
| `0x000` | CMD | W | Command. Writing it executes the command at once. `1` = ERASE, `2` = PROGRAM. Any other value is an error. |
| `0x004` | ADDR | RW | Absolute flash address for the command. |
| `0x008` | LEN | RW | Number of bytes for PROGRAM, 1 to 256. Unused by ERASE. |
| `0x00C` | STATUS | R | Result of the last command, section 6. |
| `0x100` to `0x1FF` | DATA | RW | Program buffer, 64 words. Byte i of the data is bits `8*(i%4)+7 .. 8*(i%4)` of word `i/4` (little-endian). |
| `0x200` | FI_CUT_AT | RW | Test only. See section 7. Reset value `0xFFFF_FFFF` (never). |
| `0x204` | FI_TEAR | RW | Test only. `0` = clean, `1` = torn. Reset value 0. |
| `0x208` | FI_SEED | RW | Test only. Reset value 0. |
| `0x20C` | FI_POWER | W | Test only. Any write powers the flash on again. |
| `0x210` | FI_OPS | R | Test only. Byte operations completed since power-on. |

All other offsets read as 0 and ignore writes. Firmware must not touch offsets
from `0x200` up: that block does not exist on a real device.

## 5. Commands

A command is executed completely inside the write to CMD: there is no BUSY
state, and STATUS is valid as soon as the write returns.

**ERASE.** ADDR must be a multiple of 4096 and the whole sector must lie inside
one writable window (section 3). Every byte of the sector is set to `0xFF`, in
ascending address order. One byte is one byte operation.

**PROGRAM.** LEN must be 1 to 256 and `[ADDR, ADDR+LEN)` must lie inside one
writable window. Any alignment is allowed. The bytes are taken from DATA and
combined with the flash by NOR semantics: `new = old AND data`, so programming
can only clear bits and never set them. Bytes are programmed in ascending
address order. One byte is one byte operation.

A command that fails its checks changes nothing and consumes no byte
operations.

## 6. STATUS

| Bit | Name | Meaning |
|---|---|---|
| 0 | OK | The command completed. |
| 1 | ERR | The command was refused: bad command number, address, alignment, length or window. Flash is unchanged. |
| 2 | POWER_FAIL | The power was lost during this command, or was already lost. Flash may hold a torn byte. |

Writing CMD clears STATUS before the command runs. Exactly one of the three
bits is set after a command. Before the first command STATUS reads 0.

## 7. Fault injection (test only)

The harness, not the firmware, programs these registers through the monitor.

A byte operation is one erased or programmed byte. The controller counts them
from the last write to FI_POWER (FI_OPS reads the count). When a byte operation
is about to start and the count equals FI_CUT_AT, the power dies at that byte,
which is called the byte in flight:

| FI_TEAR | Byte in flight |
|---|---|
| 0, clean | left untouched |
| 1, torn, programming | each bit the program would have cleared made it or not, chosen at random: `new = old XOR ((old AND NOT data) AND r)` |
| 1, torn, erasing | left in an arbitrary state: `new = r` |

`r` is one byte from the generator below. After the cut no more byte operations
happen, every command ends with POWER_FAIL, and the flash keeps whatever it
holds, until FI_POWER is written. The byte in flight is not counted in FI_OPS.

Generator (xorshift64): when FI_POWER is written, the state is set to
`((FI_SEED * 0x9E3779B97F4A7C15) mod 2^64) OR 1`. Each draw updates it with
`x ^= x << 13; x ^= x >> 7; x ^= x << 17` (mod 2^64) and returns
`(x >> 24) AND 0xFF`. At most one draw is made per power cycle, at the cut.

Writing FI_POWER resets the byte-operation count, the generator and the
power-lost state. It does not change FI_CUT_AT, FI_TEAR or FI_SEED. To arm a
cut, write FI_CUT_AT, FI_TEAR and FI_SEED first and FI_POWER last. A phase with
no cut writes FI_CUT_AT = `0xFFFF_FFFF`.

The same (FI_CUT_AT, FI_TEAR, FI_SEED) and the same firmware always give the
same flash contents.

## 8. Reset behaviour

A CPU reset does not reset the controller: flash contents, FI registers and the
power-lost state survive it, as the RoT model's state does today. This is how a
scenario models a reboot after a power cut: reset the CPU, write FI_POWER, run
again.

If the harness never touches the FI registers, the controller behaves as flash
that never loses power.

## 9. Driver rules

The firmware drivers (BL2's `FlashMemory` implementation in
`firmware/bl2_rust/entry/src/main.rs`, and the C application's flash HAL) must:

1. keep reads direct, as loads from the flash address;
2. for PROGRAM: write the bytes to DATA, then ADDR and LEN, then CMD; a partial
   last word is padded (the padding is ignored); split anything longer than 256
   bytes into several commands in ascending order;
3. for ERASE: write ADDR, then CMD;
4. read STATUS after every command and report anything other than OK as a
   device error;
5. stop at the first failed command and not continue the sequence.

## 10. Limitations

- Commands are synchronous: no BUSY, no timing, no erase suspend.
- A direct store into a flash window still changes the memory, bypassing the
  controller. The drivers are the only code that may write flash; a guard that
  catches direct stores is not part of this interface yet.
- One byte in flight, and erase and program run in ascending order. Other
  failure modes are not modelled: read disturb, retention loss, wear, a
  program of an already programmed byte with a partial pattern.
- After a cut the CPU keeps running until the firmware stops. A real cut would
  stop it too. Scenarios must therefore use flows where nothing persistent
  (the RoT counter, for instance) can change after a storage error.

## 11. Relation to the host-side models

The three host-side sweeps use the same fault model: clean cut, torn program
per bit, arbitrary byte for a torn erase, a fixed-seed xorshift64. The model is
the same on purpose, so that a result at one level can be compared with the
others. The operation sequences differ (the emulated firmware also reads and
verifies), so the same cut number does not hit the same byte at each level.

## 12. Open points

- A guard against direct stores into the flash windows.
- Whether a BUSY state is worth adding for the C application's polling code.
