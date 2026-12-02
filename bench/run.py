"""Run repeatable Release benchmarks and save CSV, comparisons, and environment."""

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import tempfile
from datetime import datetime, timezone
from pathlib import Path

from summarize import summarize


ROOT = Path(__file__).resolve().parents[1]


def optional_command(command):
    try:
        result = subprocess.run(
            command, capture_output=True, text=True, check=True, timeout=15, errors="replace"
        )
        return result.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return None


def source_digest():
    files = [ROOT / "CMakeLists.txt"]
    for directory in ("include", "src", "bench"):
        files.extend(path for path in (ROOT / directory).rglob("*")
                     if path.suffix in (".cpp", ".hpp", ".py") or path.name == "CMakeLists.txt")
    digest = hashlib.sha256()
    for path in sorted(files):
        digest.update(path.relative_to(ROOT).as_posix().encode("utf-8") + b"\0")
        digest.update(path.read_bytes() + b"\0")
    return digest.hexdigest()


def windows_volume_info(path):
    import ctypes
    from ctypes import wintypes
    import winreg

    class MemoryStatus(ctypes.Structure):
        _fields_ = [("length", wintypes.DWORD), ("load", wintypes.DWORD)] + [
            (field, ctypes.c_uint64) for field in
            ("total_physical", "available_physical", "total_pagefile", "available_pagefile",
             "total_virtual", "available_virtual", "available_extended_virtual")
        ]

    kernel = ctypes.WinDLL("kernel32")
    memory = MemoryStatus()
    memory.length = ctypes.sizeof(memory)
    filesystem = ctypes.create_unicode_buffer(64)
    volume_root = ctypes.c_wchar_p(path.anchor)
    volume_ok = kernel.GetVolumeInformationW(
        volume_root, None, 0, None, None, None, filesystem, len(filesystem)
    )
    info = {
        "memory_bytes": memory.total_physical if kernel.GlobalMemoryStatusEx(ctypes.byref(memory)) else None,
        "filesystem": filesystem.value if volume_ok else None,
        "drive_type": {2: "removable", 3: "fixed", 4: "remote", 5: "optical", 6: "ramdisk"}.get(
            kernel.GetDriveTypeW(volume_root)
        ),
    }
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
            info["cpu_model"] = winreg.QueryValueEx(key, "ProcessorNameString")[0].strip()
    except OSError:
        pass
    return info


def system_info(path):
    info = {"os": platform.platform(), "architecture": platform.machine(),
            "cpu": platform.processor(), "logical_cpus": os.cpu_count(),
            "workspace_volume_bytes": shutil.disk_usage(path).total}
    if platform.system() == "Windows":
        info.update(windows_volume_info(path))
        # Feed the volume letter as data through the environment.
        os.environ["LSMKV_BENCH_DRIVE"] = path.drive.rstrip(":")
        info["hardware"] = optional_command([
            "powershell", "-NoProfile", "-Command",
            "$hardware = [ordered]@{}; "
            "$hardware.memory_bytes = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory; "
            "$hardware.cpu = (Get-CimInstance Win32_Processor).Name; "
            "$hardware.volume = Get-Volume -DriveLetter $env:LSMKV_BENCH_DRIVE | "
            "Select-Object DriveLetter,FileSystem,DriveType,Size; "
            "$hardware.disk = Get-Partition -DriveLetter $env:LSMKV_BENCH_DRIVE | Get-Disk | "
            "Select-Object FriendlyName,BusType,Size; "
            "$hardware | ConvertTo-Json -Depth 4 -Compress",
        ])
        if info["hardware"]:
            try:
                info["hardware"] = json.loads(info["hardware"])
            except ValueError:
                pass
    else:
        info["cpu_details"] = optional_command(["lscpu"])
        info["memory"] = optional_command(["free", "-b"])
        info["filesystem"] = optional_command(["findmnt", "-J", "-T", str(path)])
        info["devices"] = optional_command(["lsblk", "-J", "-o", "NAME,TYPE,MODEL,TRAN,ROTA,SIZE"])
    return info


def build_info(executable):
    cmake_fields = {"CMAKE_BUILD_TYPE", "CMAKE_CONFIGURATION_TYPES", "CMAKE_CXX_COMPILER",
                    "CMAKE_CXX_FLAGS", "CMAKE_CXX_FLAGS_RELEASE", "CMAKE_GENERATOR"}
    for directory in executable.parents:
        cache = directory / "CMakeCache.txt"
        if cache.is_file():
            entries = {}
            for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
                name, _, entry = line.partition(":")
                if name in cmake_fields:
                    entries[name] = entry.partition("=")[2]
            return entries
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path, help="path to the Release lsm_bench")
    parser.add_argument("--output", required=True, type=Path, help="new directory for benchmark results")
    parser.add_argument("--keys", type=int, default=100_000)
    parser.add_argument("--operations", type=int, default=100_000)
    parser.add_argument("--repetitions", type=int, default=5)
    parser.add_argument("--memtable-bytes", type=int, default=1024**2)
    parser.add_argument("--commit", help="source revision label")
    args = parser.parse_args()
    if not args.exe.is_file():
        parser.error("--exe must be an existing benchmark executable")
    if not 2 <= args.keys <= 100_000_000 or not 20 <= args.operations <= 100_000_000:
        parser.error("--keys must be in [2, 100000000] and --operations in [20, 100000000]")
    if args.repetitions < 1 or args.memtable_bytes < 1:
        parser.error("--repetitions and --memtable-bytes must be positive")

    output = args.output.resolve()
    output.mkdir(parents=True)
    executable = args.exe.resolve()
    environment = system_info(output)
    environment.update({
        "commit": args.commit or optional_command(["git", "-C", str(ROOT), "rev-parse", "HEAD"]),
        "source_sha256": source_digest(),
        "executable_sha256": hashlib.sha256(executable.read_bytes()).hexdigest(),
        "cmake": build_info(executable),
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "keys": args.keys, "operations": args.operations, "repetitions": args.repetitions,
        "memtable_bytes": args.memtable_bytes,
    })
    (output / "environment.json").write_text(json.dumps(environment, indent=2) + "\n", encoding="utf-8")
    raw = output / "raw.csv"
    for repetition in range(1, args.repetitions + 1):
        with tempfile.TemporaryDirectory(prefix="lsm-bench-", dir=output) as scratch:
            command = [str(executable), str(Path(scratch) / "work"), str(repetition),
                       str(args.keys), str(args.operations), str(args.memtable_bytes)]
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise RuntimeError(
                    f"benchmark repetition {repetition} exited with {result.returncode}: "
                    f"{result.stderr.strip()}"
                )
        lines = result.stdout.splitlines()
        if not lines or not lines[0].startswith("experiment,variant,repetition,"):
            raise RuntimeError("benchmark returned invalid CSV")
        with raw.open("a", encoding="utf-8", newline="") as destination:
            destination.write("\n".join(lines if repetition == 1 else lines[1:]) + "\n")
        print(f"Completed repetition {repetition}/{args.repetitions}", flush=True)
    (output / "summary.md").write_text(summarize(raw), encoding="utf-8")


if __name__ == "__main__":
    main()
