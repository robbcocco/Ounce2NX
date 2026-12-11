import collections
import concurrent.futures as cf
import contextlib
import io
import os
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tools/shaders"), str(ROOT / "tools/engine")]
import o2n_engine as engine
import o2n_shextract as sx


def bnsh(*stages, copy=0, compute=False):
    """A BNSH program with synthetic NVN2 stages, specified as (slot, ID)."""
    data = bytearray(0x110 + 0x20 * len(stages))
    data[:8] = sx.BNSH_MAGIC
    data[0x60:0x64] = b"grsc"
    struct.pack_into("<IQ", data, 0x7c, 1, 0x90)
    struct.pack_into("<Q", data, 0xa0, 0xd0)
    for i, (slot, number) in enumerate(stages):
        code = struct.pack("<II", (slot + 1) << 10, number)
        ctl = bytearray(0x58)
        ctl[:8] = sx.CTL_MAGIC + b"\xc9\0\0\0"
        struct.pack_into("<I", ctl, 0x44, len(code))
        ctl[0x56] = 5 if compute else 0
        ctl[-1] = copy  # Different payloads with the same shader key.
        record = 0x110 + 0x20 * i
        struct.pack_into("<Q", data, 0xd8 + 8 * slot, record)
        struct.pack_into("<QQII", data, record + 8, len(data), len(data) + len(ctl), len(code), len(ctl))
        data.extend(ctl + code)
    return bytes(data)


def nso(data):
    header = bytearray(0x100)
    header[:4] = b"NSO0"
    struct.pack_into("<III", header, 0x10, len(header), 0, len(data))
    struct.pack_into("<I", header, 0x60, len(data))
    return header + data


def cra_fixture(*members):
    nro = bytearray(0x200)
    nro[0x10:0x14] = b"NRO0"
    struct.pack_into("<I", nro, 0x24, 0x100)
    # The two adrp/add pairs locate the file table and checksums.
    struct.pack_into("<6I", nro, 0x40, 0x90000000, 0x91040000, 0x52800240,
                     0x78e0d800, 0x1b000000, 0x52800080)
    struct.pack_into("<4I", nro, 0x60, 0x90000000, 0x91060000, 0xd28e6aa0, 0xf2aaaca0)
    archive = bytearray(sx.o2n_cra.MAGIC + bytes(12))
    for i, raw in enumerate(members):
        name = chr(ord("a") + i)
        plain = raw + bytes(-len(raw) % 16)
        offset = len(archive)
        archive.extend(sx.o2n_cra.scramble(name, plain))
        word = sx.o2n_cra.sum_word(name)
        checksum = sum(struct.unpack_from("<Q", plain, pos + word * 8)[0]
                       for pos in range(0, len(plain), 16)) & ((1 << 64) - 1)
        record = 0x104 + i * 18
        struct.pack_into("<HBBI", nro, record, 0, 0, 0xff, len(raw) ^ 0xff00ff00)
        nro[record + 8:record + 13] = (offset ^ 0xff00ff00ff).to_bytes(5, "little")
        nro[record + 13] = (i - ord(name)) & 0x7f
        struct.pack_into("<I", nro, 0x180 + i * 4, (checksum ^ (checksum >> 32)) & 0xffffffff)
    return archive, nro


def contents(out):
    shaders = {}
    for row in (out / "shaders.tsv").read_text().splitlines()[1:]:
        key, stage, part, offset, control, code, source = row.split("\t")
        with (out / "parts" / part).open("rb") as f:
            f.seek(int(offset))
            shaders[key] = stage, source, f.read(int(control) + int(code))
    return shaders, (out / "programs.tsv").read_bytes(), (out / "summary.txt").read_bytes()


class LooseExtractionTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.exefs = self.root / "exefs"
        self.romfs = self.root / "romfs"
        self.exefs.mkdir()
        self.romfs.mkdir()
        (self.exefs / "main").write_bytes(nso(b""))

    def extract(self, name, *options, **settings):
        out = self.root / name
        args = ["extract", "-j", "2", *options, str(self.exefs), str(self.romfs), str(out)]
        stderr = io.StringIO()
        with mock.patch.object(sys, "argv", args), mock.patch.multiple(sx, **settings), \
                mock.patch.object(sx.cf, "ProcessPoolExecutor", cf.ThreadPoolExecutor), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            sx.main()
        return contents(out), stderr.getvalue()

    def test_scandir_collects_sorted_paths_and_sizes_without_opening_small_files(self):
        (self.romfs / "nested").mkdir()
        (self.romfs / "nested" / "data").write_bytes(b"nested")
        (self.romfs / "a").write_bytes(b"")
        (self.romfs / "z").write_bytes(b"tail")
        with mock.patch("builtins.open", side_effect=AssertionError("discovery opened a loose file")), \
                mock.patch.object(os.path, "getsize", side_effect=AssertionError("extra size lookup")):
            files = sx.romfs_files(str(self.romfs))
            jobs = list(sx.romfs_jobs(files, (), collections.Counter()))
        self.assertEqual([(label, size) for _, label, size in files],
                         [("/a", 0), ("/nested" + os.sep + "data", 6), ("/z", 4)])
        self.assertEqual([job.path for job in jobs], [path for path, _, _ in files])
        self.assertTrue(all(job.batch for job in jobs))

    def test_task_batches_respect_both_limits(self):
        main = sx.ScanJob("main", "main", 0, 0)
        archive = sx.ScanJob("archive", "/archive", 1, 1)
        for size, count, expected in ((1, 513, [512, 1]), (1 << 20, 17, [16, 1])):
            with self.subTest(size=size):
                loose = [sx.ScanJob(str(i), "/" + str(i), size, i + 2, batch=True) for i in range(count)]
                first, second, *batches = sx.scan_tasks([main, archive, *loose])
                self.assertEqual((first, second), ((main,), (archive,)))
                self.assertEqual([len(group) for group in batches], expected)
                self.assertEqual([job for group in batches for job in group], loose)

    def test_submission_window_and_progress(self):
        jobs = [sx.ScanJob(str(i), str(i), 1, i) for i in range(40)]
        for workers, window in ((1, 8), (3, 12)):
            with self.subTest(workers=workers):
                pending = set()
                submitted = []
                output = io.StringIO()

                def submit(fn, group, part, nros):
                    future = cf.Future()
                    future.set_result(([], set(), 0))
                    pending.add(future)
                    submitted.extend(group)
                    self.assertLessEqual(len(pending), window)
                    return future

                def wait(futures, **kwargs):
                    self.assertEqual(set(futures), pending)
                    self.assertEqual(len(pending), min(window, len(jobs) - len(submitted) + len(pending)))
                    return {pending.pop()}, pending.copy()

                with mock.patch.object(sx.cf, "ProcessPoolExecutor") as pool, \
                        mock.patch.object(sx.cf, "wait", side_effect=wait), \
                        mock.patch.object(sx.time, "monotonic", return_value=0), \
                        contextlib.redirect_stdout(output):
                    pool.return_value.__enter__.return_value.submit.side_effect = submit
                    self.assertEqual(list(sx.scan_jobs(jobs, self.root, workers, (),
                                                       collections.Counter(), set())), [])
                self.assertEqual(submitted, jobs)
                self.assertEqual([line.split()[1] for line in output.getvalue().splitlines()],
                                 ["0/40", "1/40", "40/40"])

    def test_first_copies_programs_skips_and_conflicts_match_single_file_tasks(self):
        (self.exefs / "main").write_bytes(nso(bnsh((0, 1), copy=1)))
        module = self.root / "module.nro"
        module.write_bytes(bnsh((0, 1), (4, 2), copy=2))
        (self.romfs / "z-large").write_bytes(bnsh((0, 3), (4, 4), copy=3) + bytes(64))
        (self.romfs / "a-first").write_bytes(bnsh((0, 5), copy=4))
        (self.romfs / "b-second").write_bytes(bnsh((0, 5), copy=5))
        (self.romfs / "c-conflict").write_bytes(bnsh((0, 3), copy=6, compute=True))
        (self.romfs / "d-extra").write_bytes(bnsh((0, 1), (4, 2), copy=7))
        (self.romfs / "bad").write_bytes(sx.BNSH_MAGIC)

        batch, _ = self.extract("batch", "--nro", str(module), LOOSE_BATCH_MAX_FILES=2)
        single, _ = self.extract("single", "--nro", str(module), LOOSE_BATCH_MAX_FILES=1)
        self.assertEqual(batch, single)
        shaders, programs, summary = batch
        self.assertEqual(len(shaders), 5)
        self.assertEqual({(src.split("#", 1)[0], code[-9]) for _, src, code in shaders.values()},
                         {("main", 1), ("nro:module.nro", 2), ("/z-large", 3), ("/a-first", 4)})
        self.assertEqual(len(programs.splitlines()), 3)
        self.assertIn(b"BNSH magic without a grsc block", summary)
        self.assertIn(b"stage vs at /z-large#", summary)
        self.assertIn(b"cs at /c-conflict#", summary)

    def test_empty_batch_creates_no_part(self):
        part = self.root / "part.bin"
        jobs = []
        for i, data in enumerate((b"", b"no shaders here")):
            name = str(i)
            path = self.romfs / name
            path.write_bytes(data)
            jobs.append(sx.ScanJob(str(path), "/" + name, len(data), i + 1, batch=True))
        self.assertEqual(sx.scan_task(tuple(jobs), part, ()), ([], set(), 0))
        self.assertFalse(part.exists())

    def test_small_cra_matches_split_archive_and_linkdata_excludes_index(self):
        shared, member = bnsh((0, 1), copy=1), bnsh((0, 2), copy=2)
        archive, nro = cra_fixture(shared, member)
        mod = self.root / "table.nro"
        mod.write_bytes(nro)
        (self.romfs / "archive").write_bytes(archive)
        (self.romfs / "loose").write_bytes(bnsh((0, 1), copy=3) + bytes(16))
        link = bnsh((0, 3), copy=4)
        (self.romfs / "DATA1.bin").write_bytes(link)
        (self.romfs / "DATA0.bin").write_bytes(struct.pack("<4Q", 0, len(link), len(link), 0))
        files = sx.romfs_files(str(self.romfs))
        jobs = list(sx.romfs_jobs(files, (), collections.Counter()))
        self.assertEqual({job.label: job.batch for job in jobs},
                         {"/archive": True, "/loose": True, "/DATA1.bin": False})

        batch, _ = self.extract("batch", "--nro", str(mod), LOOSE_FILE_BYTES=sx.LOOSE_FILE_BYTES)
        split, _ = self.extract("split", "--nro", str(mod), LOOSE_FILE_BYTES=1)
        self.assertEqual(batch, split)
        self.assertEqual({(src.split("#BNSH", 1)[0], code[-9]) for _, src, code in batch[0].values()},
                         {("/loose", 3), ("/archive#b", 2), ("/DATA1.bin#0", 4)})
        missing, warning = self.extract("missing", LOOSE_FILE_BYTES=sx.LOOSE_FILE_BYTES)
        self.assertEqual(len(missing[0]), 2)
        self.assertIn(sx.CRA_NO_MODULE.encode(), missing[2])
        self.assertIn("no module holds its file table", warning)

    def test_engine_logs_shader_counts_alongside_progress(self):
        line = "o2n_shextract: 512/1024 files, 10 shader copies found"
        process = SimpleNamespace(stdout=io.StringIO(line + "\n"), wait=lambda: 0)
        with mock.patch.object(engine, "write_job"), \
                mock.patch.object(engine.subprocess, "Popen", return_value=process), \
                mock.patch.object(engine, "emit") as emit:
            engine.run_tool(self.root, "extract", ["extract"])
        self.assertEqual(emit.call_args_list[1:], [
            mock.call("progress", task="extract", done=512, total=1024, unit="files",
                      text="Part 1 of 3, finding the shaders"),
            mock.call("log", level="info", text=line),
        ])


if __name__ == "__main__":
    unittest.main()
