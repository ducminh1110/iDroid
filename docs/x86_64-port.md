# x86_64 host: findings and plan

Status: **design note only. Nothing here runs on x86_64 yet.** No guest code has been
executed on an x86_64 host. The facts below come from reading the sources and from
compiler runs on an x86_64 Linux machine (g++ 13.3, 8 cores, Intel Cascade Lake);
anything not run or read is marked as such.

## Why it is not a recompile

`ikernel` runs the guest's arm64 instructions directly on the host CPU. An x86_64 host
cannot do that, so the guest CPU needs a translator, and every place that assumes native
execution has to move behind a backend.

## What stops the build today

A syntax-only `g++ -std=c++20 -fsyntax-only` of every `kernel/*.cpp` on x86_64 gives 435
error lines in 32 of 45 files; 13 files already compile (`bsd_fd`, `counter`, `cred`,
`darwin`, `gpu`, `identity`, `log`, `pacga`, `path`, `sem`, `sensors`, `shm`, `vm`).

| Root cause | Where |
|---|---|
| arm64 `mcontext_t` members (`regs`, `sp`, `pc`, `pstate`) and the `static_assert`s on their offsets | `kernel/signals.h:72-76`, used in 7 files |
| arm64 `HWCAP_*` names, `fpsimd_context` | `kernel/bsd_sysctl.cpp`, `kernel/isa_compat.cpp` |
| missing `ssize_t` | `kernel/trap.h:62` (cheap to fix) |
| arm64 assembly | `kernel/entry.S` (315 lines), 18 `asm volatile` sites in 7 files |

## Where the host CPU is assumed to run guest code

27 sites in 18 files. The ones that matter most:

- Entering guest code: `idroid_enter_guest_regs` (`kernel/entry.S:38`).
- Trapping guest system calls: `install_seccomp` (`kernel/signals.cpp:1857`) filters on the
  instruction pointer being inside the guest address range. This cannot work when the
  guest instructions are translated, because the host sees the translator's addresses.
- Fast `svc` path and signal entry: `kernel/entry.S:84`, `kernel/entry.S:252`.
- Guest register state is the host's arm64 `ucontext_t` (`kernel/trap.h:21-36`,
  `kernel/signals.h:72-76`).
- Thread pointer in `x18` and `TPIDR_EL0` (`kernel/signals.cpp:878-938`, `kernel/loader.cpp:863`).
- Rewriting guest code at load time: `kernel/loader.cpp:433` (`emit_svc_trampoline`),
  `kernel/loader.cpp:504` (`patch_shared_cache_fast_svc`).
- Instruction emulation after `SIGILL`: `kernel/isa_compat.cpp`.
- Self-modifying and JIT code (WebKit) needs translated-code invalidation:
  `kernel/vm.cpp` `write_code`, `kernel/memobj.cpp`, `kernel/bsd.cpp`.

## Proposed seam

An `ExecBackend` interface with two implementations: `Native` (today's path) and
`Translated`. The translated backend owns the guest register state, reports `svc`, traps
and faults through callbacks, and is told when guest code pages change. This is a
sketch; no code has been written.

## Translator candidates

Both were read and built on x86_64 Linux; neither was run on a guest.

| | stela-engine + stela-compiler | hao-runtime |
|---|---|---|
| Language | Rust | C |
| Builds on Linux x86_64 | yes (`stela-compiler` and `stela-engine`, release) | no, macOS only (`Makefile` uses `-arch x86_64`, `xcrun`, `codesign`) |
| Translation | compiler is AOT with no interpreter fallback: an unsupported instruction is a compile error (`crates/stela-compiler/src/lib.rs:1-2`); the engine also compiles blocks on demand | JIT, interpreter and AOT cache |
| arm64e PAC | software QARMA5 in the engine | sign/auth treated as identity, `XPAC` stripped |
| Guest page size | 4/16 KiB granules in the MMU model, but fetch and translation use 4 KiB (`FETCH_PAGE`, `PAGE_BYTES` = 4096) | reports 4 KiB on the x86_64 host |
| `svc`/`brk` | always exit to a dispatcher | via its own bridge |
| Licence (from the manifests) | workspace `GPL-2.0-or-later`; compiler `... AND MIT`; engine `... AND BSD-3-Clause` | MIT |
| Tests run | `stela-compiler`: 1411 passed, 0 failed, 16 ignored before a 600 s cap (no final summary line) | not run (needs macOS) |

Licence compatibility with `GPL-3.0-or-later` (see `AGENTS.md`) has **not** been audited
dependency by dependency. Do that before any code is imported, and keep each file's
notice.

## Open problems

1. Throughput. Translated execution will be slower than native by an unmeasured factor;
   the macOS desktop is already CPU-bound on llvmpipe at 4-6 fps while dragging a window
   on 8 arm64 cores.
2. Reaching every instruction the guest executes. With an AOT translator that has no
   fallback, one missing instruction is a hard failure; the shared cache is large.
3. Memory model: 16 KiB guest pages on a 4 KiB host, fixed guest addresses, `fork`.
4. Self-modifying code and `MAP_JIT` in WebKit.
5. Atomics and memory ordering (x86 is stronger than arm64; the reverse mapping of
   exclusive monitors needs care).

## Next steps, in order

1. **Done (syntax only):** the 41 portable `kernel/*.cpp` pass `g++ -fsyntax-only` on x86_64 and
   CMake configures there, with the five native-backend files (`entry.S`, `signals.cpp`,
   `trap.cpp`, `isa_compat.cpp`, `avc.cpp`) left out of the x86_64 source list. On arm64 the
   preprocessed output of all 45 `.cpp` files is identical and `ikernel` links. Object
   compilation on x86_64 still fails on AArch64 inline asm in `commpage.cpp`, `counter.cpp`
   and `shm.cpp`, and the x86_64 tree does not link yet.
2a. **Done:** `kernel/guest_ctx.h` puts accessors between the trap dispatcher and the host
   `ucontext_t`; `trap.cpp`, `threads.cpp`, `loader.cpp` and `bsd.cpp` no longer touch
   `uc_mcontext` directly, so `trap.cpp` now passes the x86_64 syntax check too. On arm64
   the instructions of `threads.o`, `loader.o` and `bsd.o` are identical; `trap.o` has the
   same size but different register allocation, so equivalence there was checked by booting
   macOS and loading google.com, not by identical code.
2b. **Done:** the full CMake build links an x86_64 `ikernel` (statically linked ELF). The arm64
   asm in `commpage.cpp`, `counter.cpp` and `shm.cpp` has `clock_gettime` fallbacks off arm64
   (stand-in counters only, not meant for guest use), and `kernel/exec_stub_x86_64.cpp`
   supplies aborting stubs for the 52 symbols the skipped native-backend files used to
   define. With no arguments it prints its usage line and exits 2. Against a root with a
   dummy `/sbin/launchd` it stops at the first stub, `idroid::create_host_thread`: that is
   where guest execution would start, and where the translated backend plugs in. On arm64
   all 45 preprocessed sources are identical and the stub file is not compiled.
2c. **Measured, not integrated:** a standalone program (not in this repo) ran five hand-encoded
   arm64 snippets through `stela-compiler` + `stela-engine` on x86_64 Linux and all five
   gave the expected results: `mov`, a sum loop, a store/load at a 16 KiB-aligned mapped
   address, `svc #0x80` returned to a host callback that set `x0` and resumed, and a
   64-bit multiply plus a NEON add. Translating one 256-instruction block took about
   0.1 ms. A register-only loop of 100 million iterations ran 1.3 to 1.4 times slower than
   the same loop in `gcc -O2` C on the same machine. That is the best case (no memory, no
   calls); real guest code such as dyld or WebKit has not been measured.
3a. **Done, opt-in:** with `-DIDROID_X86_TRANSLATOR=ON` on x86_64, `x86/idroid-exec` (a Rust
   static library with a C API and no panics across the boundary) is built with cargo
   (`+1.99.1`, `--offline`) against a Stela-Mods checkout expected at `../stela-mods`, and
   linked into the static `ikernel`. `ikernel --exec-selftest` then runs the five snippets
   above through it and prints five `PASS` lines (exit 0). The option is OFF by default, so
   the default x86_64 build and the arm64 build do not use any of it, and neither the
   Stela sources nor a Rust toolchain are needed for them. The combined binary has not been
   checked for licence compatibility: Stela is `GPL-2.0-or-later` (compiler also `MIT`,
   engine also `BSD-3-Clause`) and the shim is `GPL-3.0-or-later`; do not distribute a
   binary built with the option ON before that is reviewed. Guest processes still do not run.
3b. **Finding:** a bare test guest cannot be run. `proc::exec_image` always maps the firmware's
   dyld shared cache, maps the executable, then maps `/usr/lib/dyld` and enters dyld's entry
   point (`kernel/proc.cpp:437`, `:501`, `:517-520`), never the executable's own
   `LC_UNIXTHREAD`; and dyld refuses unsigned binaries (`docs/development.md`). So the first
   real guest on x86_64 is dyld itself from a firmware root, which needs the translated
   backend to provide thread creation, `svc` dispatch into the trap layer, signals and
   `fork`.
3c. **Done, opt-in:** with the translator option ON, `kernel/trap.cpp` is compiled on x86_64 and
   the `guest_ctx.h` accessors work over the translated thread state
   (`kernel/exec_translated_ctx_x86_64.cpp`). `--exec-selftest` CASE 6 runs a guest
   `mov x16,#89; svc #0x80` through `idroid::trap::dispatch` (BSD `getdtablesize`, answered
   with 1000), checks x0, x1 and the carry flag, then resumes the guest. That call needs no
   process table or `ThreadHost` (`current_thread()` returns null on this backend). Anything
   that does need them (threads, signals, `fork`, Mach ports) still aborts.
3d. **Done, opt-in, first real-code result:** `ikernel --dyld-probe ROOT` (translator option ON)
   maps the firmware root's real `/usr/lib/dyld` with the existing loader (no loader change
   needed on x86_64; only `isa_compat::note_image` became a no-op) at guest base
   `0x104000000`, entry `0x104004bf0`, 7 segments, then translates blocks from the entry point
   without running them. Result: the entry block (5 instructions) translates; the next block at
   `0x104030380` fails on `pacibsp` (`0xd503237f`), because Stela's default `ORDINARY` runtime
   profile has pointer authentication off. Next: switch the shim to a profile with
   `Features::POINTER_AUTHENTICATION` (software QARMA5) and re-run the probe to see the next
   unsupported instruction. Nothing from the firmware root is in the repository.
3e. **Done, opt-in, measured:** the shim can create its runtime with Stela's pointer
   authentication feature (`idroid_exec_runtime_create_with_features`; Stela's public API, no
   Stela source change; the self-test still uses the default profile). With it,
   `--dyld-probe ROOT [--budget N]` translated 4903 of 5000 blocks (20543 arm64 instructions,
   about 40 ms) of the real dyld, and 23539 of 23770 blocks (99600 instructions) at budget
   30000. Nothing was executed. The failures are of two kinds: blocks whose pc is outside the
   registered code (about 35 percent; the probe only registers dyld's own segments), and
   instructions Stela does not decode: system-register accesses (`mrs`/`msr` of Apple
   implementation-defined registers, such as `0xd53b4068`, `0xd51ef1a0`, `0xd53ef1a8`),
   a barrier-class word `0xd5033fdf`, and words that look like Memory Tagging Extension
   instructions (`0x9ac81008`-style, `0xd9200800`-style). ikernel's native backend handles
   some of these in `kernel/isa_compat.cpp`; the translated backend has no equivalent yet.
3f. **Analysis (agent M, spot-checked; nothing run):** the 19 words dyld's probe could not
   decode are `mrs`/`msr` of `CNTVCTSS_EL0` and of three Apple implementation-defined registers
   (`S3_3_C4_C0_3`, `S3_6_C15_C1_5`, `S3_4_C15_C10_6`), `isb`, `msr TCO`, `dc zva`, and Memory
   Tagging `irg`/`stg`/`ldg`. Natively, `kernel/signals.cpp` `emulate_sysreg` (:1176-1194) fakes
   the two Apple registers on SIGILL and `S3_3_C4_C0_3` is not handled at all. Stela has a
   public host-callback route: `Features::SYSTEM`/`SYSTEM_REGISTERS` (or `SYSTEM_MODE`, which
   also includes pointer authentication) with `BlockRuntime::run_with_system` and a
   `system::execution::Dispatcher`; the public API has no run method that supplies both a
   pointer-authentication context and a Dispatcher, so SYSTEM_MODE is the candidate profile.
   The 'pc is not inside registered code' failures are the loader's rewritten `svc #0x80`
   sites (167 of them) branching to a thunk page at `0x10416c000`, which the probe never
   registers, plus the probe registering only `__TEXT`. Plan (M.md section 5): register the
   right code, switch the probe to `SYSTEM_MODE`, add a host Dispatcher in the shim, run dyld's
   entry blocks, route `svc #0x80` to `trap::dispatch`, stop at the first unimplemented call.
3g. **Done, opt-in, measured:** the probe now registers the loader's trampoline page (address
   computed like `kernel/loader.cpp:1016-1019`) and runs the translator with Stela's
   `SYSTEM_MODE` profile (`0x79`: pointer authentication, AMX, system, system registers, full
   system; accepted by the public API). Result on the real dyld: 4963 of 5000 blocks translate
   at budget 5000 (was 4903) with 415 of them carrying a host-callback system exit; at
   budgets 30000 and 200000 the reachable set is exhausted at 18804 blocks (113871 instructions),
   18700 translated, 104 failed, 1425 with a system exit. Every previous failure group is
   gone. Two words remain undecoded, `0xd5900040` and `0xd5940000` (debug-class
   `msr`s, probably data decoded as code or never executed; not investigated). Nothing was
   executed: a translated system instruction only means the block exits to a host callback
   that does not exist yet.
3h. **Done, opt-in, measured; with a blocker:** the shim has a host-side `Dispatcher` and
   `idroid_exec_run_with_system`. `--exec-selftest` CASE 7 (`mrs`/`msr` of an Apple register,
   `isb`, two `CNTVCTSS_EL0` reads) and CASE 8 (unknown register must stop with a clear reason)
   pass on Stela's restricted `SYSTEM|SYSTEM_REGISTERS` profile (`0x30`). Two things do not work
   through Stela's public API as it stands, both found by running them: (1) with the full
   `SYSTEM_MODE` profile (`0x79`) `BlockRuntime::run_with_system` corrupts the engine's pinned
   host register (guest writes to X1 land in host RBP; the block is entered without the pinned
   wrapper), so CASE 7 fails there; (2) `run_with_system` has no pointer-authentication
   context, so a guest `pacibsp` stops with `PAUTH_REQUIRED` (CASE 9 prints that stop, not a
   PASS). arm64e dyld needs both pointer authentication and system registers, so the next
   step needs either a small change to Stela (a fork or a patch to review) or another route.
3i. **Done, opt-in, needs a patched Stela:** `x86/stela-patches/0001-pa-plus-system.patch`
   (against the GPL-2.0-or-later Stela-Mods checkout expected at `../stela-mods`; apply it
   there before configuring CMake, see `x86/stela-patches/README`) fixes both blockers from
   3h in 89 lines: FULL_SYSTEM blocks are now mapped through Stela's existing pinned-register
   wrapper, and a new `BlockRuntime::run_with_system_and_pauth` services pointer
   authentication and system registers in one run. With it, `--exec-selftest` prints CASE 1-10
   PASS under the exact `SYSTEM_MODE` profile (including a guest `mrs` of an Apple register
   followed by `pacibsp`/`autibsp`), and CASE 11 shows a corrupted signature failing
   authentication with the architecture's poisoned pointer. Stela's own engine tests pass on
   the patched copy (1967 unit tests and the integration tests, 0 failed; run with network
   access for dev-dependencies). Not checked: whether a newer upstream Stela already fixes
   this (the local copy is a shallow checkout and the agent had no network), and the licence
   of a binary built with the option ON and these patches, which still needs a human review
   before anything is distributed.
3j. **First real run, stops at a translator error (reproduced):** `ikernel --dyld-run ROOT
   [--budget N] [--log trap]` (translator option ON, patched Stela) maps `/usr/bin/true`, the
   real dyld, its trampoline page and a stack, registers 3 code ranges (819200 bytes) and runs
   dyld from its entry with the exact `SYSTEM_MODE` profile, fixed test pointer-authentication
   keys and SVC routing into `trap::dispatch` (that last part is written but has never been
   reached). Result: 0 SVCs, `stop=ERROR rc=-2 pc=0x104030384 error=invalid block native
   source map offset`: a Stela block-artifact validation failure (the first native source-map
   offset is 4, Stela expects 0), not a guest fault and not a kernel stub. Also found: the
   shared cache cannot be mapped yet because `loader::reset_and_map_shared_cache` reaches the
   aborting x86 stub `isa_compat::forget_all`, so the run goes without it; its 82 executable
   mappings total about 4.7 GB, which the shim's code registration would copy at least once.
3k. **Cause of the 3j stop found and fixed (Stela patch 0002):** `x86/stela-patches/0002-source-map-offset.patch`
   (5 lines, `stela-compiler/src/x86_64/block.rs`) resets the first source-map row of a
   system-profile block to native offset 0: the pinned-register live-in loads are emitted
   before the first row, so the compiler wrote offset 4 while the engine's validation requires
   0 when a block has no memory requirements. Experiments (agent R, the cache and profile
   were ruled out; reverting the 0001 pinned-entry hunk does not remove it): a fresh cache
   directory fails identically, the profile is part of the cache key, the probe never writes
   the cache, and reverting only the 0001 `aot.rs` hunk makes the run fault earlier. With 0001
   and 0002 applied, `--dyld-run` gets past `0x104030384` and stops at
   `FAULT signal=11 address=0xfffffc091 guest_pc=0x1040802e0`, which is inside the guest
   commpage (`vm::kCommpage = 0xFFFFFC000`): the commpage that `proc::exec_image` installs
   (`commpage::install()`) is not installed by `--dyld-run` yet. Next: install it. Still 0
   SVCs. New x86-only options `--cache-dir DIR` and `--features MASK`.
3l. **First answered system calls (reproduced):** with the commpage installed, Stela patch 0003
   (`x86/stela-patches/0003-block-exit-word.patch`: split a side exit's word into kind and
   skipped count before validating the kind), the portable kernel state `main.cpp` sets up
   initialised, the loader's fast-svc thunks turned back into plain `svc #0x80` (the thunk
   branches to native arm64 code), and `isa_compat::forget*` as no-ops in the translated build,
   `--dyld-run` runs the real dyld through 14 system calls, each answered by
   `idroid::trap::dispatch`: `MACH_ARM_TRAP_ABSTIME`, `task_self_trap`, `mach_reply_port`,
   `thread_selfid`, the platform call, `crossarch_trap` (twice), `_kernelrpc_mach_vm_protect_trap`
   (four times), `csrctl`, `fsgetpath` and `shared_region_check_np`, about 19800 translated
   blocks in 84 ms. It then stops with a host SIGSEGV (`address=0x1f0 guest_pc=0x10400ca44`)
   because the shared cache is not mapped, so `shared_region_check_np` returned a zero base and
   dyld dereferenced it. Next: map the shared cache (about 4.7 GB of executable mappings to
   register with the translator).
3m. **Shared cache mapped, 33 system calls (reproduced; the agent that did most of it timed out
   before writing a report, so the code was audited from its working tree):** `--dyld-run`
   now maps the real shared cache the way `exec_image` does (82 executable mappings, 4.7 GB,
   about 2 ms and 0.2 MB of resident memory: the loader mmaps the files, nothing is copied),
   registers dyld's code and the pages the run reaches lazily, models `TPIDR_EL0`/`TPIDRRO_EL0`
   reads, leaves the shared cache's `svc #0x80` sites in place (the fast-svc rewrite branches to
   native arm64 code, so it is skipped under `IDROID_X86_TRANSLATOR` in `loader.cpp`), and
   uses Stela patch 0004 (decode a FULL_SYSTEM block's terminal word with the system-mode
   decoder, so exclusives, tag and checked-pointer instructions are accepted). The run reaches
   173235 translated blocks and 33 system calls answered by `trap::dispatch` in about 0.35 s
   and 27 MB resident: `shared_region_check_np`, `getpid`, `_kernelrpc_mach_vm_map_trap`,
   `_kernelrpc_mach_vm_deallocate_trap`, `proc_info` among them. It then stops at
   `PointerAuthenticationPoisonedBranch` (a `blraaz` through register x8 inside the shared
   cache at `0x1804d472c`): a branch through a pointer whose authentication failed, with the
   fixed test keys. Next: find out whether the pointer was signed by the cache build or by the
   kernel at map time (`reserve_pacga_regions`, the dynamic region) and give the translated
   backend the same keys and signing the native run has.
3n. **Pointer-authentication model fixed, 301 system calls (reproduced; the agent timed out, so the code
   was audited from its working tree):** the stop of 3m was a `blraaz x8` in dyld itself (not in
   the cache) whose target, an unsigned pointer, failed authentication with the fixed test keys.
   The native design never authenticates addresses: `fwprep` rewrites the cache's executable
   mappings to plain forms (`tools/fwprep/cache.go` `plainPauth`), and `kernel/isa_compat.cpp`
   (`address_pac`) does the same on SIGILL for code outside the cache (PAC and AUT become NOPs,
   authenticated branches, returns and loads become plain ones). Stela patch 0005 adds
   `Context::with_address_keys_disabled` (with `Keys::disabled`) with exactly those semantics and
   the translated runtime now uses it (the generic key stays). With it `--dyld-run` runs 388323
   blocks and answers 301 system calls through `trap::dispatch` in 2.2 s and 69 MB resident:
   mostly `stat64` (131) and `_kernelrpc_mach_vm_protect_trap` (46), plus `openat`, `open`,
   `close`, `fcntl`, `dup`, `sysctl`, `__mac_syscall`, `shm_open`, `mach_msg2_trap`,
   `bsdthread_register`, `getentropy`, `mach_port_construct`. It then stops on a guest
   `brk #0xb001` at `0x18555a4f4` (software breakpoint in the shared cache, called from
   `0x185552cbc`): a deliberate crash of the guest, not a translator failure. Next: find which
   libsystem/dyld check that is and which of its inputs came from a kernel answer that differs
   from the native run (compare the trap log with a native arm64 run of the same root).
3o. **The abort was the harness, and the guest now exits (reproduced):** the `brk #0xb001` was a
   lock-owner assertion in the shared cache: it compares the lock word with the thread's port
   name (`x18+24`, the thread pointer the kernel hands out) and the harness had passed a dummy
   port, `0x1234`, whose low bit is clear; real Mach port names of `kobject_port` end in `3`
   (`kernel/ipc.cpp:320`), so a real one passes the same check. No syscall answer was wrong. The
   x86-only harness now does what `exec_image` does for state: real `record_exec_image`,
   `g_exe_path`, the dyld image-info record, a real `ThreadHost` and a real IPC thread port
   (`exec_stub_x86_64.cpp` returns the main `ThreadHost` from `current_thread()`). With that,
   `--dyld-run` on `/usr/bin/true` runs about 590000 translated blocks and 458 system calls
   (3 s, 103 MB resident) and ends with the guest's own `exit(0)` system call, answered by
   `trap::dispatch`: `stat64` x131, `_kernelrpc_mach_vm_protect_trap` x86, `gettimeofday`,
   `sysctl`, `mach_msg2_trap` x12, `access`, `open`, `mprotect` and others. That the program's
   own code ran to its exit, not just dyld failing with status 0, is not yet shown; the next
   step runs a program whose output can be seen.
3p. **Real programs run with visible output (reproduced):** `ikernel --dyld-run ROOT --exe PATH
   [--budget N] [-- ARGS...]` (x86-only) builds argv, a small fixed environment and the apple
   strings with `loader::build_stack` as `exec_image` does, leaves guest fds 0-2 as the host's
   (the guest's `write` goes through the real `bsd` write path), moves the harness's own
   diagnostics to stderr, and prints `guest_exit: status=N` from a hook in `proc::on_exit`
   (guarded by `__x86_64__`). On the translated backend, with the shared cache, the macOS 27
   programs `/bin/echo hello world` (prints `hello world`), `/bin/pwd` (`/`), `/bin/hostname`,
   `/bin/date`, `/bin/ls /` (the root's directory listing) and `/bin/cat /etc/hosts` all run to
   `exit(0)` in 2 to 10 s each and about 100 MB resident, 460 to 510 system calls and 0.7 to 1.2
   million translated blocks. `/bin/sh -c 'echo from sh'` stops inside `execve` at the aborting
   stub `guest_signals_on_exec`, and `/bin/zsh -c 'echo from zsh'` at `sigaction` in
   `guest_sigaction`: the signal subsystem is the first one missing on this backend. Also done:
   FPCR and FPSR reads and writes in the shim's system-register dispatcher, and no-op
   `threads_retired_reset` and `probes_enable` in the translated build.
3q. **Signal state and execve; sh and zsh run (reproduced):** `kernel/signals_state_x86_64.cpp`
   (x86-only, compiled with `IDROID_X86_TRANSLATOR`) implements the signal stubs as plain state
   with the semantics and data layouts of `signals.cpp` (`sigaction`, `sigprocmask`,
   `sigaltstack`, the caught/pending queries, `set_mask`, `reset_default`, `on_fork`, `on_exec`;
   caught handlers are not installed on the host because nothing is delivered). Delivery is not
   implemented: `guest_sigsuspend` and `guest_sigreturn` still abort, and a `kill()` of a caught,
   SIGKILL or SIGSTOP self signal stops with `stop=SIGNAL_DELIVERY kind=... signal=N` instead of
   faking it (`proc.cpp`, guarded). `execve` re-enters: under `IDROID_X86_TRANSLATOR`
   `proc::exec_image` does the native image, stack, thread and signal setup and hands the new
   dyld entry, stack pointer and headers to the run loop, which restores dyld's `svc` sites,
   destroys the old runtime, creates a fresh one, registers the new image's code ranges and
   continues. Reproduced on the translated backend: `/bin/sh -c 'echo from sh'` prints `from sh`,
   `/bin/zsh -c 'echo from zsh'` prints `from zsh`, `sh -c 'pwd; echo $0'` prints `/` and
   `/bin/sh`, `zsh -c 'echo $ZSH_VERSION'` prints `5.9`, all with `guest_exit: status=0` (about
   600 to 1000 system calls, 2 to 2.8 million blocks each). Next: `fork` and `wait4`, then
   threads and Mach messaging, then delivery of caught signals.
3r. **fork, wait4, pipes (reproduced):** a host `fork(2)` of the (single-threaded) translated
   ikernel is enough for guest `fork`: guest memory, translated code, the runtime object, the
   pointer-authentication context and the run loop are all ordinary process memory, copied on
   write; no Rust frame is live across the fork because system calls are answered in C++ after the
   runtime call returns. `probes_before_fork`/`probes_after_fork` are honest no-ops here (no
   probes can be configured); the shim now remembers the process that created a runtime so a
   forked child that execs does not delete its parent's cache directory; the harness prints
   `guest_exit: status=N` only in the root process, which first waits for its children; and
   `sigreturn(NULL, UC_RESET_ALT_STACK)` (used by libc on exit) is handled as state. Reproduced:
   `sh -c 'ls /Users; echo done'`, `sh -c 'echo a | cat'` (pipe and two forks),
   `sh -c '(echo sub; exit 3); echo status=$?'` (prints `status=3`),
   `zsh -c 'echo hi; /bin/echo from-child'` and `sh -c 'sleep 1; echo slept'` print the expected
   text with `guest_exit: status=0`. `zsh -c 'echo one | /bin/cat | /usr/bin/tr a-z A-Z'`
   prints `ONE` from its children and then the shell aborts in `guest_sigsuspend`: zsh installs a
   caught SIGCHLD handler and waits for it, so delivery of caught signals is the first missing
   subsystem on this path.
3s. **Survey of 30 root programs and a generic pointer-authentication key (reproduced):** of 30
   programs run with `--dyld-run` (budget 16000000), 21 reach their own exit status (including
   `uname -a`, `whoami`, `stat`, `wc`, `head`, `sort`, `grep`, `awk`, `sed`, `env`, `hexdump`,
   `perl`, `test`; `false`, `xargs --version` and `ps` exit 1 by their own behaviour), 1 stops in the
   stub `create_host_thread` (`id`), 2 `sysctl -n` queries exit 1 (`couldn't find format of oid`),
   and 6 stopped in the translator with `PointerAuthenticationGenericKeyUnavailable` at a `pacga`.
   The last group is fixed: the translated pointer-authentication context now gets a host-random
   generic (PACGA) key from `getrandom`, as the native backend does in `isa_compat.cpp`, through
   Stela's existing `Keys::with_generic_words`; address keys stay disabled. After the fix
   `sw_vers` and `ruby` and `plutil` advance and stop at thread creation (`create_host_thread`),
   `python3` (the xcode-select stub) and `defaults` and `launchctl` run to their own exit. Thread
   creation is now the first missing subsystem for the most programs (`id`, `sw_vers`, `ruby`,
   `plutil`); `sysctl` oids (`hw.ncpu`, `kern.osversion`) are the next data gap.
3t. **Decision record: native x86_64 backend versus the translated one (research, no code).**
   A header scan of the macOS 27.2.1 root (cpu types only, no content) found 4302 Mach-O files with
   an x86_64 slice (4243 universal, 59 thin), among them `/bin/echo`, `/bin/sh`, `/bin/ls`,
   `/usr/lib/dyld`, `/usr/bin/id`, `/usr/bin/sw_vers` and `rosetta/oahd` (checked again by hand on
   eight of them), but `/sbin/launchd` and the `WindowServer` binary have no x86_64 slice. The root
   holds only `dyld_shared_cache_arm64e*`: there is no x86_64 shared cache and the Rosetta
   cryptex that would hold one is not in the tree `fwprep` extracts, so an x86_64 slice cannot run
   there without a library cache that is not at hand. Apple's public `index-27` update catalog lists
   macOS 27.0-27.3 and the metadata read lists Apple-silicon models only. The other projects
   (hao, anathema, liberator) put macOS 27 on Intel by translating arm64e programs, and anathema
   also reuses the Rosetta cryptex's x86_64 shared cache and an ahead-of-time recompiler for 1010
   programs. Conclusion: a native-only x86_64 backend cannot start macOS (no x86_64 `launchd`);
   at most a hybrid, native for the x86_64-slice subset once a Rosetta cache is obtained, plus
   translation (runtime, as now, or ahead of time) for the arm64e-only programs. The translated
   backend stays the main path; steps for thread creation and signal delivery come first.
   Estimates for a native backend (4-6 engineer-months to run a shell) are an agent's, unmeasured.
3u. **Guest threads on the translated backend (reproduced):** `create_host_thread` is now a real
   `pthread_create` (with the same blocked signal set as the native one). The translator's block
   runtime is not `Send`/`Sync`, so every guest thread builds its own runtime, thread context and
   pointer-authentication context on its own host thread; guest memory is the same address space,
   so only the translated code caches differ. The code ranges a thread may run are kept in one
   mutex-protected registry that each new thread replays into its runtime; the fault and
   `sigsetjmp` state is per thread, and the block budget of `--budget` is shared. Reproduced:
   `id` prints its `uid=0(root) gid=0(wheel) groups=...` line, `sw_vers` prints
   `ProductName: macOS`, `ProductVersion: 27.2.1`, `BuildVersion: 26B131`, `plutil -p` of the
   system version plist prints it, all with `guest_exit: status=0`; the earlier programs, the
   self-test (CASE 1-10 PASS, CASE 11 AUTH_FAILED) and the probe (4963/37) are unchanged. The audit
   found that the option-OFF x86_64 build stopped linking (`threads_retired_reset` had lost its
   stub there); fixed, both build modes link. Still missing: delivery of caught signals,
   `ruby -e` (passes thread creation, did not finish in 16M blocks), `sysctl` oids, Mach
   messaging between processes, `launchd`.
3v. **The Rosetta cryptex is in the same IPSW (metadata checked):** the central directory of
   `UniversalMac_27.2.1_26B131_Restore.ipsw` (1602 entries) lists `141-12278-177.dmg`, 6484393984
   bytes (5603116640 deflated); the build manifest of an agent names it as `Cryptex1,RosettaOS`.
   `fwprep` reads only the OS and App cryptex today. Nobody has downloaded or opened it yet, so
   whether it holds an x86_64 shared cache is unverified.
3w. **Caught signals on the translated backend (reproduced):** host signals only mark a signal
   pending; the translated run loop delivers it at a system-call boundary (and when
   `sigsuspend` wakes) by building the Darwin arm64 signal frame on the guest stack with the same
   layout as the native code, and `sigreturn` restores a real frame: x0..x28, fp, lr, sp, pc, the
   condition flags, v0..v31, FPSR/FPCR, the signal mask and the alternate-stack flag (two small
   register accessors were added to the shim). A self-directed `kill` of a caught signal is
   queued instead of stopping. Reproduced: `zsh -c 'echo one | /bin/cat | /usr/bin/tr a-z A-Z'`
   prints `ONE`; `sh -c 'trap "echo got" USR1; kill -USR1 $$; echo after'` prints `got` then
   `after`; `sleep 1; echo slept`, the zsh child, `id`, `sw_vers` and the pipe still print the
   expected text, all with `guest_exit: status=0`; both x86_64 build modes link; the self-test
   (CASE 1-10 PASS, CASE 11 AUTH_FAILED) and the probe (4963/37) are unchanged; on arm64
   `ikernel` links and the preprocessed output of the portable files is identical. Asynchronous
   delivery in the middle of translated code is not done (delivery happens at the next system
   call). A parent-only SIGSTOP/SIGKILL of a caught-signal self-kill still stops honestly.
3x. **sysctl oid format and name (reproduced on the translated backend, shared code):** the
   `sysctl` tool failed with `couldn't find format of oid` because `kernel/bsd_sysctl.cpp` answered
   only `sysctl.name2oid` (mib 0,3); the `sysctl.oidfmt` (0,4) and `sysctl.name` (0,1) requests got
   ENOENT. This is not specific to the translated backend: the same code serves the native arm64
   backend, which was NOT run for this change (it builds, and the only preprocessed difference on
   arm64 is this file). The two new branches reply from the existing OID table (kind
   `CTLTYPE_* | CTLFLAG_RD` plus a one-letter format `I`, `Q`, `A` or `S` taken from the entry's
   value type; the name of the entry), and unknown oids still return ENOENT. Reproduced:
   `sysctl -n hw.ncpu` prints `8`, `-n kern.osversion` prints `26B131`, `kern.hostname` prints
   `kern.hostname: Mac`, an unknown oid exits 1; `ps` still prints only its header (the process
   list oid is empty, not changed). Self-test, probe, `id`, the pipe and both build modes
   unchanged.
3y. **First run of `/sbin/launchd` on the translated backend (reproduced, stops at ignition):**
   with the harness `--dyld-run ROOT --exe /sbin/launchd` the real arm64e launchd runs about 1100
   system calls on its main thread, creates workqueue threads, runs `posix_spawn`, `wait4`, Mach
   messages and file-system setup, then a worker thread calls `reboot(0xc00)` and the run ends
   with `guest_exit: status=82`. The first failure before that is in the ignition step: launchd
   reads `kern.bootuuid` (the kernel table has no such entry), then opens `/System/Volumes/Preboot`
   with an empty path and gets ENOENT; opening `/dev/console` gives EACCES on this host. No value
   was invented. Three small gaps were fixed, all in x86-only files: the harness started launchd
   as pid 100 (it aborts unless it is pid 1, as the native start does), the crash and frame
   logging functions aborted the host on x86_64, and launchd as pid 1 redirects the host's stderr
   to /dev/null, which hid the harness log (the harness now logs through a private descriptor).
   Not done: stops 4 to 10 were not reached; whether the native arm64 backend gets past the same
   ignition step by another path was not checked; the harness does not call the device
   initialisers that `main.cpp` calls before the first exec.
3z. **Why the launchd stop is probably a harness gap, not a missing `kern.bootuuid` (analysis,
   one change deliberately NOT merged):** agent L2 read the native source and found that native
   provides no `kern.bootuuid`, no boot-group directory under `/System/Volumes/Preboot` and no
   `/dev/console` handling either, yet the native macOS in Docker does get past launchd's ignition
   step (the native log shows `libignition: preboot: ignition failed: 2` and launchd goes on).
   So the same root cannot be what makes the translated run reboot. What the harness lacks is what
   `kernel/main.cpp` does before the first exec: `iokit::init_panel_power()`, `battery::init()`,
   `sensors::init()`, `wifi::init()`, `iokit::init()`, `iokit::init_input()`,
   `gpu::write_corevideo_alignment()`, the signal handlers and the seccomp filter. launchd's
   ignition reads the boot information from the IO registry, so a run without `iokit::init()` is
   not comparable. L2's patch that makes `kern.bootuuid` return a random per-boot UUID (shared
   code, reproduced on the translated backend: the oid read succeeds, launchd then looks for
   `Preboot/<uuid>` and fails there) was not merged: on native the oid reads ENOENT today and
   launchd continues, and a value could push native launchd onto the failing branch, which would
   risk the working macOS guest. Next: give the harness the same initialisation as `main()`.
3aa. **launchd keeps running and starts its helpers (reproduced; both parts are needed):** the
   harness got `--init-devices` (the device and registry initialisation `main()` does before the
   first exec; the seccomp filter and the native signal handlers are left out on purpose: the
   filter traps by host address range and the translated backend installs its own signal
   handlers), and an `exec` on a secondary translated thread (launchd spawns its helpers from a
   worker thread) now restarts the translator runtime for the new image instead of aborting.
   Measured with `--dyld-run ROOT [--init-devices ...] --budget 40000000 --exe /sbin/launchd`:
   without `--init-devices` launchd still ends with `reboot(0xc00)` (exit 82, one `posix_spawn`);
   with it there is no `reboot`, launchd issues 24 `posix_spawn` calls and 22 children run
   translated code (`/sbin/mount`, `init_data_protection`, `usermanagerd`, `xpcroleaccountd`,
   `tzinit`, ... by path), until the block budget ends the run. The earlier ignition error
   (`ignite() returned 2`) is still printed, as on native. Not known: whether the children exit
   cleanly (only pid 1's exit is logged), and why the host process aborts (exit 134) when the
   block budget ends the run; both are next. Self-test, probe, `echo`, `sh`, the zsh pipeline,
   `id`, `sw_vers`, `sysctl` and both build modes are unchanged; arm64 preprocessed output
   differs only in this x86-only file.
3ab. **launchd run ends cleanly; the helper processes can be listed; the bootstrap port is
   missing (reproduced):** the host abort at the end of a `--dyld-run` was not a teardown
   problem: a secondary translated thread reached the block budget, the loop had no branch for
   that reason and called `abort()`. A budget stop now prints a summary (`harness: block budget
   exhausted`), stops the other guest processes and exits with status 3; every other stop
   reason (a real guest crash or error) is unchanged. The harness now logs the exit of every
   guest process (`guest_process_exit: pid path exit signal`). Measured with
   `--dyld-run ROOT --init-devices ... --budget 120000000 --exe /sbin/launchd`: exit status 3
   after about two minutes; 42 guest processes exited, none by a signal; 16 with status 0,
   25 with status 1 (24 forked children of `/usr/libexec/dirhelper` and
   `/usr/libexec/sysstatuscheck`) and `/usr/libexec/prng_seedctl` with status 12; two helpers
   (`auearlyboot`, `aidearlyboot`) were still running at the end (counts vary a little from run
   to run: an agent run with trace logging counted 17 and 25). The first child to fail,
   `dirhelper`, called `chroot` and got ENOSYS: the portable syscall table has no handler, so
   this is shared code and was not changed. The main open problem: every child's
   `task_get_special_port(TASK_BOOTSTRAP_PORT)` returns the null port name and no bootstrap
   check-in answer from launchd was seen, so no Mach service of macOS can be looked up yet.
   Next: find out why the bootstrap port is null in the translated processes.
3ac. **Bootstrap port of the helper processes (analysis, no code change):** in the launchd run
   every early-boot helper reads `task_get_special_port(TASK_BOOTSTRAP_PORT)` as the null port.
   Source reading (agent L5b; not measured on native): the Mach state is in a shared arena, a
   spawned child copies its parent's special ports, and the port-action block of `posix_spawn`
   is applied before the child runs, so the translated backend does this the same way as the
   native one. launchd itself clears its own task bootstrap port, registers a receive port as
   host special port 22, and spawns all observed helpers without port actions, and
   `kernel/ipc.cpp` (shared with arm64) has no fallback from a null task bootstrap port to host
   special port 22. So the null value is not x86-specific, and it is not shown to matter yet:
   the helpers seen so far (`mount`, `init_data_protection`, `dirhelper`, `tzinit`, ...) are
   early-boot tools that may not need a bootstrap port, and launchd had not started its job
   daemons within 120 million blocks (about two minutes). Not changed: a fallback in shared
   code would alter native behaviour and was not tried. Next: a much longer run to see which
   processes launchd starts after its early-boot stage and what they ask for.
3ad. **launchd starts the launch daemons (reproduced in part; first long run):** `--dyld-run`
   now accepts `--log load` (it only knew `trap`), which prints one line per `exec` without the
   system-call trace. Agent L6 ran launchd for about 110 seconds with a persistent translation
   cache (`--cache-dir`, warm throughput about 2.9 million blocks per second on a 5-million-block
   run). After the early-boot helpers launchd ran `/usr/libexec/xpcproxy` (18 execs, spawned with
   a port action that carries the bootstrap port, so the null bootstrap port of step 3ac is the
   early-boot tools only) and then daemons by path: `logd`, `configd`, `notifyd`, `syslogd`,
   `opendirectoryd`, `securityd`, `diskarbitrationd`, `XProtect`, `UserEventAgent`, `smd`,
   `logind`, `aslmanager`, `idroid-dns`; no `WindowServer` and no `mDNSResponder` yet. Reproduced
   here: the option works (a 30-million-block run prints 12 exec lines). Not reproduced: the
   daemon list. Problems seen and not fixed: `init_featureflags` printed `shm_open failed: 17`
   and then hit a `brk #1`, which the translated secondary-thread loop turns into a host
   `abort()` instead of a guest crash with a signal; the long run ended with exit 134 for a
   reason not found; when a forked child reaches the block budget first, the harness kills the
   others and the run exits with 137 instead of 3. Mach service names are not visible in the
   logs.
3ae. **Guest crashes become guest signals; stale shared memory; deterministic budget exit
   (audited, first two partly reproduced):** the translated backend no longer calls
   `std::abort()` when the guest causes a stop. A `brk` (the translator reports it as a system
   failure with a software breakpoint) becomes SIGTRAP, other unsupported system instructions and
   unsupported or pointer-authentication stops become SIGILL, floating-point exceptions SIGFPE,
   poisoned, unaligned or non-canonical accesses and host SIGSEGV/SIGBUS at a guest pc become
   SIGSEGV/SIGBUS. A handler gets the Darwin arm64 frame (step 3w); without a handler the process
   ends with that signal through the usual exit path like `trap::guest_crashed`, so its parent
   sees it signalled. `abort()` stays for translator and harness failures. The `brk #1` of
   `init_featureflags` ended as `signal=5` in the agent's run (agent report, not reproduced here).
   The `shm_open ... failed: 17` that led to it was a leftover object in the host shared-memory
   directory of the root: the native boot empties it (`kernel/main.cpp`), the x86 harness did not;
   it now does, and in my reruns of 60 million blocks (twice) there was no `shm_open failed`.
   The budget exit is deterministic: a forked child that reaches the budget signals the root
   harness process (SIGRTMIN), which kills the other guest processes and exits 3; my two reruns
   exited 3 with no orphan host processes (before: 137 once). The exit 134 of step 3ad is
   explained by the `abort()` on that `brk` (agent's reading; a 400-million-block rerun was not
   done). Only x86-only files changed; arm64 preprocessed output is identical for the other 47.
3af. **Long launchd run on the fixed harness: two open translator-side faults (agent L8's report;
   patch empty, standalone SIGILL reproductions are the agent's, not rerun here).** Correction
   of 3ae: the exit 134 is **not** explained by the `brk` abort. With step 3ae in place the root
   harness process (pid 1) again died with SIGABRT after about 112 seconds (exit 134, no
   `stop=` line, no `dyld_run_summary`), so the cause is still unknown; stderr of the guest is
   `/dev/null` and the candidate abort paths in the x86 harness print nothing. Second, two
   daemons end with host SIGILL: `centaurid` (pid 48) and `logind` (pid 61), reproduced alone with
   `--exe` (exit 132 after about 3.6 and 2.8 million blocks). Under gdb the fault is a `ud2` in
   generated code right after the block epilogue; Stela emits `ud2` for guest-check recovery
   sites (`GuestCheck`), and the x86 harness only installs SIGSEGV and SIGBUS handlers, so the
   process just ends and the guest pc and instruction word are not known. Both processes had
   only `mach_absolute_time` traps (Mach trap -3) before, so this is not a missing system call.
   The launch daemons started, in order after the early-boot helpers: `xpcproxy` (16 times),
   `BootCacheControl`, `centaurid`, `smd`, `UserEventAgent`, `logd`, `idroid-dns`, `syslogd`,
   `diskarbitrationd`, `notifyd`, `XProtect`, `configd`, `securityd`, `opendirectoryd`, `logind`,
   `aslmanager`, `logd_helper`; no `WindowServer`, no `mDNSResponder`, no Mach service name
   visible in the logs.
3ag. **The SIGILL is a tagged pointer; the abort was a missing function (audited, partly
   reproduced):** (1) a Stela guest check fails (`ud2`) when a block touches a pointer whose top
   byte is set: in `centaurid` the instruction is `stp w8, w19, [x0]` at guest pc `0x180430540` with
   `x0 = 0x800000034bfb3cd0` (agent report; the same guest pc and instruction word appeared in
   my own run). The block runtime's range check runs with the top byte kept and never reads the
   top-byte-ignore setting of the translation control register, so it rejects the tag; Stela's
   other engine (`Machine`) has a variant that strips it. Native hardware ignores the byte, so
   this is a translator gap, not a guest bug. A new Stela patch (0006) and shim function map a
   host fault address to the guest pc and word, the harness now catches the host SIGILL, prints
   `stop=GUEST_CHECK ...` and delivers a guest SIGSEGV. (2) The root abort was
   `idroid_guest_store32` being a stub that aborts on x86 (called from `bsd_misc.cpp` after
   `fileport_makeport`); `idroid_guest_store32` and `idroid_guest_cas32` now exist for the x86
   backend (`process_vm_writev`, `process_vm_readv` plus a host atomic compare-exchange, same
   return values as the native entry.S versions). My rerun of launchd with 450 million blocks
   ran more than 500 seconds with the root alive and no `not implemented` line (before: dead at
   112 seconds); it did not reach the budget before the wall limit. In that run the same guest pc
   `0x180430540` ended `centaurid`, `logind` (three times), `smd`, `configd`, `tccd`, `XProtect`,
   `auearlyboot` and `aidearlyboot` with signal 11, so one library routine and one cause stop
   many daemons. Next: make the block runtime strip the top byte.
3ah. **Top-byte-ignore in the block runtime (audited; WindowServer is started for the first
   time):** Stela patch 0007 gives `BlockRuntime` a top-byte setting (it was always "kept"), makes
   every place that builds block options use it (block discovery, ahead-of-time preparation, the
   fault diagnosis of 3ag) and binds it into the translation-cache identity; the shim selects
   `TopByte::Lower` (the equivalent of the top-byte-ignore bit for low addresses) for the system
   mode runtime. `CASE 11` (a classic poisoned pointer with a non-zero top byte) still ends as an
   authentication failure, which was the risk of this change. In my audit `centaurid` ends with
   exit 0 (three further runs: exit 0 each), and in the agent's runs `logind` passes the old
   guest pc `0x180430540` and later ends at a `brk #1` (signal 5), and `centaurid`, `XProtect`,
   `auearlyboot` and `aidearlyboot` end cleanly. In a 19-minute launchd run (killed, budget not
   reached) the agent saw `WindowServer` exec'd and these still dying with signal 11: at guest pc
   `0x1858de3c4` (`sub sp, sp, #32`; `backgroundtaskmanagementd` 14 times, `iconservicesd`,
   `XProtectPluginService`, `WindowServer` 4 times, `runningboardd`, `nehelper`, `lsd`) and at
   `0x185555f04` (`ldr x6, [x1], #8`), the fault addresses lying in a guest reservation with no
   access rights (the agent could not tell a real guest access from a translator gap); one
   `invalid block native source map offset` stop in `tccd`. In one of my audit runs of
   `centaurid` a host fault appeared once: `stop=FAULT_IN_TRAP signal=11 address=0x0` with the
   host address inside `idroid::shm::Lock::lock()` (shared code, a null dereference) after a
   `mach_msg2_trap`; three reruns did not repeat it, so it is intermittent and open. Tagged
   pointers are still not untagged in shared syscall code (`gp<>`, `range_in_guest`); none was seen
   in the logged arguments of `centaurid` and `logind`.
3ai. **The signal-11 daemons were a harness bug; zero-length instructions (audited, partly
   reproduced):** the host fault handler of the x86 harness jumped out on every SIGSEGV, while the
   native handler (`kernel/signals.cpp`) first tries three hooks that make guest memory accessible
   on demand: `vm::write_held`, `memobj::on_remote_fault` and `memobj::handle_write_fault`. The
   two fault addresses seen before (`0x410000030`, inside the remote-map window, and
   `0x50115432c`, in a copy-on-write snapshot page) belong to those mechanisms, so the daemons
   were killed for first-touch faults the native backend serves. The harness now calls the hooks
   first and resumes the instruction when one handles the fault, and the `stop=FAULT` line also
   prints the guest sp and x0..x3. Agent report: `lsd` ran its 40 million blocks with no stop,
   and a launchd run showed no `stop=FAULT` in 303,000 lines. Second, Stela patch 0008: an
   instruction that emits no native bytes (`mov x19, x19` on the pinned register) gave two source
   map rows the same native offset and the check "invalid block native source map offset" refused
   the block (`tccd`); the patch emits a one-byte nop for it, and `tccd` passed that point in a
   90-second standalone run (agent report). My audit runs: `centaurid` exits 0 again; one run of
   `lsd` ended with signal 5 at the `brk #1` at guest pc `0x180620544` (the same pc as the
   `init_featureflags` trap of step 3ae), while the agent's 40-million-block run of `lsd` did not,
   so that is not deterministic and is open; the intermittent `stop=FAULT_IN_TRAP address=0x0`
   inside `idroid::shm::Lock::lock()` appeared in two of six `centaurid` runs (same guest pc
   `0x180547c20`, about 10 million blocks), without changing the exit status; not understood. A
   `logd` stop at a `wfe` instruction (`0xd503205f`, reported as signal 4) is open too. Neither
   450-million-block launchd run reached the budget.
3aj. **Second route: an Intel guest that runs natively on an x86_64 host (facts, audited).** The
   macOS 27.2.1 guest of this project is arm64, so on x86_64 every guest instruction has to be
   translated (steps 3a-3ai) and that costs speed. Another route runs a macOS built for Intel
   directly on the host CPU, with `ikernel` standing in for the kernel as on arm64. Apple's
   recovery service still serves an Intel macOS 26 to `macrecovery.py` (Acidanthera, MIT): the
   `Mac-27AD2F918AE68F61` board returned macOS **26.6.2, build 25G83** (not 27; `boards.json`
   lists 26.7.1 as that board's newest), a 960 MB `BaseSystem.dmg` whose chunklist verified. `7z`
   extracts its HFS+ volume (35 absolute symlinks need recreating): 50,364 files, 2.3 GB, with
   `/usr/lib/dyld`, `/sbin/launchd`, `/bin/sh`, `/usr/libexec/xpcproxy`, `WindowServer` and
   `dyld_shared_cache_x86_64` (+`.01`) as x86_64 Mach-O. I checked on the x86 machine: file types,
   version, 168 `syscall` instructions in dyld, file count and size. The tree is Apple data, kept
   only on that machine, never committed. What an agent read from it (mnemonics and numbers only):
   guest system calls are the `syscall` instruction with the class in `eax` (`0x01` Mach traps,
   `0x02` BSD, `0x03` machine; `sysenter` and `int 0x80` do not occur in dyld or libsystem_kernel),
   the fourth argument moved from `rcx` to `r10`, errors flagged in the carry flag; the commpage is
   addressed as `0x7fffffe00000` + small offsets (`0x10`, `0x1e`, `0x44`, `0x50`, `0xc0`, `0x100`
   in dyld); the thread base is set by machine call `0x3000003` (`__thread_set_tsd_base`) and
   dyld reads `%gs:`; `__bsdthread_register` is BSD call `0x16e`; dyld is a static non-PIE
   `DYLINKER` with `__TEXT` at `0x0`, started by `LC_UNIXTHREAD` (`rip 0x4e50`), while launchd and
   the apps are PIE with `LC_MAIN` and `__TEXT` at `0x100000000`; the cache maps at
   `0x7ff800000000` and `0x7ff900000000`. Linux `mmap_min_addr` is 65536, so dyld cannot sit at
   `0x0` without a slide. Not known yet: whether a native run reaches a desktop at all (the
   Metal path of this project is built for the arm64 guest), what an Intel guest needs from a GPU
   device, and the cached libsystem_kernel versus the standalone copy. This is a different guest
   (26.6.2 Intel, not 27.2.1), so it complements the translated route and does not replace it.
3ak. **Native probe: the Intel dyld runs on the host CPU and its system calls are trapped (audited).**
   `x86/native-probe/` (new, own Makefile, not part of the ikernel build; a static non-PIE program
   in plain C) is a first experiment for the native route of step 3aj. It maps the Intel `dyld`
   from the macOS root at a slide base (`0x7ff600000000`, since its own base 0 is below
   `vm.mmap_min_addr`), applies the chained rebases itself (1961 pointers, no binds; dyld also
   calls its own fixup routine, so the double application is not understood yet), maps `/bin/echo`
   at `0x100000000`, builds the kernel-style start stack from what dyld's start code reads, maps a
   commpage with only the timebase fields at `+0x50` filled (without them dyld spun in
   `mach_absolute_time`), installs a seccomp filter that traps every system call issued outside
   the probe's own text, and jumps to dyld's entry. Findings: the kernel does deliver SIGSYS for
   Darwin numbers such as `0x2000003` (above the Linux table size), with the full number in
   `si_syscall` and in the saved `rax`, all six arguments including `r10` intact, and the saved
   `rip` after the `syscall`; so the trap needs no ptrace. dyld then issued three calls:
   `task_self_trap` (Mach `0x1c`), `mach_reply_port` (Mach `0x1a`) and `__thread_selfid` (BSD
   `0x174`), all answered with the failure convention (carry set, `rax` 78), and died at
   `dyld+0x2fe9`, `movq %gs:0x8,%rax` in its error path, because the thread base was still 0:
   the call that sets it (machine `0x3000003`) comes only after `__thread_selfid` succeeds. I
   rebuilt the patch on a clean copy on the x86 machine and reproduced the self-test and this
   exact stop in both rebase modes. Not done: real answers for those calls, anything past the
   first three, the shared cache, `echo`'s own run.
3al. **Native probe, second round: dyld reaches the shared cache (audited).** The probe in
   `x86/native-probe/` now answers what the Intel dyld asks for and gets much further. Added
   answers (each as the real kernel's visible behaviour requires, from reading the disassembly
   after the stub): Mach traps for the task, reply and host ports and for virtual memory
   allocate/map/deallocate, machine call `0x3000003` (sets the thread base with
   `arch_prctl(ARCH_SET_GS)`), and BSD `getentropy`, `open`/`openat`/`stat`/`fstat`/`read`/
   `pread`/`write`/`close`/`dup`/`lseek`/`mmap`/`munmap`/`mprotect`, `getpid`, `issetugid`,
   `sigprocmask`, `sysctl` (name lookup plus a small table), `fcntl` (path query and the
   code-signature registration of the cache), `__shared_region_check_np` and
   `__shared_region_map_and_slide_2_np` (maps the nine mappings dyld names from the two cache
   files). Guest paths are resolved inside the root and refused if they escape it. Findings
   along the way: pre-applying the chained rebases (round one) crashes dyld, so the loader now
   leaves them to dyld; dyld refuses a cache unless the file size it reads through `fcntl` equals
   the signature extent; and it warns "mapped cache does not contain dynamic config data". The
   run now reaches 110 trapped calls and stops at `dyld+0x13ebc` (`callq *(%rax)`, fault address
   `0x4004006e310`), a pointer read from the cache that is probably not slid yet; that cause is
   not verified. I rebuilt the patch on a clean copy on the x86 machine and reproduced 110 calls
   and this stop twice.
3am. **The macOS 27 Intel kernel is obtainable and boots as far as the platform panic
   (audited).** Anathema's pipeline pins Apple's Kernel Debug Kit 26C60, a GitHub release asset
   (`dortania/KdkSupportPkg`), 1,258,773,035 bytes, no login. An agent downloaded it, the sha256
   matched the pin, and the unpacked `System/Library/Kernels/kernel` is a Mach-O x86_64 file of
   21,147,584 bytes whose sha256 starts `7c4084c5069889d7a343` (as the pin records) and whose version
   string is `Darwin Kernel Version 27.3.0 ... xnu-13432.61.2~6/RELEASE_X86_64`; I re-checked hash,
   size, type and version on the x86 machine. With anathema's own loader (built there) and a
   200 MiB ESP image holding the kernel and the 65 KDK kexts, QEMU 8.2.2 with OVMF, software
   emulation, started xnu 27.3, which initialised its virtual memory and I/O Kit and panicked at
   about 2 s with `Unable to find driver for this platform: "ACPI"`, as expected because the project's
   own `AnathemaACPIPlatform` kext was not in that image. Not reached: a root volume or a desktop.
   Blockers recorded by the agent: the project's Linux pipeline wants about 170 GB free (this
   machine has 46 GB) and an 18 GB or larger installer from Apple's public catalog; its kext build
   needs the Apple SDK headers, whose download asks for the SDK licence; and hardware
   acceleration failed (`KVM_CREATE_VM` returned EBUSY, cause not diagnosed), so every boot ran
   under emulation. This route needs a machine with the disk and working KVM; it does not use
   `ikernel`.
3an. **Scope decision: no macOS virtual machine.** The owner asked for the port to stay in the
   style of this project: `ikernel` stands in for the kernel as an ordinary Linux program and the
   macOS user space runs on the host CPU, either translated (steps 3a-3ai, the arm64 27.2.1
   guest through Stela) or natively (steps 3aj-3al, the Intel user space through
   `x86/native-probe`, to become an `ikernel` backend). Booting Apple's own kernel in a virtual
   machine (the route of step 3am, and of projects such as anathema) is therefore out of scope
   and is not pursued. Step 3am stays as reference material only: the Intel kernel of macOS 27.3
   (from the Kernel Debug Kit) and the Intel macOS 26.6.2 root are used to read the system call
   ABI, the commpage and the dyld layout, not to run a guest kernel.
3ao. **Native probe, third round: the shared cache needs its slide pass even at slide zero
   (audited).** The stop of step 3al was an encoded pointer: the cache's pointers in the writable
   regions are stored in the chained slide-info format (version 2, 4 KB pages, a delta mask and a
   value to add, all read from the cache's own header and the per-mapping slide info that dyld
   passes to `__shared_region_map_and_slide_2_np`), and the kernel is expected to turn them into
   plain addresses when it maps the cache, whatever the slide. The probe now applies that pass to
   the four mappings that carry slide info (about 5.3 million pointers over 17,000 pages), maps
   those regions writable, and reads the protection fields of the mapping request from the right
   place (the earlier parser read a wrong field, so several regions were mapped read-write-execute).
   I applied the diff on a clean copy on the x86 machine, rebuilt, and ran it twice: 134 trapped
   calls (was 110), dyld now opens `/bin/echo`, finds `libSystem.B.dylib` by path, maps the main
   program at `0x100000000`, asks the host for its information with a Mach message (id `0xc8`),
   and reads `kern.usrstack64`. It then sends a second Mach message (id `0xce`) that the probe
   does not answer, and dyld ends in an illegal instruction in the cache's abort path. That
   unanswered message is the next stop. The agent that wrote this ran out of its time before
   writing its final report, so the behaviour above is what I reproduced, not its claims.
3ap. **Native probe, fourth round: the first Mach messages answered (audited).** The probe now
   answers, with replies laid out the way the guest's own client code checks them (read from the
   disassembly of the receiving stubs, not guessed): `host_get_clock_service` (id `0xce`),
   `semaphore_create` (`0xd5a`), `task_get_special_port_from_user` (`0xd51`), each as a complex
   reply carrying one port descriptor, and the two restartable-ranges calls (`0x1f40`, `0x1f41`)
   as simple replies with a zero result. Other changes the same disassembly forced: the Mach trap
   `thread_self_trap` (`0x1b`, a synthetic port), `mach_vm_map` honouring its alignment mask, the
   commpage fields the cache's code divides by or compares (a version byte triple, a 16-bit and a
   64-bit field; the values chosen are the smallest that satisfy the checks and are NOT verified
   against a real kernel), and SIGFPE added to the fatal signals. I applied the diff on a clean
   copy on the x86 machine and ran it twice: 210 trapped calls (was 134), the same stop both
   times, an illegal instruction at `sharedcache+0x4726c2`, shortly after two more unanswered
   messages (`0xd52` task_set_special_port_from_user and `0xd4d` task_info_from_user). `/bin/echo`
   does not run yet.
3aq. **Native probe, fifth round: a real macOS program runs natively and prints (audited).** With
   replies for `task_set_special_port_from_user` (`0xd52`, a simple reply) and
   `task_info_from_user` (`0xd4d`, a reply carrying an audit token whose process id the caller
   compares with `getpid()`), and the no-cancel variants of `write` (`0x18d`) and `open`
   (`0x18e`) handled as aliases, the Intel `/bin/echo` of macOS 26.6.2 runs from `dyld` to its
   exit on the host CPU, without any instruction translation. I applied the diff on a clean copy
   on the x86 machine and ran it twice: 249 trapped calls, the guest printed `hello` (the
   probe starts it with the fixed arguments `/bin/echo hello`) and ended with the BSD `exit`
   call, status 0, the same both times. This is the first guest that runs end to end on the
   x86_64 host in the native route. Not yet done: any other program, threads, signals, `fork`,
   or the move of these answers from the standalone probe into `ikernel`'s shared dispatch.
3ar. **Native probe, sixth round: nine Intel programs run to exit (audited).** The probe takes the
   guest program and its arguments on the command line (the old default run is unchanged), and a
   small driver, `x86/native-probe/run-battery.sh`, runs a fixed list. Calls added after reading
   each program's first failure: the fixed numeric `sysctl` names (for `uname` and `hostname`),
   the no-cancel `close` and `fcntl`, `lstat64`, `gettimeofday`, the Mach trap
   `host_create_mach_voucher_trap` (for `date`), and `fchdir`, `ioctl`, `getdirentries64`,
   `fstatfs64`, `getattrlistbulk` (for `ls`). I applied the diff on a clean copy on the x86
   machine and ran the battery: `echo`, `pwd`, `true`, `ls /`, `uname -a`, `env`, `hostname`,
   `date` and `basename` end with status 0 (276 to 306 trapped calls, about 0.11 s each),
   `false` ends with status 1 as it should, and `cat` and `wc` end with status 1 because
   `/etc/hosts` does not exist in this read-only root (not a probe failure). `sh -c` stops at
   `readlink` and `execve`, which are deliberately not implemented yet; `id` is an empty file in
   this root and `zsh` is missing. The self test and the default `echo` run still pass. Still
   missing for the native route: threads, signals, `fork` and `execve`, the move into
   `ikernel`'s shared dispatch, and any graphical program.
3as. **Native probe, seventh round: the Intel shell runs commands and pipelines (audited).**
   The probe now answers `readlink`/`readlinkat` (confined to the root), `pipe`, `dup2`, `wait4`,
   `getppid`, `getgid`, `getegid`, `getpgrp`, `fork` (a host `fork` of the probe, which is the
   guest's own process, so the seccomp filter and the memory carry over), and `execve`, done by
   the probe re-executing itself on the new program with the new arguments and environment while
   keeping the descriptors that are not close-on-exec (the README gives the reason: the probe
   cannot replace the guest's mapping in place). The guest's exit status becomes the probe's own
   exit status. I applied the diff on a clean copy on the x86 machine and ran: `sh -c "echo hi"`,
   `sh -c "/bin/echo hi"`, `sh -c "echo a | /bin/cat"` (a pipe between two forked guests),
   `sh -c "/bin/ls / | /usr/bin/wc -l"` (prints 17), `sh -c "exit 3"` (the probe exits 3),
   `sh -c "false; echo $?"` (prints 1) and `sh -c "echo x; echo y; /bin/pwd"`; the self test,
   the default `echo` run and the nine-program battery still pass, and no probe process was left
   behind. `sigaction`, `sigaltstack`, `sigreturn` and `csops` still fail with ENOSYS; the shell
   tolerates it but prints that it cannot determine its rootless status. Still missing:
   threads, signals, real Mach IPC between processes, the move into `ikernel`.
3at. **Native probe, eighth round: guest signals (audited).** The probe now answers
   `sigaction`, `sigprocmask`, `sigpending`, `sigaltstack`, `kill`, `sigreturn`, `sigsuspend` and
   `pthread_kill`/`pthread_sigmask` for the main thread. A Darwin signal is delivered by a host
   handler that builds the Darwin signal frame (siginfo and ucontext in the layout the guest's
   own trampoline reads) on the guest stack or the alternate stack and enters the trampoline the
   guest registered; `sigreturn` restores the registers, the mask and the flags. Signal numbers
   are mapped between Darwin and Linux and the set is the 32-bit Darwin mask. I applied the diff on a
   clean copy on the x86 machine and ran: `trap "echo got" USR1; kill -USR1 $$; echo after` prints
   `got` then `after`; `trap "echo bye" EXIT` prints `run` then `bye`; a background `sleep` with
   `wait` prints `done`; `(exit 5); echo $?` prints `5`; `trap "echo int" INT; kill -INT $$` prints
   `int` then `ok`; the same with TERM (a case I added) prints `t` then `ok2`. The self test,
   the default `echo`, the six commands of step 3as and the ten passing programs of the battery
   do not change, and no probe process was left behind. Still failing and printed by the shell:
   `Unable to determine rootless status: Function not implemented` (`csops`, left unanswered
   because the request has not been decoded). Not done: more than one thread, so
   `pthread_kill` and `sigsuspend` work only for the main thread.
3au. **Native probe, ninth round: guest threads start (audited, incomplete).** A survey of the
   295 Intel programs in `bin`, `usr/bin`, `sbin` and `usr/sbin` of the root (read with the
   LLVM tools, nothing run) found two that link only libSystem and import `pthread_create`:
   `sort` and `jq`. To get them going the probe gained `bsdthread_register` (`0x16e`, from the
   guest's own call: it passes the thread start and the work-queue start routines), the
   no-cancel `read`, `readv`/`writev`, `getrlimit`/`setrlimit`, and then the thread calls:
   `bsdthread_create` (`0x168`) starts a host thread on the stack the guest allocated, with a
   per-thread alternate stack and its own GS base (an `arch_prctl` per thread) and enters the
   guest's registered thread-start routine with the flags the guest code expects, and
   `bsdthread_terminate`, a per-thread `thread_selfid` and thread port. I applied the diff on a
   clean copy on the x86 machine and ran: `sort` now sorts its standard input (`c b a` gives `a b
   c`, `pear apple fig` gives `apple fig pear`, status 0); `jq -n 1` prints `1` (462 trapped calls,
   status 0); `jq --run-tests` makes three `bsdthread_create` calls, the three host threads
   start and run guest code, and each then calls `ulock_wait` (BSD `0x203`), which is not
   answered yet, so that run ends at the 2000-call limit. The self test, `trap USR1`, the
   shell commands of step 3as and the battery (ten programs with status 0) do not change. Open:
   the `ulock`/`psynch` waits and wakes (the next step for threads), and a difference I did not
   explain: `jq -n 1` with `--no-report` ends with status 125 both on the old and on the new
   probe, while the same run in report mode succeeds.
3av. **Native probe, tenth round: guest threads synchronise and finish (audited).** The probe
   answers `ulock_wait`, `ulock_wake` and `ulock_wait2` (BSD `0x203`, `0x204`, `0x220`) on host
   futexes. What the guest asks was read from its own call sites: type 2 (unfair lock) waits
   from the pthread join and the unfair-lock slow path, with the no-errno flag (negative errno
   returned), wake one or wake all, private or shared futex flavour as the mapping needs;
   unsupported 64-bit types and unknown types fail with EINVAL. A second bug showed once waits
   worked: the per-thread synthetic port numbers advanced by one, but libsystem masks the low two
   bits of the thread's lock-owner word, so two threads collided; they now advance by four.
   Exits from any guest thread use `exit_group`. I applied the diff on a clean copy on the x86
   machine and ran: `jq --run-tests < /dev/null` ends by itself with the guest's own exit,
   prints `0 of 0 tests passed (0 malformed, 0 skipped)`, all three guest threads call
   `bsdthread_terminate`, status 0, twice (794 and 821 trapped calls: the count varies with the
   thread timing, the result does not); `echo '{"a":[1,2,3]}' | jq '.a|add'` prints `6`;
   `--selftest-exit-group` (a blocked host thread, exit status 7) returns 7; `sort`, the signal
   and pipeline shell commands, the default `echo` and the ten-program battery are unchanged
   and no probe process is left. The status 125 seen in step 3au is not a failure of the guest:
   it is the probe's default stop after 400 trapped calls in the no-report mode (`--limit`
   raises it); the same stop truncates long shell command lists unless the limit is raised.
   Not exercised: `psynch` mutex and condition calls and the work-queue calls (no program that
   runs reached them), and any Mach service.
3aw. **Native probe, eleventh round: how far the Intel `launchd` gets (audited, measurement).**
   `launchd` (`/sbin/launchd`, x86_64) refuses to run unless `getpid()` is 1 (the guest code
   compares and aborts with a message otherwise), so the probe gives the guest main process
   pid 1 only when the program is `launchd` (with pid 1 every other program took dyld's early
   boot path and ran far past the call limits); forked children get guest pids 2, 3, ... mapped
   to host pids for `fork`, `wait4`, `kill` and the audit token. Other answers added from the
   guest's own code: `fsctl` (ENOTTY for the two requests dyld makes on `/`, which its code
   accepts), `statfs64`, `bsdthread_register` returning the feature word the pthread library
   requires (`0x400000df`: this claims kernel features the probe does not provide, it is only
   what lets the library initialise) and `workq_kernreturn` returning 0 (no worker is ever
   created: also not a real implementation). I applied the diff on a clean copy on the x86
   machine and ran: `launchd --limit=20000` ends with an illegal instruction at
   `sharedcache+0x5f7ce6` in both runs (2037 and 2052 trapped calls: the count varies), the
   libdispatch abort `Failed to initalize workqueue kevent`, right after `workq_open` (367)
   and `kevent_qos` (374, a work-loop filter) were answered with ENOSYS. The self test, five
   runs of the default `echo`, three batteries (ten programs with status 0 each time), the
   shell, `sort` and `jq` are unchanged; one transient failure of `echo` that the agent saw once
   (dyld reporting the cache not loaded) did not reproduce in my eight runs and its cause is
   unknown. **Finding that matters for the plan:** before the stop, launchd's startup used only
   11 Mach messages with 8 distinct ids (`host_info`, `host_get_clock_service`,
   `semaphore_create`, the two restartable-range calls, `host_set_atm_diagnostic_flag`,
   `task_set_special_port_from_user`, `task_info_from_user`) and never reached its own
   bootstrap or a `mach_msg` receive. All of these calls, and the port table behind them, are
   already implemented in `ikernel` for the arm64 route (`kernel/mach.cpp`, `kernel/mig.cpp`);
   the probe re-implemented them with synthetic ports. Growing the probe's own port table would
   duplicate that, so the next step is a design survey for moving the native Intel guest into
   `ikernel` (the page size, the register conventions and the signal and thread frames are the
   points that differ), not more `launchd` work in the probe.
3ax. **Plan: the native Intel guest inside `ikernel` (design survey, read-only; not yet
   implemented).** An agent read `kernel/` and the probe and proposed eight small steps, each
   guarded so the arm64 preprocessed output stays identical (new files, or `__x86_64__`
   guards). I spot-checked its counts against the source (`vm::kPage = 0x4000` in 117 places,
   `memobj.cpp` already has a 4 KiB host page); the rest is the agent's reading and is not
   verified by running anything. The steps: (1) a build option `IDROID_X86_NATIVE`, exclusive with
   the Stela option, and a `--native-run` entry with a stub backend; (2) the guest page size
   becomes a runtime value (arm64 keeps its compile-time 16 KiB; the Intel guest uses 4 KiB),
   the largest mechanical change (about 200 to 350 lines in `vm`, `memobj`, `loader`, `bsd`,
   `commpage`, `sysctl`, `mig`, `threads`, `iosurface`); (3) an Intel address-space layout
   (dyld near `0x7ff600000000`, the cache at `0x7ff800000000`, the commpage at
   `0x7fffffe00000`, programs at `0x100000000`), because the arm64 reservation is one
   contiguous range with a linear page bitmap and every Intel address lies outside it; (4) an
   adapter from the Intel call convention (class in the top byte of `eax`; arguments `rdi`,
   `rsi`, `rdx`, `r10`, `r8`, `r9`; carry flag for errors) to `trap::dispatch`; (5) an Intel
   Mach-O and shared-cache loader (the cache slide pass of step 3ao) and
   `ikernel --native-run ROOT /bin/echo hello`; (6) fork, exec, threads and the real Mach port
   table instead of the probe's synthetic ports; (7) Darwin x86 signal frames; (8) `launchd` and
   the workqueue. Two risks it names that I consider decisive: the seccomp filter in `ikernel`
   would trap the kernel's own host system calls unless its allow-list covers all of `ikernel`
   (the probe had no kernel code beside the guest), and `proc.cpp` and the loader assume an
   arm64 guest in several places (`proc.cpp:437`, `:501`, `:517`; the loader checks the CPU type
   and the `arm64e` slice and cache name). Each step has a named check the way the probe's
   steps had.
2. Introduce `ExecBackend` and move the 27 sites behind `Native`, with no behaviour change
   on arm64. This step is testable on the existing arm64 machine.
3. Only then prototype `Translated` on x86_64, starting with a tiny arm64 program.
