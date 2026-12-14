# ADR-007: A flash controller with a fault schedule for the emulated platform

- **Status:** Proposed. The drivers and their host-side tests are verified. The
  controller peripheral and the emulator scenarios do not exist yet (see "Not
  shown yet").
- **Context:** REQ-003 asks for resilient A/B updates. The host-side sweeps
  (`firmware/bl2_rust/tests/power_loss.rs`, `firmware/app_c/test/test_power_loss.c`
  and `firmware/app_c/test/test_agent_power_loss.c`) cut the power at every byte
  operation of the NV writer and of an OTA update. They run on models of the
  firmware logic, not on the firmware built for RV32. The emulated flash is plain
  memory, so a store always succeeds, an erase is not an operation, and power
  cannot be lost halfway through a byte. Showing REQ-003 on the real binaries needs
  a flash model where erase and program are operations that can be interrupted.
  This is related to ADR-003, which also records a platform decision for Renode.
- **Decision:** Add a flash controller peripheral at `0x0003_0000`, specified in
  `docs/interfaces/ICD-002_flash_controller.md`. Reads of flash stay direct, so
  images still run in place. Erase and program go through a command interface.
  A test-only register block can cut the power at an exact byte operation and
  leave the byte in flight torn. The drivers sit behind a small bus abstraction in
  both languages: `firmware/bl2_rust/src/flash_ctrl.rs` and
  `firmware/app_c/include/app_flash_ctrl.h`.

## Alternatives considered

- **A watchpoint on plain memory.** Renode would count stores to the flash
  windows and stop the machine after N of them. It needs no new peripheral and no
  driver change. It was rejected because plain stores do not carry NOR semantics
  (program can only clear bits) or the notion of an erase. A cut could not leave a
  torn byte in the same way as the host models, and firmware that wrote flash by
  direct stores would never exercise the driver rules the real port needs.
- **A controller peripheral with a command interface** (chosen). It costs a new
  peripheral and two drivers. In return, the emulator fault model can be the same
  as the host one, and the firmware already has the shape of a real flash driver
  (command, status, stop at the first failure) for the hardware port.

## What the host-side tests establish

- Both drivers follow ICD-002 against software models of the controller that
  were written from the ICD and not from the drivers' constants:
  `firmware/bl2_rust/tests/flash_ctrl.rs` and `firmware/app_c/test/test_flash_ctrl.c`.
  The Rust tests run with `make test-bl2` and the C test with `make test-flash-ctrl`.
- The models refuse bad commands without consuming byte operations, give NOR
  semantics, and produce torn bytes that match values computed by hand from the
  generator in the ICD.
- The real NV commit, run through each driver, leaves the old or the new record
  after a cut at every byte operation, clean and torn, and the store stays usable
  afterwards.
- The fault model is the same in the three host sweeps, the two controller models
  and the ICD (clean cut, torn program per bit, arbitrary byte for a torn erase,
  fixed-seed xorshift64), so results can be compared by property.

## Not shown yet

- The controller peripheral for Renode does not exist. Whether it can be a Python
  peripheral or must be a C# one depends on whether a Python peripheral can reach
  the system bus; this is not decided.
- `sim/renode/platform/cerberus.repl.in` has no controller, and the BL2 entry crate
  (`firmware/bl2_rust/entry/src/main.rs`) still uses plain memory for flash, marked
  there as a simulation shortcut. The C application
  (`firmware/app_c/rt/app_platform.c`) still writes flash by direct stores.
- No emulator scenario cuts the power, so REQ-003 is shown on the host models only.
- The same cut number does not hit the same byte at the host and in the emulator,
  because the emulated firmware also reads and verifies. Results are compared by
  property, not by cut index.

## Limitations of the model

- Commands are synchronous: no BUSY state, no timing, no erase suspend.
- A direct store into a flash window bypasses the controller. The drivers are the
  only code that may write flash, and nothing enforces that yet.
- One byte in flight, ascending order. Read disturb, retention, wear and a
  partial re-program of a programmed byte are not modelled.
- After a cut the CPU keeps running until the firmware stops. Scenarios must use
  flows where nothing persistent, such as the RoT counter, can change after a
  storage error.
- The fault-injection registers exist only in the emulator and are driven by the
  harness, never by firmware.
- Open points: a guard against direct stores, and whether a BUSY state is worth
  adding for polling code.
