import concurrent.futures as cf
import contextlib
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
SHADERS = ROOT / "tools" / "shaders"
sys.path[:0] = [str(SHADERS), str(ROOT / "tools" / "engine")]
import o2n_engine as engine
import o2n_shbuild as build
import o2n_shextract as extract


def control(code_len):
    ctl = bytearray(0xC0)
    ctl[:4] = extract.CTL_MAGIC
    ctl[4] = extract.NVN2_VERSION
    struct.pack_into("<4I", ctl, 0x38, 8, 0, 8, code_len)
    return ctl


def archive_entry(value, variant=0):
    # The varying control word is omitted from the key, but kept in the part.
    code = struct.pack("<2I", 1 << 10, value)
    ctl = control(len(code))
    ctl[0x30] = variant
    data = bytearray(4 + 0x140) + ctl + code
    data[:4] = b"_S2G"
    data[4:8] = extract.GLSLC_MAGIC
    for off, number in ((0x30, 0xC9), (0x5C, len(data) - 4), (0x64, 1)):
        struct.pack_into("<I", data, 4 + off, number)
    struct.pack_into("<3I", data, 4 + 0xA8, len(ctl) + len(code), 0x140, 0)
    struct.pack_into("<4I", data, 4 + 0xD8, 0, len(ctl), len(code), len(ctl))
    header = bytearray(0x30)
    struct.pack_into("<8sQQ", header, 0, extract.IDRK, len(header) + len(data), len(data))
    return header + data


class ShaderPerformance(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        for sub in ("glsl", "dksh", "comp", "parts"):
            (self.work / sub).mkdir()
        self.opts = SimpleNamespace(
            work=str(self.work), extract=str(self.work), rows={}, gs_masks={}, maxregs={},
            j=3, tools={"uam": "compiler"}, mem=0, timeout=3600, uam="unused",
        )

    def test_ordered_archive_ranges_keep_first_copy(self):
        exefs, romfs = self.work / "exefs", self.work / "romfs"
        exefs.mkdir()
        romfs.mkdir()
        (exefs / "main").write_bytes(b"NSO0" + bytes(0xFC))
        entries = archive_entry(0, 17) + archive_entry(1) + archive_entry(0, 42) + archive_entry(2)
        (romfs / "archive").write_bytes(extract.PDRK + struct.pack("<Q", 16) + entries)
        (romfs / "second").write_bytes(archive_entry(0, 9))
        results = []
        with patch.object(extract, "IDRK_SPLIT_MIN_BYTES", 0), patch.object(extract, "LOOSE_FILE_BYTES", 1):
            ranges = extract.idrk_ranges(romfs / "archive", len(entries) + 16, 2)
            self.assertEqual(len(ranges), 2)
            for workers in (1, 2):
                out = self.work / str(workers)
                argv = ["extract", "-j", str(workers), str(exefs), str(romfs), str(out)]
                with patch.object(sys, "argv", argv), contextlib.redirect_stdout(io.StringIO()):
                    extract.main()
                shaders = {}
                for row in (out / "shaders.tsv").read_text().splitlines()[1:]:
                    key, stage, part, offset, nctl, ncode, source = row.split("\t")
                    with (out / "parts" / part).open("rb") as f:
                        f.seek(int(offset))
                        shaders[key] = stage, source, f.read(int(nctl) + int(ncode))
                results.append((shaders, (out / "programs.tsv").read_bytes(),
                                (out / "summary.txt").read_bytes()))
            self.assertEqual(len(list((self.work / "2" / "parts").iterdir())), 3)
        self.assertEqual(*results)
        self.assertEqual(len(results[0][0]), 3)
        self.assertEqual(sorted(code[0x30] for _, _, code in results[0][0].values()), [0, 0, 17])
        self.assertNotIn(b"one key with two stages", results[0][2])

    def test_extractor_identity_and_jobs(self):
        want = engine.extractor_identity(str(SHADERS / "o2n_shextract.py"))
        self.assertEqual(want, {"extract_format": extract.EXTRACT_FORMAT})
        for digest in engine.EXTRACT_FORMAT_1:
            # The hash stamps of the format 1 extractor: format 1 only.
            self.assertTrue(engine.same_extractor({"extractor": digest}, {"extract_format": 1}))
            self.assertFalse(engine.same_extractor({"extractor": digest}, want))
        self.assertFalse(engine.same_extractor({"extract_format": -1}, want))
        with patch.dict(os.environ, O2N_SHADER_JOBS=" 4 "):
            self.assertEqual(engine.shader_job_options(), ["-j", "4"])
        with patch.dict(os.environ, O2N_SHADER_JOBS="invalid"):
            self.assertEqual(engine.shader_job_options(), [])

    def test_translation_deduplication_aliases_and_resume(self):
        zero, alias, constants, options, failed, failed_alias = [str(i) * 16 for i in range(6)]
        with (self.work / "parts" / "0.bin").open("wb") as f:
            for key in (zero, alias, constants, options, failed, failed_alias):
                code = b"bad code" if key in (failed, failed_alias) else b"raw code"
                c1 = b"new!" if key == constants else b"c1!!"
                self.opts.rows[key] = ("ps", "0.bin", f.tell(), 0xC0, len(code + c1))
                f.write(control(len(code + c1)) + code + c1)
        jobs = build.make_jobs(self.opts, self.opts.rows, list(self.opts.rows))
        jobs[3]["sampler_types"] = {"9": "Texture3D"}
        calls, fails = [], {}

        def translator(opts, pending, errors):
            for job in pending:
                k = job["key"]
                calls.append(k)
                self.assertEqual(Path(job["code"]).stat().st_size, 8)
                if k == failed:
                    errors[k] = ("failed", "where")
                    continue
                Path(opts.work, "glsl", k + ".glsl").write_bytes(b"// glsl\n" * 32)
                Path(opts.work, "glsl", k + ".json").write_text(
                    '{\n  "key": "%s",\n  "other": "%s"\n}' % (k, zero), encoding="ascii", newline="\n")

        new, fails, _ = build.translation_plan(self.opts.work, jobs, "new", "old", fails, None)
        self.opts.j = 1
        with patch.object(build, "translate_batch", translator), patch.object(build, "BATCH", 1), \
                contextlib.redirect_stdout(io.StringIO()):
            build.translate(self.opts, new[:1], fails, log=True)
            new, fails, resumed = build.translation_plan(
                self.opts.work, jobs, "new", "old", fails, None)
            self.assertEqual(resumed, 1)
            build.translate(self.opts, new, fails, log=True, reuse=jobs[:1])
        self.assertEqual(calls, [zero, constants, options, failed])
        self.assertEqual(build.read_done(self.opts.work), ("new", set(self.opts.rows)))
        self.assertEqual(build.load_fails(self.opts), {k: ("failed", "where") for k in (failed, failed_alias)})
        zipped = Path(build.glsl_gz(self.opts, zero)).read_bytes()
        self.assertEqual(zipped, gzip.compress(b"// glsl\n" * 32, compresslevel=3, mtime=0))
        self.assertEqual(Path(build.glsl_gz(self.opts, alias)).read_bytes(), zipped)
        meta = (self.work / "glsl" / (alias + ".json")).read_bytes()
        self.assertEqual(meta, ('{\n  "key": "%s",\n  "other": "%s"\n}' % (alias, zero)).encode())
        build.finish_translation(self.opts.work, {"xlate": "new"})
        self.assertEqual(build.read_done(self.opts.work), (None, set()))

    def test_memory_backfill_reserves_the_waiting_head(self):
        small_started, head_started = threading.Event(), threading.Event()
        over_started = threading.Event()

        def compile_job(name):
            if name == "first":
                self.assertTrue(small_started.wait(5))
            elif name == "head":
                head_started.set()
            elif name == "over":
                over_started.set()
            elif name == "small":
                small_started.set()
                self.assertTrue(head_started.wait(5))
            else:
                self.assertTrue(over_started.is_set())
            return name

        with cf.ThreadPoolExecutor(3) as ex:
            queue = [(80, ("first",)), (70, ("head",)), (10, ("small",))]
            self.assertCountEqual(build.admitted_compiles(ex, 3, 100, queue, compile_job),
                                  ("first", "small", "head"))
            queue = [(120, ("over",)), (10, ("tail",))]
            self.assertEqual(list(build.admitted_compiles(ex, 3, 100, queue, compile_job)),
                             ["over", "tail"])

    def source(self, data, stage="ps", key="a"):
        key *= 16
        Path(build.glsl_gz(self.opts, key)).write_bytes(gzip.compress(data))
        return {"key": key, "stage": stage}

    @staticmethod
    def module(stage, content):
        return struct.pack("<4s6I", b"DKSH", 24, 0, 0, 24, 1, build.DKSH_PROGRAM_TYPE[stage]) + content

    def test_manifest_content_cache_aliases_and_legacy_reuse(self):
        data = b"shader source"
        jobs = [self.source(data, key=k) for k in "abc"]
        a, b, c = (j["key"] for j in jobs)
        self.opts.maxregs[c] = 32
        dk = self.work / "dksh"
        (dk / (b + ".dksh")).write_bytes(self.module("ps", data))
        (self.work / "comp" / (b + ".json")).write_text(json.dumps({
            "glsl": hashlib.sha1(data).hexdigest(), "uam": "compiler", "rc": 0}), encoding="ascii")
        calls = []

        def run(compiler, stage, dst, src, cap):
            calls.append((stage, cap))
            Path(dst).write_bytes(self.module(stage, Path(src).read_bytes()))
            return 0, ""

        def compile(jobs):
            with contextlib.redirect_stdout(io.StringIO()):
                build.compile_all(self.opts, {}, jobs)

        with patch.object(build.Compiler, "run", run), patch.dict(os.environ, clear=True):
            compile(jobs)
            self.assertEqual(calls, [("ps", 32)])
            published = (dk / (a + ".dksh")).stat().st_mtime_ns
            with patch.object(build, "read_glsl", side_effect=AssertionError("warm source read")), \
                    patch.object(build.shutil, "copyfile", side_effect=AssertionError("warm module copied")), \
                    patch.object(build.os, "scandir", wraps=os.scandir) as scan:
                compile(jobs)
                self.assertTrue(scan.called)
            target = dk / (a + ".dksh")
            self.assertEqual(target.stat().st_mtime_ns, published)
            target.write_bytes(b"corrupt!")
            compile(jobs)
            self.assertEqual(target.read_bytes(), self.module("ps", data))
            # A new alias gets the cached bytes even if the old representative is absent.
            compile([self.source(data, key="d")])
            self.assertEqual(calls, [("ps", 32)])
            self.assertEqual((dk / ("d" * 16 + ".dksh")).read_bytes(), self.module("ps", data))
            # Changing the uam still consults the existing change rules.
            self.opts.tools["uam"] = "changed"
            with patch.object(build.UamChanges, "keeps", return_value=True) as keeps:
                compile(jobs)
                self.assertEqual(keeps.call_count, 2)
            self.assertEqual(calls, [("ps", 32)])
            self.opts.tools["uam"] = "compiler"
            compile([self.source(data, "vs", key="e"), self.source(b"edited", key="a")])
            self.assertCountEqual(calls, [("ps", 32), ("vs", 0), ("ps", 0)])

    def test_cached_swizzle_and_interrupted_retry(self):
        j = self.source(b"textureSize(gs_t_tcb_1, 0).b")
        k = j["key"]
        err = "0:1(1): error: invalid swizzle"
        calls = []

        def run(compiler, stage, dst, src, cap):
            data = Path(src).read_bytes()
            calls.append(data)
            if data != b"fixed":
                return 1, err
            Path(dst).write_bytes(self.module(stage, data))
            return 0, ""

        def translate(opts, jobs, fails):
            self.assertEqual(jobs[0]["sampler_types"], {"1": "Texture3D"})
            self.source(b"fixed")

        comp, fails = {}, {}
        callback = lambda cached: build.txq_retry(self.opts, [j], cached, fails)
        with patch.object(build.Compiler, "run", run), contextlib.redirect_stdout(io.StringIO()):
            build.compile_all(self.opts, comp, [j])
            with patch.object(build, "translate", side_effect=InterruptedError):
                with self.assertRaises(InterruptedError):
                    build.compile_all(self.opts, {}, [j], resume_retry=callback)
            self.assertEqual(calls, [b"textureSize(gs_t_tcb_1, 0).b"])
            self.assertTrue((self.work / "txq_pending.json").exists())
            j.pop("sampler_types")
            with patch.object(build, "translate", translate):
                recovered = build.txq_retry(self.opts, [j], comp, fails, rounds=0)
        self.assertEqual(recovered, {k})
        self.assertEqual(comp[k][0], 0)
        self.assertEqual(calls[-1], b"fixed")
        self.assertFalse((self.work / "txq_pending.json").exists())


if __name__ == "__main__":
    unittest.main()
