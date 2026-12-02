"""Exercise the public Store API in processes that can be killed after acknowledgment."""

import os
from pathlib import Path
import queue
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading


PROBE = sys.argv[1]


def encode(value):
    return value.hex() or "-"


class Probe:
    def __init__(self, path, *, mem=1 << 20, wal=1 << 20, l0=0,
                 target=512, bloom="on", pause="", fail="", ready=True):
        env = os.environ.copy()
        env["LSMKV_TEST_PAUSE_AT"] = pause
        env["LSMKV_TEST_FAIL_AT"] = fail
        self.process = subprocess.Popen(
            [PROBE, str(path), str(mem), str(wal), str(l0), str(target), bloom],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            encoding="utf-8", errors="replace", env=env, bufsize=1,
        )
        self.lines = queue.Queue()
        self.reader = threading.Thread(target=self.read_output, daemon=True)
        self.reader.start()
        try:
            first = self.receive()
            if ready:
                assert first == "READY", first
            else:
                assert first.startswith("ERROR "), first
                self.error = first
                assert self.process.wait(timeout=10) != 0
        except BaseException:
            self.close(kill=True)
            raise

    def read_output(self):
        for line in self.process.stdout:
            self.lines.put(line.rstrip("\r\n"))
        self.lines.put(None)

    def receive(self):
        try:
            line = self.lines.get(timeout=10)
        except queue.Empty as error:
            raise AssertionError("timed out waiting for store_probe") from error
        assert line is not None, f"store_probe closed stdout ({self.process.poll()})"
        return line

    def command(self, command, expected="OK"):
        self.process.stdin.write(command + "\n")
        self.process.stdin.flush()
        reply = self.receive()
        if expected is not None:
            assert reply == expected, (command, expected, reply)
        return reply

    def put(self, key, value):
        self.command(f"put {encode(key)} {encode(value)}")

    def delete(self, key):
        self.command(f"delete {encode(key)}")

    def get(self, key, value):
        expected = "MISSING" if value is None else "VALUE " + encode(value)
        self.command(f"get {encode(key)}", expected)

    def stats(self):
        return tuple(map(int, self.command("stats", None).split()[1:]))

    def close(self, kill=False):
        if self.process.stdin.closed:
            return
        if self.process.poll() is None and kill:
            self.process.kill()
        try:
            self.process.stdin.close()
            code = self.process.wait(timeout=10)
            if not kill and not hasattr(self, "error"):
                assert code == 0, code
        finally:
            if self.process.poll() is None:
                self.process.kill()
                self.process.wait(timeout=10)
            self.reader.join(timeout=10)
            self.process.stdout.close()

    def __enter__(self):
        return self

    def __exit__(self, exc_type, *_):
        self.close(kill=exc_type is not None)


def files(path):
    return {file.name for file in path.glob("table-*.sst")}


def level_one(path):
    manifest = (path / "MANIFEST").read_bytes()
    _, _, _, _, l0_count, l1_count = struct.unpack_from("<IIQQII", manifest)
    cursor = struct.calcsize("<IIQQII")
    ranges = []
    for index in range(l0_count + l1_count):
        table_id, first_size, last_size = struct.unpack_from("<QII", manifest, cursor)
        cursor += struct.calcsize("<QII")
        first = manifest[cursor:cursor + first_size]
        cursor += first_size
        last = manifest[cursor:cursor + last_size]
        cursor += last_size
        if index >= l0_count:
            ranges.append((table_id, first, last))
    assert cursor == len(manifest) - 4
    assert all(first <= last for _, first, last in ranges)
    assert all(left[2] < right[1] for left, right in zip(ranges, ranges[1:]))
    return ranges


def wal_recovery(path):
    with Probe(path) as store:
        store.get(b"missing", None)
        store.put(b"a", b"1")
        store.put(b"a", b"2")
        store.put(b"b", b"3")
        store.delete(b"b")
        store.delete(b"b")
        store.get(b"b", None)
        store.put(b"", b"")
        store.put(b"\xff\x00", b"\x00\xff")
        with Probe(path, ready=False):
            pass
        store.close(kill=True)
    with Probe(path) as store:
        store.get(b"a", b"2")
        store.get(b"b", None)
        store.get(b"", b"")
        store.get(b"\xff\x00", b"\x00\xff")


def wal_damage(root):
    source = root / "source"
    wal = source / "store.wal"
    with Probe(source) as store:
        store.put(b"valid", b"old")
    prefix = wal.read_bytes()
    with Probe(source) as store:
        store.put(b"other", b"longer value")
    full = wal.read_bytes()
    suffix = full[len(prefix):]
    for cut in (1, 27, 28, 29, len(suffix) - 3, len(suffix) - 1):
        path = root / f"cut-{cut}"
        path.mkdir()
        dest = path / "store.wal"
        dest.write_bytes(prefix + suffix[:cut])
        with Probe(path) as store:
            store.get(b"valid", b"old")
            store.get(b"other", None)
        assert dest.read_bytes() == prefix
        with Probe(path) as store:
            store.put(b"next", b"new")
        with Probe(path) as store:
            store.get(b"next", b"new")

    for offset in (16, len(prefix) - 1):
        path = root / f"corrupt-{offset}"
        path.mkdir()
        dest = path / "store.wal"
        damaged = bytearray(full)
        damaged[offset] ^= 0x80
        dest.write_bytes(damaged)
        with Probe(path, ready=False) as rejected:
            assert "wal" in rejected.error.lower(), rejected.error
            assert re.search(r"\b0\b", rejected.error), rejected.error
        assert dest.read_bytes() == damaged


def poisoned_handle(root):
    for operation in ("wal_append", "wal_sync"):
        path = root / operation
        with Probe(path) as store:
            store.put(b"a", b"acknowledged")
        with Probe(path, fail=operation) as store:
            injected = store.command("put 62 6e6577", None)
            assert injected.startswith("ERROR ") and operation in injected, injected
            for command in ("get 61", "delete 61"):
                assert store.command(command, None).startswith("ERROR "), command
            store.close(kill=True)
        with Probe(path) as store:
            store.get(b"a", b"acknowledged")
            value = store.command("get 62", None)
            allowed = ("MISSING", "VALUE 6e6577") if operation == "wal_sync" else ("MISSING",)
            assert value in allowed, value
            store.put(b"c", b"after failure")
        with Probe(path) as store:
            store.get(b"c", b"after failure")


def flushed_versions(path):
    with Probe(path) as store:
        store.put(b"k", b"old")
        store.put(b"still", b"from wal")
    with Probe(path) as store:
        store.get(b"still", b"from wal")
        store.command("flush")
        store.delete(b"k")
        store.command("flush")
        store.close(kill=True)
    with Probe(path) as store:
        store.get(b"k", None)
        store.get(b"still", b"from wal")
        store.put(b"k", b"")
        store.command("flush")
        store.get(b"k", b"")
    with Probe(path) as store:
        store.get(b"k", b"")
        assert len(files(path)) == 3


def automatic_flush(root):
    cases = (("memory", {"mem": 32}, (b"v" * 256,)),
             ("wal", {"wal": 128}, (b"1", b"2", b"3", b"4")))
    for name, thresholds, updates in cases:
        path = root / name
        with Probe(path, **thresholds) as store:
            for value in updates:
                store.put(b"k", value)
                assert not files(path)
            store.put(b"k", b"new")
            assert len(files(path)) == 1
            store.close(kill=True)
        assert (path / "store.wal").stat().st_size < 128
        with Probe(path, **thresholds) as store:
            store.get(b"k", b"new")


def flush_interruption(root):
    for phase in ("flush_before_manifest", "flush_after_manifest", "flush_after_wal_truncate"):
        path = root / phase
        with Probe(path) as store:
            store.put(b"k", b"old")
            store.command("flush")
        (path / "table-unrelated.sst").write_bytes(b"unmanaged")
        (path / "table-123.sst.tmp").write_bytes(b"temporary")
        with Probe(path, pause=phase) as store:
            store.delete(b"k")
            store.put(b"x", b"new")
            store.command("flush", "PAUSED " + phase)
            store.close(kill=True)
        wal_has_records = (path / "store.wal").stat().st_size > 0
        assert wal_has_records == (phase != "flush_after_wal_truncate"), phase
        with Probe(path) as store:
            store.get(b"k", None)
            store.get(b"x", b"new")
            assert store.stats()[0] == (1 if phase == "flush_before_manifest" else 2)
            store.put(b"k", b"")
            store.command("flush")
        with Probe(path) as store:
            store.get(b"k", b"")
            store.get(b"x", b"new")
        assert (path / "table-unrelated.sst").read_bytes() == b"unmanaged"
        assert not (path / "table-123.sst.tmp").exists()

    path = root / "first-flush"
    phase = "flush_before_manifest"
    with Probe(path, pause=phase) as store:
        store.put(b"k", b"wal only")
        store.command("flush", "PAUSED " + phase)
        assert len(files(path)) == 1
        store.close(kill=True)
    with Probe(path) as store:
        assert not files(path)
        store.get(b"k", b"wal only")
        store.command("flush")
        assert len(files(path)) == 1


def manifest_damage(path):
    with Probe(path) as store:
        store.put(b"a", b"1")
        store.command("flush")
    manifest = path / "MANIFEST"
    saved = manifest.read_bytes()
    manifest.unlink()
    with Probe(path, ready=False):
        pass
    manifest.write_bytes(bytes([saved[0] ^ 0x80]) + saved[1:])
    with Probe(path, ready=False):
        pass
    manifest.write_bytes(saved)
    (path / next(iter(files(path)))).unlink()
    with Probe(path, ready=False):
        pass


def compact_interruption(root):
    baseline = root / "baseline"
    with Probe(baseline) as store:
        store.put(b"a", b"old")
        store.put(b"z", b"kept")
        store.command("flush")
        store.command("compact")
        store.delete(b"a")
        store.put(b"b", b"new")
        store.command("flush")
        store.put(b"b", b"newest")
        store.command("flush")
        before = store.stats()[:2]
        assert before[0] == 2 and before[1] > 0, before
    for phase in ("compaction_before_manifest", "compaction_after_manifest"):
        path = root / phase
        shutil.copytree(baseline, path)
        with Probe(path, pause=phase) as store:
            store.command("compact", "PAUSED " + phase)
            store.close(kill=True)
        with Probe(path) as store:
            if phase == "compaction_before_manifest":
                assert store.stats()[:2] == before
            else:
                assert store.stats()[0] == 0
            store.get(b"a", None)
            store.get(b"b", b"newest")
            store.get(b"z", b"kept")
            store.command("compact")
            assert store.stats()[0] == 0
            assert len(files(path)) == store.stats()[1]
            store.put(b"a", b"")
            store.command("flush")
            store.command("compact")
        with Probe(path) as store:
            store.get(b"a", b"")
            store.get(b"b", b"newest")
            store.get(b"z", b"kept")


def empty_compaction(path):
    with Probe(path) as store:
        store.put(b"k", b"old")
        store.command("flush")
        store.command("compact")
        store.delete(b"k")
        store.command("flush")
        store.command("compact")
        assert store.stats()[:2] == (0, 0)
        assert not files(path)
    with Probe(path) as store:
        store.get(b"k", None)
        store.put(b"k", b"new")
        store.command("flush")
        store.command("compact")
    with Probe(path) as store:
        store.get(b"k", b"new")


def disjoint_compaction(path):
    with Probe(path, target=128) as store:
        for key in (b"a", b"m", b"z"):
            store.put(key, key * 128)
        store.command("flush")
        store.command("compact")
        initial = level_one(path)
        assert [(first, last) for _, first, last in initial] == [
            (b"a", b"a"), (b"m", b"m"), (b"z", b"z"),
        ]
        store.put(b"m", b"new")
        store.command("flush")
        store.command("compact")
        replaced = level_one(path)
        assert replaced[0] == initial[0]
        assert replaced[2] == initial[2]
        assert replaced[1][0] != initial[1][0]
    with Probe(path) as store:
        store.get(b"a", b"a" * 128)
        store.get(b"m", b"new")
        store.get(b"z", b"z" * 128)


def bloom_comparison(root):
    path = root / "filtered"
    with Probe(path) as store:
        for key in range(0, 512, 2):
            store.put(key.to_bytes(2, "big"), b"a" * 32)
        store.command("flush")
    missing = [key.to_bytes(2, "big") for key in range(1, 511, 2)]
    with Probe(path, bloom="off") as store:
        for key in missing:
            store.get(key, None)
        assert store.stats()[2:6] == (0, 0, 0, len(missing))
    with Probe(path) as store:
        for key in missing:
            store.get(key, None)
        _, _, probes, negatives, false_positives, reads, _ = store.stats()
        assert probes == len(missing)
        assert negatives + false_positives == probes
        assert reads == false_positives
        assert negatives > probes * 0.9
        for key in range(0, 512, 2):
            store.get(key.to_bytes(2, "big"), b"a" * 32)
    corrupt = root / "corrupt-bloom"
    shutil.copytree(path, corrupt)
    table = corrupt / next(iter(files(corrupt)))
    damaged = bytearray(table.read_bytes())
    bloom_offset, bloom_size = struct.unpack_from("<QQ", damaged, len(damaged) - 20)
    assert bloom_size > 0
    damaged[bloom_offset] ^= 0x80
    table.write_bytes(damaged)
    with Probe(corrupt) as store:
        store.get(b"\x00\x00", b"a" * 32)
        store.get(b"\x00\x01", None)
        assert store.stats()[2:] == (0, 0, 0, 2, 1)
    legacy = root / "legacy"
    with Probe(legacy, bloom="legacy") as store:
        store.put(b"a", b"old")
        store.put(b"z", b"old")
        store.command("flush")
    with Probe(legacy) as store:
        store.get(b"a", b"old")
        store.get(b"b", None)
        assert store.stats()[2:6] == (0, 0, 0, 2)
        store.delete(b"a")
        store.command("flush")
    with Probe(legacy) as store:
        store.get(b"a", None)
        store.get(b"z", b"old")


def reference_model(path):
    randomizer = random.Random(20261202)
    keys = [b""] + [bytes((key, 0, 255)) for key in range(64)]
    expected = {}
    for _ in range(8):
        with Probe(path, mem=320, wal=1024, l0=3, target=300) as store:
            for _ in range(140):
                key = randomizer.choice(keys)
                operation = randomizer.randrange(100)
                if operation < 15:
                    size = randomizer.randrange(36)
                    value = bytes(randomizer.randrange(256) for _ in range(size))
                    store.put(key, value)
                    expected[key] = value
                elif operation < 20:
                    store.delete(key)
                    expected.pop(key, None)
                else:
                    store.get(key, expected.get(key))
            for key in keys:
                store.get(key, expected.get(key))
            store.close(kill=True)
    with Probe(path) as store:
        for key in keys:
            store.get(key, expected.get(key))
        assert store.stats()[1] > 1
        level_one(path)


if __name__ == "__main__":
    scenarios = (wal_recovery, wal_damage, poisoned_handle, flushed_versions,
                 automatic_flush, flush_interruption, manifest_damage,
                 compact_interruption, empty_compaction, disjoint_compaction, bloom_comparison,
                 reference_model)
    for scenario in scenarios:
        with tempfile.TemporaryDirectory(prefix="lsmkv-") as temporary:
            print(scenario.__name__, flush=True)
            scenario(Path(temporary) / "db")
