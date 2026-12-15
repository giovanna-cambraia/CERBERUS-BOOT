#!/usr/bin/env python3
"""Throwaway probe: what does `request` look like inside a Renode Python
peripheral on the installed Renode?

  python3 scripts/probe_request_api.py [--renode renode]

Builds two peripherals (initable false and true) in build/probe_request/,
reads and writes each once from the monitor, and prints the log lines that
matter. Nothing here is part of the project's checks.
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "probe_request"

# IronPython 2 syntax, as Renode runs it.
SCRIPT = """\
vals = []
for n in ["IsInit", "IsRead", "IsWrite", "Type", "RequestType", "Offset", "Value", "Length", "Absolute"]:
    try:
        vals.append("%s=%s" % (n, getattr(request, n)))
    except Exception:
        vals.append("%s=MISSING" % n)
names = sorted([a for a in dir(request) if not a.startswith("_")])
self.WarningLog("PROBE @LABEL@ " + " ".join(vals) + " | dir: " + ",".join(names))
try:
    request.value = 0
except Exception:
    pass
"""

REPL = """\
plain: Python.PythonPeripheral @ sysbus 0x70000000
    size: 0x1000
    initable: false
    filename: "{plain}"

withinit: Python.PythonPeripheral @ sysbus 0x70001000
    size: 0x1000
    initable: true
    filename: "{withinit}"
"""

RESC = """\
mach create "probe"
machine LoadPlatformDescription @{repl}
sysbus ReadDoubleWord 0x70000000
sysbus WriteDoubleWord 0x70000004 0x1
sysbus ReadByte 0x70000008
sysbus WriteByte 0x70000009 0x2
sysbus ReadWord 0x7000000A
sysbus WriteWord 0x7000000C 0x3
sysbus ReadDoubleWord 0x70001000
sysbus WriteDoubleWord 0x70001004 0x1
quit
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--renode", default="renode")
    args = ap.parse_args()

    OUT.mkdir(parents=True, exist_ok=True)
    plain, withinit = OUT / "plain.py", OUT / "withinit.py"
    plain.write_text(SCRIPT.replace("@LABEL@", "plain"))
    withinit.write_text(SCRIPT.replace("@LABEL@", "withinit"))
    repl, resc = OUT / "probe.repl", OUT / "probe.resc"
    repl.write_text(REPL.format(plain=plain, withinit=withinit))
    resc.write_text(RESC.format(repl=repl))

    version = subprocess.run([args.renode, "--version"], capture_output=True, text=True)
    print("renode --version:", (version.stdout or version.stderr).strip())

    log = OUT / "renode.log"
    with open(log, "w") as lf:
        try:
            r = subprocess.run(
                [args.renode, "--disable-xwt", "--console", "--plain", str(resc)],
                stdout=lf, stderr=subprocess.STDOUT, timeout=120)
            print("renode exit code:", r.returncode)
        except subprocess.TimeoutExpired:
            print("renode timed out after 120 s")

    print(f"full log: {log}")
    print("--- lines that matter ---")
    for line in log.read_text(errors="replace").splitlines():
        if "PROBE" in line or "rror" in line or "xception" in line:
            print(line.strip()[:400])
    return 0


sys.exit(main())
