"""Tests for GoW 2018 on-device AOT frontend and Bloodborne runtime porting."""
from pathlib import Path
import importlib.util
import json
import struct
import sys
import tempfile
import unittest

from paths import ROOT

if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))

import aot_local  # noqa: E402

PORT_SPEC = importlib.util.spec_from_file_location(
    "port_runtime", ROOT / "tools/android/aot/port_runtime.py"
)
assert PORT_SPEC and PORT_SPEC.loader
port_runtime = importlib.util.module_from_spec(PORT_SPEC)
PORT_SPEC.loader.exec_module(port_runtime)


def make_g3probe5(image: bytes, module_count: int = 2) -> bytes:
    """Build a valid G3PROBE5 synthetic image matching link.cpp binary layout."""
    ns, nr, ni, nb = 1, 0, 0, 0
    head = bytearray(
        struct.pack(
            "<8s12Q",
            b"G3PROBE5",
            len(image),
            0x1380,
            ns,
            nr,
            ni,
            0,
            0,
            0,
            0,
            0,
            0,
            module_count,
        )
    )
    for m in range(module_count):
        head.extend(struct.pack("<7Q", 0x1000 * (m + 1), 0x100, 0x10, 0, 0, 0, m + 1))
    head.extend(struct.pack("<Q", nb))
    head.extend(struct.pack("<3Q", 0, len(image), 5))
    return bytes(head) + image


def make_g3patch2(writes: list[tuple[int, bytes]], base: int = 0x400000) -> bytes:
    blob = bytearray(struct.pack("<8sQQ", b"G3PATCH2", base, len(writes)))
    for off, data in writes:
        blob.extend(struct.pack("<QQ", off, len(data)))
        blob.extend(data)
    return bytes(blob)


class BionicAotFrontendTests(unittest.TestCase):
    def test_stage_boot_bakes_patches_hint_and_int41(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            img = bytearray(b"\x90" * 0x400)
            img[0x40:0x48] = struct.pack("<Q", 0xFAAAA00000)
            img[0x32A:0x32C] = b"\xcd\x41"  # should stay untouched; wrong offset
            # Enlarge image to cover DEFAULT_INT41_SITE (0x32a4f7)
            big = bytearray(0x330000)
            big[0x40:0x48] = struct.pack("<Q", 0xFAAAA00000)
            big[0x32A4F7 : 0x32A4F9] = b"\xcd\x41"
            boot = work / "boot-linked.bin"
            boot.write_bytes(make_g3probe5(bytes(big)))
            patches = work / "patches.bin"
            patches.write_bytes(make_g3patch2([(0x100, b"\xeb\xfe")]))

            staged, size, stats = aot_local.stage_boot_with_patches(
                boot,
                patches,
                work / "bb-prepared",
                keep_int41_flag=work / "nonexistent-flag",
                extra_int41_file=work / "nonexistent-extra",
            )
            self.assertEqual(size, len(big))
            self.assertEqual(stats, {"patch_writes": 1, "hint_writes": 1, "int41_writes": 1})

            raw = staged.read_bytes()
            sz, mc, _hdr, img_off = aot_local.parse_g3probe5(raw)
            self.assertEqual(raw[:8], b"BBPROBE5")
            self.assertEqual(sz, len(big))
            self.assertEqual(mc, 2)
            patched_img = raw[img_off:]
            self.assertEqual(patched_img[0x100:0x102], b"\xeb\xfe")
            self.assertEqual(patched_img[0x40:0x48], struct.pack("<Q", 0x1000040000))
            self.assertEqual(patched_img[0x32A4F7 : 0x32A4F9], b"\x90\x90")

            link_doc = json.loads((work / "bb-prepared/link.json").read_text())
            self.assertEqual(link_doc["modules"], [{"file": "libc.prx"}, {"file": "libSceFios2.prx"}])

    def test_miss_log_parsing_and_worker_memory_cap(self):
        with tempfile.TemporaryDirectory() as tmp:
            misses = Path(tmp) / "aot-misses.log"
            misses.write_text(
                "# bb aot misses (image offsets), pid 10576, image base 0x400000\n"
                "# count +0x11111 42\n"
                "miss +0x12340 at caller +0xabc0\n"
                "jump miss +0x44400\n"
                "miss +0x55500 kind=jump thread=main rsp=0x1000 backtrace=+0x77700,+0x88800\n"
                "miss +0x2af9060 kind=patched thread=gow3-probe backtrace=+0x2b08287\n"
                "panic +0x66600 kind=unwind thread=main backtrace=+0x99900\n"
                "outside 0x99999999 kind=call thread=main\n"
                "miss +0x12340\n"
                "jump miss +0x99999999\n",
                encoding="utf-8",
            )
            extra, jumps = aot_local.collect_miss_entries(misses, 0x3000000)
            self.assertEqual(extra, [0xABC0, 0x12340, 0x44400, 0x55500])
            self.assertEqual(jumps, [0x44400, 0x55500])

            self.assertEqual(aot_local.select_worker_jobs(4, 1500), 1)
            self.assertEqual(aot_local.select_worker_jobs(4, 4000), 2)
            self.assertEqual(aot_local.select_worker_jobs(8, 12000), 4)

    def test_fingerprint_invalidates_when_patches_change(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            game = work / "game"
            game.mkdir()
            (game / "eboot.bin").write_bytes(b"ELF-TEST")
            boot = work / "boot-linked.bin"
            boot.write_bytes(make_g3probe5(b"\x90" * 0x1000))
            p1 = work / "p1.bin"
            p1.write_bytes(make_g3patch2([(0x10, b"\x01\x02")]))
            p2 = work / "p2.bin"
            p2.write_bytes(make_g3patch2([(0x10, b"\x03\x04")]))

            s1, _, _ = aot_local.stage_boot_with_patches(boot, p1, work / "s1", keep_int41=True)
            s2, _, _ = aot_local.stage_boot_with_patches(boot, p2, work / "s2", keep_int41=True)
            fp1 = aot_local.build_fingerprint(aot_local.sha256_file(s1), "comp1", "-O1", 64, [])
            fp2 = aot_local.build_fingerprint(aot_local.sha256_file(s2), "comp1", "-O1", 64, [])
            self.assertNotEqual(fp1, fp2)

    def test_dry_run_and_cached_hit(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            game = work / "game"
            game.mkdir()
            (game / "eboot.bin").write_bytes(b"eboot")
            boot = work / "boot-linked.bin"
            boot.write_bytes(make_g3probe5(b"\x90" * 0x1000))
            comp_dir = work / "aot-compiler"
            (comp_dir / "bin").mkdir(parents=True)
            (comp_dir / "bundle").mkdir()
            compiler = comp_dir / "bin/libbbrecomp.so"
            compiler.write_bytes(b"\x7fELF")
            (comp_dir / "upstream.sha256").write_text("deadbeef\n")

            out = work / "aot"
            old_argv = sys.argv
            try:
                sys.argv = [
                    "aot_local.py",
                    "--game",
                    str(game),
                    "--boot",
                    str(boot),
                    "--out",
                    str(out),
                    "--compiler",
                    str(compiler),
                    "--bundle-dir",
                    str(comp_dir / "bundle"),
                    "--dry-run",
                    "--keep-int41",
                ]
                self.assertEqual(aot_local.main(), 0)
            finally:
                sys.argv = old_argv

            report = json.loads((out / "aot-report.json").read_text())
            self.assertEqual(report["status"], "staged")
            so_path = out / "libgow2018aot.so"
            so_bytes = b"\x7fELF" + b"\x00" * 16
            so_path.write_bytes(so_bytes)
            so_sha = aot_local.sha256_file(so_path)
            (out / "libgow2018aot.json").write_text(
                json.dumps({"abi_version": 2, "so_sha256": so_sha, "unit_count": 42})
            )
            report["status"] = "aarch64_generated_native_ready"
            (out / "aot-report.json").write_text(json.dumps(report))

            try:
                sys.argv = [
                    "aot_local.py",
                    "--game",
                    str(game),
                    "--boot",
                    str(boot),
                    "--out",
                    str(out),
                    "--compiler",
                    str(compiler),
                    "--bundle-dir",
                    str(comp_dir / "bundle"),
                    "--keep-int41",
                ]
                self.assertEqual(aot_local.main(), 0)
            finally:
                sys.argv = old_argv

    def test_port_runtime_patches_header_and_cpp(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            up = root / "upstream"
            (up / "cpu").mkdir(parents=True)
            (up / "src").mkdir(parents=True)
            (up / "cpu/guest_cpu_native.cpp").write_text("// native\n")
            (up / "cpu/guest_cpu_fex.cpp").write_text("// upstream fex should be skipped\n")
            (up / "src/guest_cpu.h").write_text(
                "#ifndef BB_GUEST_CPU_H\nvoid guest_cpu_init(void);\n#pragma GCC visibility pop\n#endif\n"
            )
            (up / "cpu/guest_cpu_rename.h").write_text(
                "#ifdef BB_AOT_FALLBACK\n#define guest_cpu_tsc_frequency bb_fb_tsc_frequency\n#endif\n"
            )
            (up / "cpu/guest_cpu_fallback.h").write_text(
                "extern \"C\" {\nuint64_t bb_fb_tsc_frequency(void);\n}\n"
            )
            (up / "cpu/guest_state.h").write_text(
                "#ifdef BB_AOT_FEX_STATE\nusing GuestState = FEXCore::Core::CPUState;\n#endif\n"
                "namespace bbaot {\n}\n"
            )
            (up / "cpu/guest_cpu_aot.cpp").write_text(
                'extern "C" void bbcpu_host_call(void* fn, const HostArgs* args, HostResult* result);\n'
                'void CallHostFn() {\n'
                '    bbcpu_host_call(fn, &a, &r);\n'
                '}\n'
                'void NoteMiss() {\n'
                '    if (first && !E.strict)\n'
                '        std::fprintf(stderr, "AOT: miss at %s (%s): the fallback CPU runs it; logged in %s\\n", '
                'inside ? "an image address" : "an address outside the image", MissKindNames[int(kind)], E.miss_log);\n'
                '}\n'
                'void Load(const char* path) {\n'
                '    if (*abi != 1) { std::fprintf(stderr, "AOT: %s has ABI version %u, this runtime runs 1\\n", path, *abi); return; }\n'
                '}\n'
                'extern "C" {\n'
                'void guest_cpu_init(void* (*map)(size_t size, int prot)) {\n'
                '    const char* path = std::getenv("BB_AOT");\n'
                '    if (const char* st = std::getenv("BB_AOT_STRICT")) E.strict = *st && std::strcmp(st, "0") != 0;   // no FEX for anything: a miss logs and stops the game\n'
                '    if (const char* ml = std::getenv("BB_AOT_MISS_LOG")) E.miss_log = ml;\n'
                '}\n'
                'uint64_t guest_cpu_call(uintptr_t fn) {\n'
                '    Thread* t = Current();\n'
                '    // Called by a host function that fallback code called: units run now, the fallback clock pauses.\n'
                '    GuestState& s = *t->s;\n'
                '}\n'
                'void guest_cpu_thread_end(void) {\n'
                '    Thread* t = self;\n'
                '}\n'
                'uint64_t guest_cpu_tsc_frequency(void) {\n'
                '    return bb_fb_tsc_frequency();\n'
                '}\n'
                '}  // extern "C"\n'
            )

            out = root / "ported"
            port_runtime.port(up, out)
            self.assertFalse((out / "guest_cpu_fex.cpp").exists())
            hdr = (out / "guest_cpu.h").read_text()
            ren = (out / "guest_cpu_rename.h").read_text()
            fb = (out / "guest_cpu_fallback.h").read_text()
            st = (out / "guest_state.h").read_text()
            cpp = (out / "guest_cpu_aot.cpp").read_text()
            for sym in (
                "guest_cpu_name_stub",
                "guest_cpu_stub_top",
                "guest_cpu_thread_states",
                "guest_cpu_replace_function",
            ):
                self.assertIn(sym, hdr)
                self.assertIn(sym, ren)
                self.assertIn(sym, cpp)
            for sym in (
                "bb_fb_name_stub",
                "bb_fb_stub_top",
                "bb_fb_thread_states",
                "bb_fb_replace_function",
            ):
                self.assertIn(sym, ren)
                self.assertIn(sym, fb)
                self.assertIn(sym, cpp)
            self.assertIn("sizeof(GuestState) == 1472", st)
            self.assertIn("if (*abi != 2)", cpp)
            self.assertNotIn("bbcpu_host_call", cpp)
            self.assertIn("gow3cpu_host_call", cpp)
            self.assertIn("GOW3_AOT", cpp)
            self.assertIn("GOW3_AOT_STRICT", cpp)
            self.assertIn("GOW3_AOT_MISS_LOG", cpp)
            self.assertIn("Gow3EnsureSignalStack();", cpp)
            self.assertIn("Gow3ReleaseSignalStack();", cpp)
            self.assertIn("if (E.on)", cpp)


if __name__ == "__main__":
    unittest.main()
