#!/usr/bin/env python3
"""Port Bloodborne-Android's hybrid AOT+FEX runtime to GoW 2018 (libgow3cpu.so).

Adapts pinned ducvd89/Bloodborne-Android (e57e8bcf, the last revision with full
FEXCore fallback alongside the AOT unit engine) for GoW 2018:
- upgrades the accepted unit-library ABI check from v1 to v2 (bb-recomp v1.3.0),
- pins FEXCore::Core::CPUState layout with compile-time static_asserts matching ABI v2,
- wires GoW 2018's host_call_arm64.S (gow3cpu_host_call) and 4 extra guest_cpu_* symbols,
- adds GOW3_AOT / GOW3_AOT_MISS_LOG / GOW3_AOT_STRICT env aliases,
- installs a 256 KiB per-thread alternate signal stack for Android pthreads.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import shutil

SKIP_UPSTREAM_CPU_FILES = {
    "guest_cpu_fex.cpp",
    "host_call_arm64.S",
    "bbcpu.cmake",
    "fex_project.cmake",
    "CMakeLists.txt",
}

HEADER_ADDITIONS = """
/* GoW 2018 stub diagnostics and fast-path hook interface. */
void guest_cpu_name_stub(uintptr_t stub, const char *name);
size_t guest_cpu_stub_top(const char **names, uint64_t *deltas, size_t max);
size_t guest_cpu_thread_states(char *out, size_t size);
typedef enum {
    GUEST_REPLACE_FULL = 0,
    GUEST_REPLACE_INT6 = 1,
    GUEST_REPLACE_F32_TO_F32 = 2,
    GUEST_REPLACE_F32_I32_TO_F32 = 3,
    GUEST_REPLACE_F32_F32_TO_F32 = 4,
    GUEST_REPLACE_PTR3_V128X2 = 5,
} GuestReplaceKind;
int guest_cpu_replace_function(uintptr_t address, void *host_fn, GuestReplaceKind kind,
                               const unsigned char *expected_bytes, size_t expected_len,
                               const char *name);
"""

RENAME_ADDITIONS = """#define guest_cpu_name_stub bb_fb_name_stub
#define guest_cpu_stub_top bb_fb_stub_top
#define guest_cpu_thread_states bb_fb_thread_states
#define guest_cpu_replace_function bb_fb_replace_function
"""

FALLBACK_ADDITIONS = """void bb_fb_name_stub(uintptr_t stub, const char *name);
size_t bb_fb_stub_top(const char **names, uint64_t *deltas, size_t max);
size_t bb_fb_thread_states(char *out, size_t size);
int bb_fb_replace_function(uintptr_t address, void *host_fn, GuestReplaceKind kind,
                           const unsigned char *expected_bytes, size_t expected_len,
                           const char *name);
"""

GUEST_STATE_ASSERT = """
static_assert(offsetof(GuestState, InlineJITBlockHeader) == 0 && offsetof(GuestState, rip) == 24 &&
              offsetof(GuestState, gregs) == 32 && offsetof(GuestState, L1Pointer) == 160 &&
              offsetof(GuestState, _pad1) == 184 && offsetof(GuestState, avx_high) == 192 &&
              offsetof(GuestState, xmm) == 448 && offsetof(GuestState, mxcsr) == 972 &&
              offsetof(GuestState, gs_cached) == 992 && offsetof(GuestState, flags) == 1008 &&
              offsetof(GuestState, mm) == 1056 && offsetof(GuestState, FCW) == 1200 &&
              sizeof(GuestState) == 1472 && alignof(GuestState) == 64,
              "GuestState / FEXCore::Core::CPUState layout must match bb-recomp ABI v2");
"""

ALTSTACK_HELPER = r"""
namespace {
thread_local void* gow3_signal_stack = nullptr;
thread_local bool gow3_signal_stack_ready = false;
constexpr size_t Gow3SignalStackSize = 256u * 1024u;

void Gow3EnsureSignalStack() {
    if (gow3_signal_stack_ready) return;
    stack_t prev {};
    if (sigaltstack(nullptr, &prev) == 0) {
        if (prev.ss_flags & SS_DISABLE) {
            void* mem = mmap(nullptr, Gow3SignalStackSize, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (mem != MAP_FAILED) {
                stack_t ss {};
                ss.ss_sp = mem;
                ss.ss_size = Gow3SignalStackSize;
                if (sigaltstack(&ss, nullptr) == 0) {
                    gow3_signal_stack = mem;
                    gow3_signal_stack_ready = true;
                } else {
                    munmap(mem, Gow3SignalStackSize);
                }
            }
        } else {
            gow3_signal_stack_ready = true;
        }
    }
    static std::once_flag sa_once;
    std::call_once(sa_once, [] {
        for (int sig : {SIGSEGV, SIGBUS, SIGILL}) {
            struct sigaction sa {};
            if (sigaction(sig, nullptr, &sa) != 0) continue;
            if (!(sa.sa_flags & SA_SIGINFO) || !sa.sa_sigaction) continue;
            if (sa.sa_flags & SA_ONSTACK) continue;
            sa.sa_flags |= SA_ONSTACK;
            (void)sigaction(sig, &sa, nullptr);
        }
    });
}

void Gow3ReleaseSignalStack() {
    gow3_signal_stack_ready = false;
    if (!gow3_signal_stack) return;
    stack_t disabled {};
    disabled.ss_flags = SS_DISABLE;
    if (sigaltstack(&disabled, nullptr) == 0) {
        munmap(gow3_signal_stack, Gow3SignalStackSize);
    }
    gow3_signal_stack = nullptr;
}
}  // namespace

"""

GOW3_STUB_EXPORTS = r"""void guest_cpu_name_stub(uintptr_t stub, const char* name) {
    bb_fb_name_stub(stub, name);
}
size_t guest_cpu_stub_top(const char** names, uint64_t* deltas, size_t max) {
    return bb_fb_stub_top(names, deltas, max);
}
size_t guest_cpu_thread_states(char* out, size_t size) {
    return bb_fb_thread_states(out, size);
}
int guest_cpu_replace_function(uintptr_t address, void* host_fn, GuestReplaceKind kind,
                               const unsigned char* expected_bytes, size_t expected_len,
                               const char* name) {
    // Keep AOT units untouched when native AOT is active; only patch guest bytes in FEX-only mode.
    if (E.on) {
        (void)address;
        (void)host_fn;
        (void)kind;
        (void)expected_bytes;
        (void)expected_len;
        (void)name;
        return 0;
    }
    return bb_fb_replace_function(address, host_fn, kind, expected_bytes, expected_len, name);
}
"""


def once(text: str, target: str, replacement: str, label: str) -> str:
    count = text.count(target)
    if count != 1:
        raise ValueError(f"Expected 1 occurrence for {label}, found {count}")
    return text.replace(target, replacement, 1)


def port(upstream: Path, out: Path) -> None:
    cpu_dir = upstream / "cpu"
    header_src = upstream / "src" / "guest_cpu.h"
    if not cpu_dir.is_dir() or not header_src.is_file():
        raise ValueError(f"Invalid upstream Bloodborne-Android directory: {upstream}")

    out.mkdir(parents=True, exist_ok=True)
    for item in cpu_dir.iterdir():
        if item.is_file() and item.name not in SKIP_UPSTREAM_CPU_FILES:
            shutil.copy2(item, out / item.name)
    shutil.copy2(header_src, out / "guest_cpu.h")

    header_path = out / "guest_cpu.h"
    header = header_path.read_text(encoding="utf-8")
    header = once(
        header,
        "#pragma GCC visibility pop",
        HEADER_ADDITIONS + "\n#pragma GCC visibility pop",
        "guest_cpu.h visibility pop",
    )
    header_path.write_text(header, encoding="utf-8")

    rename_path = out / "guest_cpu_rename.h"
    rename = rename_path.read_text(encoding="utf-8")
    rename = once(
        rename,
        "#define guest_cpu_tsc_frequency bb_fb_tsc_frequency",
        "#define guest_cpu_tsc_frequency bb_fb_tsc_frequency\n" + RENAME_ADDITIONS.rstrip("\n"),
        "guest_cpu_rename.h additions",
    )
    rename_path.write_text(rename, encoding="utf-8")

    fb_path = out / "guest_cpu_fallback.h"
    fb = fb_path.read_text(encoding="utf-8")
    fb = once(
        fb,
        "uint64_t bb_fb_tsc_frequency(void);",
        "uint64_t bb_fb_tsc_frequency(void);\n" + FALLBACK_ADDITIONS.rstrip("\n"),
        "guest_cpu_fallback.h additions",
    )
    fb_path.write_text(fb, encoding="utf-8")

    state_path = out / "guest_state.h"
    state = state_path.read_text(encoding="utf-8")
    state = once(
        state,
        "namespace bbaot {",
        GUEST_STATE_ASSERT.lstrip("\n") + "\nnamespace bbaot {",
        "guest_state.h ABI v2 static_assert",
    )
    state_path.write_text(state, encoding="utf-8")

    aot_path = out / "guest_cpu_aot.cpp"
    aot = aot_path.read_text(encoding="utf-8")

    aot = once(
        aot,
        'extern "C" void bbcpu_host_call(void* fn, const HostArgs* args, HostResult* result);',
        'extern "C" void gow3cpu_host_call(void* fn, const HostArgs* args, HostResult* result);',
        "gow3cpu_host_call declaration",
    )
    aot = once(
        aot,
        "    bbcpu_host_call(fn, &a, &r);",
        "    gow3cpu_host_call(fn, &a, &r);",
        "gow3cpu_host_call invocation",
    )
    aot = once(
        aot,
        '    if (first && !E.strict)\n'
        '        std::fprintf(stderr, "AOT: miss at %s (%s): the fallback CPU runs it; logged in %s\\n", '
        'inside ? "an image address" : "an address outside the image", MissKindNames[int(kind)], E.miss_log);',
        '    if (first && !E.strict) {\n'
        '        if (inside)\n'
        '            std::fprintf(stderr, "AOT: miss at +%#llx (%s): the fallback CPU runs it; logged in %s\\n", '
        '(unsigned long long)(target - E.base), MissKindNames[int(kind)], E.miss_log);\n'
        '        else\n'
        '            std::fprintf(stderr, "AOT: miss at %#llx (outside, %s): the fallback CPU runs it; logged in %s\\n", '
        '(unsigned long long)target, MissKindNames[int(kind)], E.miss_log);\n'
        '    }',
        "fallback miss offset logging",
    )
    aot = once(
        aot,
        '    if (*abi != 1) { std::fprintf(stderr, "AOT: %s has ABI version %u, this runtime runs 1\\n", path, *abi); return; }',
        '    if (*abi != 2) { std::fprintf(stderr, "AOT: %s has ABI version %u, this runtime runs 2\\n", path, *abi); return; }',
        "ABI v2 check (bb-recomp v1.3.0)",
    )
    aot = once(
        aot,
        'extern "C" {\nvoid guest_cpu_init(void* (*map)(size_t size, int prot)) {',
        ALTSTACK_HELPER + 'extern "C" {\nvoid guest_cpu_init(void* (*map)(size_t size, int prot)) {',
        "ALTSTACK_HELPER insertion",
    )
    aot = once(
        aot,
        '    const char* path = std::getenv("BB_AOT");',
        '    const char* path = std::getenv("BB_AOT");\n'
        '    if (!path || !*path) path = std::getenv("GOW3_AOT");',
        "GOW3_AOT fallback env",
    )
    aot = once(
        aot,
        '    if (const char* st = std::getenv("BB_AOT_STRICT")) E.strict = *st && std::strcmp(st, "0") != 0;   // no FEX for anything: a miss logs and stops the game',
        '    if (const char* st = std::getenv("BB_AOT_STRICT")) E.strict = *st && std::strcmp(st, "0") != 0;   // no FEX for anything: a miss logs and stops the game\n'
        '    else if (const char* gst = std::getenv("GOW3_AOT_STRICT")) E.strict = *gst && std::strcmp(gst, "0") != 0;',
        "GOW3_AOT_STRICT fallback env",
    )
    aot = once(
        aot,
        '    if (const char* ml = std::getenv("BB_AOT_MISS_LOG")) E.miss_log = ml;',
        '    if (const char* ml = std::getenv("BB_AOT_MISS_LOG"); ml && *ml) E.miss_log = ml;\n'
        '    else if (const char* gml = std::getenv("GOW3_AOT_MISS_LOG"); gml && *gml) E.miss_log = gml;',
        "GOW3_AOT_MISS_LOG fallback env",
    )
    aot = once(
        aot,
        "    Thread* t = Current();\n    // Called by a host function that fallback code called: units run now, the fallback clock pauses.",
        "    Thread* t = Current();\n    Gow3EnsureSignalStack();\n    // Called by a host function that fallback code called: units run now, the fallback clock pauses.",
        "Gow3EnsureSignalStack call",
    )
    aot = once(
        aot,
        "void guest_cpu_thread_end(void) {\n    Thread* t = self;",
        "void guest_cpu_thread_end(void) {\n    Gow3ReleaseSignalStack();\n    Thread* t = self;",
        "Gow3ReleaseSignalStack call",
    )
    aot = once(
        aot,
        '    return bb_fb_tsc_frequency();\n}\n}  // extern "C"',
        '    return bb_fb_tsc_frequency();\n}\n'
        + GOW3_STUB_EXPORTS
        + '}  // extern "C"',
        "GoW 2018 stub exports",
    )
    aot_path.write_text(aot, encoding="utf-8")
    print(f"GoW hybrid AOT+FEX CPU source ported to {out}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--upstream", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    port(args.upstream, args.out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
