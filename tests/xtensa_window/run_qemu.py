#!/usr/bin/env python3
"""Build the Xtensa window test and run it under Espressif's QEMU.

Usage: run_qemu.py esp32|esp32s3|esp32_psram [--skip-build]

Needs an ESP-IDF environment (idf.py, esptool.py) and qemu-system-xtensa
(python $IDF_PATH/tools/idf_tools.py install qemu-xtensa). Exits 0 only when
the firmware prints XTENSA_WINDOW_PASS after every line its configuration
requires: the window it built, and for esp32_psram the check with the output
in PSRAM. Without them a PASS could come from the C window checked against
itself, or from a PSRAM run whose PSRAM settings were lost.

QEMU does not emulate the PSRAM bug of ESP32s before revision 3, so for
esp32_psram the script also disassembles the firmware and fails unless a MEMW
follows every store in the window.
"""

import os
import shutil
import subprocess
import sys
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
TIMEOUT_S = 600

WINDOW_ASM = "window: Xtensa assembly"
KERNEL_IN_PSRAM = "kernel vs C, output in PSRAM:"
WINDOW_SYMBOL = "mmp3_pvmp3_polyphase_filter_window"

# name: (IDF target, sdkconfig defaults, QEMU machine, lines that must appear)
# A required line ending in ":" must start an output line; any other must be
# the whole line.
CONFIGS = {
    "esp32": ("esp32", ["sdkconfig.defaults"], "esp32", [WINDOW_ASM]),
    "esp32s3": ("esp32s3", ["sdkconfig.defaults"], "esp32s3", [WINDOW_ASM]),
    "esp32_psram": ("esp32", ["sdkconfig.defaults", "psram.defaults"], "esp32",
                    [WINDOW_ASM, KERNEL_IN_PSRAM]),
}


def matches(line: str, required: str) -> bool:
    return line.startswith(required) if required.endswith(":") else line == required


def stores_fenced(elf: Path) -> bool:
    """Whether a MEMW directly follows every store in the window of an ESP32 build."""
    listing = subprocess.run(
        ["xtensa-esp32-elf-objdump", "-d", f"--disassemble={WINDOW_SYMBOL}", str(elf)],
        check=True, capture_output=True, text=True,
    ).stdout
    # Instruction lines are "address:<tab>bytes<tab>mnemonic<tab>operands"
    ops = [f[2].strip() for f in (line.split("\t") for line in listing.splitlines())
           if len(f) > 2]
    stores = [i for i, op in enumerate(ops) if op.startswith(("s32i", "s16i", "s8i"))]
    unfenced = [i for i in stores if ops[i + 1:i + 2] != ["memw"]]
    print(f"window: {len(stores)} stores, {len(unfenced)} without a MEMW")
    return bool(stores) and not unfenced


def main() -> int:
    if len(sys.argv) < 2 or sys.argv[1] not in CONFIGS:
        print(__doc__)
        return 2
    name = sys.argv[1]
    target, defaults, machine, required = CONFIGS[name]
    build = HERE / "build" / name

    if "--skip-build" not in sys.argv:
        subprocess.run(
            [
                "idf.py",
                "-B", str(build),
                f"-DSDKCONFIG={build / 'sdkconfig'}",
                f"-DSDKCONFIG_DEFAULTS={';'.join(str(HERE / d) for d in defaults)}",
                "set-target", target, "build",
            ],
            cwd=HERE,
            check=True,
        )
    if name == "esp32_psram" and not stores_fenced(build / "xtensa_window_test.elf"):
        print(f"{name}: FAIL")
        return 1
    subprocess.run(
        ["esptool.py", "--chip", target, "merge_bin", "--fill-flash-size", "4MB",
         "-o", "qemu_flash.bin", "@flash_args"],
        cwd=build,
        check=True,
        stdout=subprocess.DEVNULL,
    )

    qemu = shutil.which("qemu-system-xtensa")
    if qemu is None:
        print("qemu-system-xtensa not found; install it with idf_tools.py install qemu-xtensa")
        return 2
    cmd = [qemu, "-nographic", "-machine", machine,
           "-drive", f"file={build / 'qemu_flash.bin'},if=mtd,format=raw"]
    if name.endswith("_psram"):
        cmd += ["-m", "4M"]  # Espressif's QEMU emulates PSRAM of this size

    result = 1
    missing = list(required)
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, errors="replace")

    # Kills QEMU at the deadline whatever its output is doing; a guest that
    # hangs silently or mid-line would otherwise block the read loop for good.
    # The kill closes stdout, which ends the loop.
    timed_out = threading.Event()

    def on_timeout() -> None:
        timed_out.set()
        proc.kill()

    timer = threading.Timer(TIMEOUT_S, on_timeout)
    timer.start()
    try:
        assert proc.stdout is not None
        os.set_blocking(proc.stdout.fileno(), True)
        for line in proc.stdout:
            line = line.rstrip()
            print(line, flush=True)
            missing = [r for r in missing if not matches(line, r)]
            if "XTENSA_WINDOW_PASS" in line:
                result = 0 if not missing else 1
                break
            if any(s in line for s in ("XTENSA_WINDOW_FAIL", "Guru Meditation", "abort()",
                                       "assert failed:", "CPU halted.")):
                break
    finally:
        timer.cancel()
        proc.kill()
        proc.wait()
    if timed_out.is_set():
        print(f"timed out after {TIMEOUT_S} s")
        result = 1
    for r in missing:
        print(f"missing required line: {r}")
    print(f"{name}: {'PASS' if result == 0 else 'FAIL'}")
    return result


if __name__ == "__main__":
    sys.exit(main())
