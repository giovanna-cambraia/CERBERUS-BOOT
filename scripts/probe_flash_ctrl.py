#!/usr/bin/env python3
"""Probe: can a Renode Python peripheral write to the bus (flash windows)?

  python3 scripts/probe_flash_ctrl.py [--renode renode] [--timeout 120]

Builds the CERBERUS platform plus a probe peripheral at 0x5000_0000, then:
  1. the monitor writes 1 to the probe: it tries to get the system bus and to
     write and read bytes in flash slot B (single bytes, a word, a 16-byte
     block, and 4096 bytes both ways, timed);
  2. a tiny RV32 program stores 2 to the probe: the peripheral then writes one
     byte to flash from inside a CPU-initiated bus access (reentrancy check).
Results: build/probe_flash/probe.log (written by the peripheral) and the
values read back by the monitor (build/probe_flash/renode.out).
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "probe_flash"

DUMMY_ROT = """\
if request.isRead:
    request.value = 0
"""

PROBE = r'''
LOG = r"@LOG@"

def log(msg):
    f = open(LOG, "a")
    f.write(str(msg) + "\n")
    f.close()

def attempt(name, fn):
    try:
        r = fn()
        log("[ok]   %s -> %s" % (name, (r,)))
        return r
    except Exception as e:
        log("[FAIL] %s: %s: %s" % (name, type(e).__name__, e))
        return None

def get_bus():
    if state["bus"] is not None:
        return state["bus"]
    bus = None
    m = attempt("self.Machine", lambda: self.Machine)
    if m is not None:
        bus = attempt("self.Machine.SystemBus", lambda: m.SystemBus)
    if bus is None:
        def via_manager():
            from Antmicro.Renode.Core import EmulationManager
            emu = EmulationManager.Instance.CurrentEmulation
            return list(emu.Machines)[0].SystemBus
        bus = attempt("EmulationManager...Machines[0].SystemBus", via_manager)
    state["bus"] = bus
    return bus

if request.isInit:
    state = {"bus": None}
    log("init: script loaded")
elif request.isWrite and request.offset == 0:
    bus = get_bus()
    if bus is None:
        log("no way to reach the bus found")
    elif request.value == 1:
        log("--- monitor-triggered experiments")
        attempt("bus type", lambda: bus.GetType().FullName)
        attempt("WriteByte 0x40100000 = 0x5A", lambda: bus.WriteByte(0x40100000, 0x5A))
        attempt("ReadByte 0x40100000", lambda: hex(bus.ReadByte(0x40100000)))
        attempt("WriteDoubleWord 0x40100004 = 0xDEADBEEF",
                lambda: bus.WriteDoubleWord(0x40100004, 0xDEADBEEF))
        attempt("ReadDoubleWord 0x40100004", lambda: hex(bus.ReadDoubleWord(0x40100004)))

        def bulk16():
            import System
            data = System.Array[System.Byte]([0x11] * 16)
            bus.WriteBytes(data, 0x40100010)
            return [hex(bus.ReadByte(0x40100010 + i)) for i in range(16)]
        attempt("WriteBytes 16 x 0x11 at 0x40100010", bulk16)

        def timed_single():
            import time
            t0 = time.time()
            for i in range(4096):
                bus.WriteByte(0x40101000 + i, 0xFF)
            return "%.1f ms for 4096 WriteByte calls" % ((time.time() - t0) * 1000.0)
        attempt("4096 single-byte writes", timed_single)

        def timed_bulk():
            import System
            import time
            data = System.Array[System.Byte]([0xFF] * 4096)
            t0 = time.time()
            bus.WriteBytes(data, 0x40102000)
            return "%.1f ms for one 4096-byte WriteBytes" % ((time.time() - t0) * 1000.0)
        attempt("one 4096-byte block write", timed_bulk)
    elif request.value == 2:
        log("--- CPU-triggered store")
        attempt("WriteByte 0x40100020 = 0x7E (from inside a CPU bus access)",
                lambda: bus.WriteByte(0x40100020, 0x7E))
elif request.isRead:
    request.value = 0
'''

LINK = """
probe_ctrl: Python.PythonPeripheral @ sysbus 0x50000000
    size: 0x1000
    initable: true
    filename: "@PROBE@"
"""

# RV32: lui t0,0x50000 ; addi t1,x0,2 ; sw t1,0(t0) ; wfi ; j -4
CPU_PROGRAM = [0x500002B7, 0x00200313, 0x0062A023, 0x10500073, 0xFFDFF06F]

READS = [
    ("flash B+0x00 (single byte, expect 0x5A)", "ReadByte", 0x40100000),
    ("flash B+0x04 (word, expect 0xDEADBEEF)", "ReadDoubleWord", 0x40100004),
    ("flash B+0x10 (block, expect 0x11)", "ReadByte", 0x40100010),
    ("flash B+0x1000 (after 4096 single writes, expect 0xFF)", "ReadByte", 0x40101FFF),
    ("flash B+0x2000 (after block write, expect 0xFF)", "ReadByte", 0x40102FFF),
    ("flash B+0x20 before the CPU runs (expect 0xFF)", "ReadByte", 0x40100020),
    ("flash B+0x20 after the CPU store (expect 0x7E)", "ReadByte", 0x40100020),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--renode", default="renode")
    ap.add_argument("--timeout", type=int, default=120)
    args = ap.parse_args()

    OUT.mkdir(parents=True, exist_ok=True)
    log = OUT / "probe.log"
    log.unlink(missing_ok=True)

    (OUT / "dummy_rot.py").write_text(DUMMY_ROT)
    (OUT / "probe_ctrl.py").write_text(PROBE.replace("@LOG@", str(log)))
    template = (ROOT / "sim/renode/platform/cerberus.repl.in").read_text()
    repl = OUT / "probe.repl"
    repl.write_text(
        template.replace("@ROT_SCRIPT@", str(OUT / "dummy_rot.py"))
        + LINK.replace("@PROBE@", str(OUT / "probe_ctrl.py")))

    lines = [
        "using sysbus",
        'mach create "probe"',
        f"machine LoadPlatformDescription @{repl}",
        "cpu PerformanceInMips 100",
        "sysbus WriteDoubleWord 0x50000000 1",
    ]
    for label, cmd, addr in READS[:5]:
        lines.append(f"sysbus {cmd} 0x{addr:08X}")
    lines.append(f"sysbus {READS[5][1]} 0x{READS[5][2]:08X}")
    for i, word in enumerate(CPU_PROGRAM):
        lines.append(f"sysbus WriteDoubleWord 0x{0x10000 + 4 * i:08X} 0x{word:08X}")
    lines += [
        "cpu PC 0x10000",
        'emulation RunFor "1"',
        f"sysbus {READS[6][1]} 0x{READS[6][2]:08X}",
        "quit",
    ]
    (OUT / "probe.resc").write_text("\n".join(lines) + "\n")

    try:
        res = subprocess.run(
            [args.renode, "--disable-xwt", "--console", "--plain", str(OUT / "probe.resc")],
            capture_output=True, text=True, timeout=args.timeout)
    except FileNotFoundError:
        sys.exit(f"{args.renode}: not found (use --renode <path>)")
    except subprocess.TimeoutExpired:
        print(f"TIMEOUT after {args.timeout} s: Renode hung. If probe.log has the "
              f"monitor experiments but not the CPU-triggered one, the CPU-initiated "
              f"store deadlocked (reentrancy).")
        if log.exists():
            print("\n--- probe.log so far")
            print(log.read_text())
        return 1

    (OUT / "renode.out").write_text(res.stdout + res.stderr)
    values = [ln.strip() for ln in (res.stdout + res.stderr).splitlines()
              if re.fullmatch(r"\s*0x[0-9A-Fa-f]+\s*", ln)]

    print("--- peripheral log (build/probe_flash/probe.log)")
    print(log.read_text() if log.exists() else "(empty: the peripheral never ran or could not write the log)")
    print("--- values read back by the monitor")
    if len(values) == len(READS):
        for (label, _, _), v in zip(READS, values):
            print(f"  {v:>12}  {label}")
    else:
        print(f"  expected {len(READS)} values, found {len(values)}; see build/probe_flash/renode.out")
        for v in values:
            print("  ", v)
    return 0


sys.exit(main())
