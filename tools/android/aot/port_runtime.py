#!/usr/bin/env python3
"""Port Bloodborne-Android's AOT runtime (libbbcpu.so) to GoW 2018 (libgow3cpu.so).

Adapts pinned ducvd89/Bloodborne-Android cpu/* and src/guest_cpu.h for the
GoW 2018 host runtime: adds the 4 GoW 2018 CPU diagnostic/patch ABI symbols,
GOW3_AOT env aliases, and a 256 KiB per-thread alternate signal stack so
SIGSEGV/SIGBUS/SIGILL recovery works cleanly on small Android pthread stacks.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import shutil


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
    (void)stub;
    (void)name;
}
size_t guest_cpu_stub_top(const char** names, uint64_t* deltas, size_t max) {
    (void)names;
    (void)deltas;
    (void)max;
    return 0;
}
size_t guest_cpu_thread_states(char* out, size_t size) {
    if (out && size) out[0] = '\0';
    return 0;
}
int guest_cpu_replace_function(uintptr_t address, void* host_fn, GuestReplaceKind kind,
                               const unsigned char* expected_bytes, size_t expected_len,
                               const char* name) {
    (void)address;
    (void)host_fn;
    (void)kind;
    (void)expected_bytes;
    (void)expected_len;
    (void)name;
    return 0;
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
        if item.is_file():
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

    aot_path = out / "guest_cpu_aot.cpp"
    aot = aot_path.read_text(encoding="utf-8")

    aot = once(
        aot,
        '    const char* path = std::getenv("BB_AOT");',
        '    const char* path = std::getenv("BB_AOT");\n'
        '    if (!path || !*path) path = std::getenv("GOW3_AOT");',
        "GOW3_AOT fallback env",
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
        "uintptr_t guest_cpu_host_function(void* fn) { return bbnative::HostFunction(fn); }",
        ALTSTACK_HELPER + "uintptr_t guest_cpu_host_function(void* fn) { return bbnative::HostFunction(fn); }",
        "ALTSTACK_HELPER insertion",
    )
    aot = once(
        aot,
        "    Thread* t = Current();\n    GuestState& s = *t->s;",
        "    Thread* t = Current();\n    Gow3EnsureSignalStack();\n    GuestState& s = *t->s;",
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
        "uint64_t guest_cpu_tsc_frequency(void) { return bbnative::TscFrequency(); }\n}  // extern \"C\"",
        "uint64_t guest_cpu_tsc_frequency(void) { return bbnative::TscFrequency(); }\n"
        + GOW3_STUB_EXPORTS
        + "}  // extern \"C\"",
        "GoW 2018 stub exports",
    )
    aot_path.write_text(aot, encoding="utf-8")
    print(f"GoW AOT CPU source ported to {out}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--upstream", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    port(args.upstream, args.out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
