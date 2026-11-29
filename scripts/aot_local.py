#!/usr/bin/env python3
"""On-device ARM64 AOT compiler frontend for God of War (2018) Bionic builds.

Converts gow3-prepare's G3PROBE5 boot image to BBPROBE5 with startup patches
baked into a private staged copy, invokes bb-recomp v1.3.0 with live progress
output, and validates the generated libgow2018aot.so before launch.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import queue
import threading

# Compiler stalled on a shard: launcher retries with a different shard count / opt level.
EXIT_STALLED = 75
import sys

MAGIC_G3 = b"G3PROBE5"
MAGIC_BB = b"BBPROBE5"
PATCH_MAGIC = b"G3PATCH2"
HINT_OLD = struct.pack("<Q", 0xFAAAA00000)
HINT_NEW = struct.pack("<Q", 0x1000040000)
DEFAULT_INT41_SITE = 0x32A4F7
DEFAULT_MODULES = ("libc.prx", "libSceFios2.prx")
DEFAULT_KEEP_INT41 = Path("/sdcard/Download/gow2018_keep_int41")
DEFAULT_INT41_FILE = Path("/sdcard/Download/gow2018_int41_offsets.txt")
MISS_LINE_RE = re.compile(r"\+(0x[0-9a-fA-F]+)")
JUMP_MISS_RE = re.compile(r"(?:\bjump\b.*?\+(0x[0-9a-fA-F]+)|\+(0x[0-9a-fA-F]+)\b.*?\bkind=jump\b)")
TRAP_RE = re.compile(r"units with bbr_trap \(unsupported ops\):\s*(\d+)\s*\(([\d.]+)%\)")
PROGRESS_RE = re.compile(r"^BBR-PROGRESS\s+(\S+)\s+(\d+)\s+(\d+)\s*$")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def parse_g3probe5(data: bytes) -> tuple[int, int, int, int]:
    """Return (size, module_count, header_len, image_offset) for a G3PROBE5/BBPROBE5 file."""
    header_fmt = "<8s12Q"
    header_size = struct.calcsize(header_fmt)
    if len(data) < header_size:
        raise ValueError("boot-linked.bin is truncated")
    magic, size, _entry, ns, nr, ni, _flags, _procparam, _t0, _t1, _t2, _t3, mc = struct.unpack_from(
        header_fmt, data, 0
    )
    if magic not in (MAGIC_G3, MAGIC_BB):
        raise ValueError(f"Unsupported boot signature: {magic!r}")
    if size == 0 or size > (512 << 20) or ns == 0 or ns > 64 or mc == 0 or mc > 16:
        raise ValueError("boot-linked.bin header limits exceeded")

    pos = header_size + mc * 7 * 8
    if pos + 8 > len(data):
        raise ValueError("boot-linked.bin truncated before binding count")
    (nb,) = struct.unpack_from("<Q", data, pos)
    pos += 8 + nb * 3 * 8 + ns * 3 * 8 + ni * 128 + nr * 4 * 8
    if pos + size != len(data):
        raise ValueError(
            f"boot-linked.bin image size mismatch: header end {pos} + image {size} != {len(data)}"
        )
    return size, mc, header_size, pos


def apply_g3patch2(image: bytearray, patches_path: Path | None) -> int:
    if not patches_path or not patches_path.is_file():
        return 0
    blob = patches_path.read_bytes()
    if len(blob) < 24 or blob[:8] != PATCH_MAGIC:
        raise ValueError(f"Invalid patch file signature: {patches_path}")
    _base, count = struct.unpack_from("<QQ", blob, 8)
    pos = 24
    applied = 0
    for _ in range(count):
        if pos + 16 > len(blob):
            raise ValueError("Truncated G3PATCH2 entry header")
        offset, length = struct.unpack_from("<QQ", blob, pos)
        pos += 16
        if pos + length > len(blob) or offset + length > len(image):
            raise ValueError("Out-of-bounds G3PATCH2 write")
        image[offset : offset + length] = blob[pos : pos + length]
        pos += length
        applied += 1
    if pos != len(blob):
        raise ValueError("Trailing data in G3PATCH2 file")
    return applied


def bake_runtime_image_patches(
    image: bytearray,
    patches_path: Path | None,
    keep_int41: bool = False,
    keep_int41_flag: Path = DEFAULT_KEEP_INT41,
    extra_int41_file: Path = DEFAULT_INT41_FILE,
) -> dict[str, int]:
    """Apply the same early image writes src/probe.c makes before guest_cpu_call."""
    patch_writes = apply_g3patch2(image, patches_path)

    hint_count = 0
    off = 0
    limit = len(image) - 8
    while off <= limit:
        found = image.find(HINT_OLD, off)
        if found < 0:
            break
        image[found : found + 8] = HINT_NEW
        hint_count += 1
        off = found + 8

    int41_count = 0
    flag_disabled = keep_int41
    if not flag_disabled:
        try:
            flag_disabled = keep_int41_flag.is_file()
        except OSError:
            flag_disabled = False

    if not flag_disabled:
        sites = [DEFAULT_INT41_SITE]
        try:
            if extra_int41_file.is_file():
                for raw in extra_int41_file.read_text(encoding="utf-8", errors="ignore").splitlines():
                    s = raw.strip()
                    if not s or s.startswith("#"):
                        continue
                    try:
                        sites.append(int(s, 16))
                    except ValueError:
                        pass
        except OSError:
            pass
        for site in sites:
            if 0 <= site and site + 2 <= len(image) and image[site : site + 2] == b"\xcd\x41":
                image[site : site + 2] = b"\x90\x90"
                int41_count += 1

    return {"patch_writes": patch_writes, "hint_writes": hint_count, "int41_writes": int41_count}


def stage_boot_with_patches(
    boot_path: Path,
    patches_path: Path | None,
    stage_dir: Path,
    keep_int41: bool = False,
    keep_int41_flag: Path = DEFAULT_KEEP_INT41,
    extra_int41_file: Path = DEFAULT_INT41_FILE,
) -> tuple[Path, int, dict[str, int]]:
    data = boot_path.read_bytes()
    size, mc, _header_size, img_off = parse_g3probe5(data)

    head = bytearray(data[:img_off])
    head[:8] = MAGIC_BB
    image = bytearray(data[img_off:])
    stats = bake_runtime_image_patches(
        image,
        patches_path,
        keep_int41=keep_int41,
        keep_int41_flag=keep_int41_flag,
        extra_int41_file=extra_int41_file,
    )

    stage_dir.mkdir(parents=True, exist_ok=True)
    staged_boot = stage_dir / "boot-linked.bin"
    tmp = stage_dir / "boot-linked.bin.tmp"
    try:
        with tmp.open("wb") as f:
            f.write(head)
            f.write(image)
        os.replace(tmp, staged_boot)
    finally:
        tmp.unlink(missing_ok=True)

    src_link = boot_path.parent / "link.json"
    dst_link = stage_dir / "link.json"
    if src_link.is_file():
        shutil.copyfile(src_link, dst_link)
    else:
        mods = [{"file": name} for name in DEFAULT_MODULES[:mc]]
        dst_link.write_text(json.dumps({"modules": mods}, indent=2) + "\n", encoding="utf-8")

    return staged_boot, size, stats


def collect_miss_entries(misses_path: Path | None, image_size: int) -> tuple[list[int], list[int]]:
    if not misses_path or not misses_path.is_file():
        return [], []
    extra: set[int] = set()
    jump_targets: set[int] = set()
    for raw_line in misses_path.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith("panic ") or line.startswith("outside "):
            continue
        # Units marked kind=patched are dirty/unsupported-op functions (e.g. VPCMPISTRX,
        # VLoadVectorMasked, VStoreVectorMasked); they already exist in bbr_units and run on
        # the FEX fallback, so feeding them to --extra-entries cannot close them.
        if "kind=patched" in line:
            continue
        # Strip guest return addresses from backtrace=... so only actual miss targets are fed.
        head = line.split("backtrace=", 1)[0]
        for m in MISS_LINE_RE.finditer(head):
            addr = int(m.group(1), 16)
            if 0 < addr < image_size:
                extra.add(addr)
        jm = JUMP_MISS_RE.search(head)
        if jm:
            hex_addr = jm.group(1) or jm.group(2)
            addr = int(hex_addr, 16)
            if 0 < addr < image_size:
                jump_targets.add(addr)
    return sorted(extra), sorted(jump_targets)


def available_mem_mib(meminfo: Path = Path("/proc/meminfo")) -> int:
    try:
        for line in meminfo.read_text(encoding="utf-8", errors="ignore").splitlines():
            if line.startswith("MemAvailable:"):
                kib = int(line.split()[1])
                return max(0, kib // 1024)
    except OSError:
        pass
    return 4096


def select_worker_jobs(requested: int, avail_mib: int) -> int:
    mem_cap = max(1, avail_mib // 1800)
    return max(1, min(requested, mem_cap, 4))


def compiler_digest(compiler: Path) -> str:
    stamp = compiler.parent.parent / "upstream.sha256"
    if stamp.is_file():
        text = stamp.read_text(encoding="utf-8", errors="ignore").strip()
        if text:
            return text
    return sha256_file(compiler)


def build_fingerprint(
    staged_sha256: str,
    comp_sha256: str,
    opt: str,
    shards: int,
    extra_entries: list[int],
) -> str:
    h = hashlib.sha256()
    h.update(f"{staged_sha256}|{comp_sha256}|{opt}|{shards}|".encode("utf-8"))
    h.update(",".join(f"{x:x}" for x in extra_entries).encode("ascii"))
    return h.hexdigest()


def parse_compile_stats(stats_path: Path) -> dict[str, int | float]:
    if not stats_path.is_file():
        return {}
    text = stats_path.read_text(encoding="utf-8", errors="ignore")
    m = TRAP_RE.search(text)
    if not m:
        return {}
    return {"unsupported_units": int(m.group(1)), "unsupported_percent": float(m.group(2))}


def format_progress_line(raw: str) -> str | None:
    m = PROGRESS_RE.match(raw.strip())
    if m:
        stage, done_s, total_s = m.groups()
        done, total = int(done_s), int(total_s)
        if total > 0:
            pct = min(100, (done * 100) // total)
            return f"AOT_PROGRESS: Recompilando ARM64 ({stage}: {done}/{total}, {pct}%)"
        return f"AOT_PROGRESS: Recompilando ARM64 ({stage})"
    if raw.startswith("BBR-ERROR "):
        return f"AOT_PROGRESS: Erro na compilacao AOT: {raw[10:].strip()}"
    return None


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--game", type=Path, required=True)
    p.add_argument("--boot", type=Path, required=True)
    p.add_argument("--patches", type=Path, default=None)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--compiler", type=Path, required=True)
    p.add_argument("--bundle-dir", type=Path, required=True)
    p.add_argument("--misses", type=Path, default=None)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--shards", type=int, default=64)
    p.add_argument("--opt", default="-O1", choices=("-O0", "-O1", "-O2"))
    p.add_argument("--keep-int41", action="store_true")
    p.add_argument("--force", action="store_true")
    p.add_argument("--dry-run", action="store_true")
    args = p.parse_args()

    out = args.out
    out.mkdir(parents=True, exist_ok=True)
    report_path = out / "aot-report.json"

    try:
        if not args.boot.is_file():
            raise ValueError(f"Missing boot-linked.bin: {args.boot}")
        if not (args.game / "eboot.bin").is_file():
            raise ValueError(f"Missing eboot.bin in game folder: {args.game}")

        staged_boot, image_size, patch_stats = stage_boot_with_patches(
            args.boot,
            args.patches,
            out / "bb-prepared",
            keep_int41=args.keep_int41,
        )
        staged_sha = sha256_file(staged_boot)
        extra_entries, jump_misses = collect_miss_entries(args.misses, image_size)

        if not args.dry_run:
            if not args.compiler.is_file():
                raise ValueError(f"Missing AOT compiler: {args.compiler}")
            if not args.bundle_dir.is_dir():
                raise ValueError(f"Missing AOT bundle dir: {args.bundle_dir}")

        comp_sha = compiler_digest(args.compiler) if args.compiler.is_file() else "dry-run"
        fp = build_fingerprint(staged_sha, comp_sha, args.opt, args.shards, extra_entries)

        so_path = out / "libgow2018aot.so"
        meta_path = out / "libgow2018aot.json"
        # Misses found at runtime change the full fingerprint, but a full rebuild re-runs the
        # whole lift (minutes). Small miss growth is served by FEX at runtime, so reuse the
        # existing library until new misses reach GOW3_AOT_MISS_REBUILD (default 256).
        base_fp = build_fingerprint(staged_sha, comp_sha, args.opt, args.shards, [])
        # Hybrid AOT+FEX runs runtime misses on FEXCore JIT without stopping the game, so reuse
        # the compiled library until enough real non-patched misses accumulate.
        miss_threshold = int(os.environ.get("GOW3_AOT_MISS_REBUILD", "64") or 64)
        stall_mark = False
        if report_path.is_file():
            try:
                prev = json.loads(report_path.read_text(encoding="utf-8"))
                # Compare the base configuration (shards/opt/boot/compiler), not the miss set: a
                # config that stalled stalls again no matter which misses were added.
                stall_mark = prev.get("status") == "compiler_stalled" and prev.get("base_fingerprint") == base_fp
            except (OSError, ValueError):
                stall_mark = False
        if stall_mark and not os.environ.get("GOW3_AOT_RETRY"):
            # This shard count / optimisation level already stalled: let the launcher try the
            # next configuration (more, smaller shards; then -O0). Still AOT, not FEX.
            print(
                f"AOT_PROGRESS: esta configuracao ({args.shards} shards, {args.opt}) ja travou "
                "antes; tentando outra.",
                flush=True,
            )
            return EXIT_STALLED
        if not args.force and so_path.is_file() and meta_path.is_file() and report_path.is_file():
            try:
                old_report = json.loads(report_path.read_text(encoding="utf-8"))
                meta = json.loads(meta_path.read_text(encoding="utf-8"))
                if (
                    old_report.get("status") == "aarch64_generated_native_ready"
                    and meta.get("abi_version") == 2
                    and meta.get("so_sha256") == sha256_file(so_path)
                ):
                    units = int(meta.get("unit_count", 0))
                    exact = old_report.get("fingerprint") == fp
                    old_extra = set(old_report.get("extra_entries", []))
                    new_misses = len(set(extra_entries) - old_extra)
                    base_same = old_report.get("base_fingerprint") == base_fp
                    if exact:
                        print(f"AOT_PROGRESS: ARM64 AOT pronto (cache, {units} unidades)", flush=True)
                        return 0
                    if base_same and new_misses < miss_threshold:
                        print(
                            f"AOT_PROGRESS: ARM64 AOT pronto (cache, {units} unidades; "
                            f"{new_misses} misses novos abaixo do limite {miss_threshold})",
                            flush=True,
                        )
                        return 0
            except (OSError, ValueError, KeyError):
                pass

        extra_file = out / "extra-entries.txt"
        granular_file = out / "granular-funcs.txt"
        if extra_entries:
            extra_file.write_text(
                "".join(f"+0x{addr:x}\n" for addr in extra_entries), encoding="ascii"
            )
        if jump_misses:
            granular_file.write_text(
                "".join(f"+0x{addr:x}\n" for addr in jump_misses), encoding="ascii"
            )

        avail_mib = available_mem_mib()
        eff_jobs = select_worker_jobs(args.jobs, avail_mib)
        compile_txt = out / "compile.txt"

        command = [
            str(args.compiler),
            "--boot",
            str(staged_boot),
            "--game-dir",
            str(args.game),
            "--so",
            str(so_path),
            "--json",
            str(meta_path),
            "--bundle-dir",
            str(args.bundle_dir),
            "--stats",
            str(compile_txt),
            "--jobs",
            str(eff_jobs),
            "--shards",
            str(args.shards),
            "--target",
            "aarch64",
            "--host",
            "armv8.2",
            args.opt,
            "--no-nice",
            "--progress",
            "--resume",
        ]
        if extra_entries:
            command += ["--extra-entries", str(extra_file)]
        if jump_misses:
            command += ["--granular-funcs", str(granular_file)]

        report = {
            "status": "staged",
            "fingerprint": fp,
            "base_fingerprint": base_fp,
            "extra_entries": extra_entries,
            "staged_boot_sha256": staged_sha,
            "compiler_sha256": comp_sha,
            "patch_stats": patch_stats,
            "extra_entry_count": len(extra_entries),
            "jump_miss_count": len(jump_misses),
            "jobs": eff_jobs,
            "available_mib": avail_mib,
            "shards": args.shards,
            "opt": args.opt,
            "command": command,
        }
        tmp_report = out / "aot-report.json.tmp"
        tmp_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp_report, report_path)

        if args.dry_run:
            print("AOT dry-run staged successfully.", flush=True)
            return 0

        print(
            f"AOT_PROGRESS: Recompilando ARM64 AOT ({eff_jobs} workers, {args.shards} shards)...",
            flush=True,
        )
        proc = subprocess.Popen(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
            errors="replace",
        )
        assert proc.stdout is not None
        stall_secs = float(os.environ.get("GOW3_AOT_STALL_SECS", "600") or 600)
        lines: "queue.Queue[str | None]" = queue.Queue()

        def _pump() -> None:
            assert proc.stdout is not None
            for raw in proc.stdout:
                lines.put(raw)
            lines.put(None)

        threading.Thread(target=_pump, daemon=True).start()
        stalled = False
        while True:
            try:
                raw = lines.get(timeout=stall_secs)
            except queue.Empty:
                # No output for stall_secs: the compiler is stuck on a shard. Kill it so the
                # boot falls back to FEX instead of waiting forever.
                stalled = True
                proc.kill()
                print(
                    f"AOT_PROGRESS: compilador sem progresso ha {int(stall_secs)}s; "
                    "abortando esta configuracao e tentando a proxima.",
                    flush=True,
                )
                break
            if raw is None:
                break
            clean = raw.rstrip("\r\n")
            if clean:
                print(clean, flush=True)
            prog = format_progress_line(clean)
            if prog:
                print(prog, flush=True)
        rc = proc.wait()
        if stalled:
            report["status"] = "compiler_stalled"
            report["exit_code"] = EXIT_STALLED
            tmp_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            os.replace(tmp_report, report_path)
            return EXIT_STALLED
        report["exit_code"] = rc

        if rc != 0:
            report["status"] = "compiler_failed"
            tmp_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            os.replace(tmp_report, report_path)
            return rc

        if not so_path.is_file() or not meta_path.is_file():
            raise ValueError("Compiler finished cleanly without producing .so and .json")

        with so_path.open("rb") as f:
            ehdr = f.read(20)
        if ehdr[:4] != b"\x7fELF" or struct.unpack_from("<H", ehdr, 18)[0] != 183:
            raise ValueError("Generated AOT library is not AArch64 ELF")

        meta = json.loads(meta_path.read_text(encoding="utf-8"))
        so_sha = sha256_file(so_path)
        unit_count = int(meta.get("unit_count", 0))
        if meta.get("abi_version") != 2 or meta.get("so_sha256") != so_sha or unit_count <= 0:
            raise ValueError("Generated AOT metadata/ABI/hash validation failed")

        cov = parse_compile_stats(compile_txt)
        if cov and float(cov.get("unsupported_percent", 0.0)) > 5.0:
            raise ValueError(
                f"Excessive unsupported AOT trap units: {cov['unsupported_units']} "
                f"({cov['unsupported_percent']}%)"
            )

        report.update(
            {
                "status": "aarch64_generated_native_ready",
                "unit_count": unit_count,
                "so_sha256": so_sha,
                "compiler_version": meta.get("compiler_version", ""),
                "coverage": cov,
            }
        )
        tmp_report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp_report, report_path)
        print(f"AOT_PROGRESS: ARM64 AOT pronto ({unit_count} unidades)", flush=True)
        return 0
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        err_report = {"status": "validation_failed", "failure_reason": str(exc)}
        try:
            tmp_err = out / "aot-report.json.tmp"
            tmp_err.write_text(json.dumps(err_report, indent=2) + "\n", encoding="utf-8")
            os.replace(tmp_err, report_path)
        except OSError:
            pass
        print(f"AOT: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
