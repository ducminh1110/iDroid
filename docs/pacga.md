# PACGA without a signal

`pacga Xd, Xn, Xm` (Armv8.3 FEAT_PAuth) puts a keyed 32-bit code of `(Xn, Xm)` in the
upper half of `Xd`. iOS uses it to check data that a pointer cannot sign. CoreFoundation
checks an object's signed fields with a pair of them, and libobjc hashes a buffer with one
`pacga` per 8 bytes. A core without PAuth has no such instruction. The Exynos 2100 in the
SM-G998B is one, and many Android phones are like it. On those cores every `pacga` raises
SIGILL. `ikernel` then computes the code in its handler (`kernel/isa_compat.cpp`).

The handler's own work is small (SipHash-2-4, well under 0.5% of a process), but the signal
around it is not. In a `simpleperf` profile of Home drags on the S21 Ultra, the kernel's
delivery and return took about 9 of SpringBoard's 10.4% kernel samples, and about 3% of
backboardd's.

The address-PAuth instructions do not have this problem. With the keys off they are plain
instructions (an `autia` does nothing, a `retaa` is a `ret`), so `fwprep` rewrites them in
the cache file (`tools/fwprep/cache.go`). A `pacga` has no one-instruction plain form. Its
result depends on a key that the firmware cannot know.

## Design

On the first trap at a shared-cache site, the SIGILL handler emulates the instruction as
before. It then rewrites the site to a `b` into a **stub**. Later runs at that site take
the branch and no signal (`kernel/pacga.{h,cpp}`, `loader::patch_pacga`).

- **The code is the same code.** `pacga::code` is the handler's SipHash-2-4, moved out of
  `isa_compat.cpp` unchanged. A test checks it against SipHash's published vector. Each
  stub region holds one routine that computes it, and the host test runs that routine
  against `pacga::code` on the device.
- **The key is the same key.** The routine does not copy the key. It loads it at each call
  through a pointer to `isa_compat`'s `g_generic_key`. That is the key the handler uses: it
  is drawn at start-up and inherited across fork. The protection is therefore the one the
  handler gave. The result is a keyed SipHash, never a weaker hash, and the key lives only
  where it lived before. Guest code shares the address space with `ikernel` and could read
  that memory before, as it can now.
- **Where the stubs go.** A `b` reaches ±128 MiB. The cache's code comes in subcaches of
  under 128 MiB. Each subcache is followed by its stubs mapping, then by a gap of a few MiB
  up to the next 128 MiB boundary. On 24B156, every text subcache is 0x7c04000–0x7d34000
  bytes, and the gaps are 2.5–3.3 MiB. When the cache is mapped, `reserve_pacga_regions`
  takes 512 KiB at the start of each free gap after an executable mapping. That is room for
  some 7,700 stubs. A region there reaches the whole subcache before it. The regions are
  executable and read-only. They are added to the cache's kept ranges (`g_ro_ranges`), so
  an exec keeps them together with the cache pages whose sites branch into them.
- **Lazily, per site.** Only sites that actually trap are rewritten. Each rewrite makes
  one page of the cache private to the process, and so does each stub page. A boot touches
  hundreds of sites, not the cache's whole population. A rewrite made before a fork is
  inherited by the child. The write does not mark the cache's kept pages dirty
  (`vm::write_code(..., cache_kept)`), because the next program can run the rewritten site
  as it is. An exec therefore still reuses the cache rather than remapping every subcache.
- **The stub.** It moves SP down past Darwin's 128-byte red zone, then saves x0–x7 and x30.
  It loads the operands as they were at the `pacga` (`Xn` 31 is XZR, `Xm` 31 is the old SP),
  calls the routine, writes `Xd` and restores. Then it branches to `site + 4`. It uses no
  flag-setting instruction and no SIMD register. It changes no register but `Xd`, and no
  memory above the red zone. The stub is 17 instructions; the routine is 123.
- **Concurrency.** The stub is written and published before the site. A thread that runs
  the old `pacga` meanwhile traps and is emulated as before; if another thread rewrites the
  site before the first thread's SIGILL handler reads it, `isa_compat::emulate` recognizes
  the `b` into a published stub (`loader::is_pacga_branch`) and returns with `pc` unchanged
  so the thread retries through the stub. One thread patches at a time. A thread that
  finds the lock taken skips the rewrite and is still emulated. A failed rewrite of any
  kind (no region in reach, no room, a write refused) leaves the site trapping, which is
  correct, only slower.
- **Not rewritten.** corecrypto's `__TEXT`: its FIPS self-test hashes its own code at each
  start, which is why `fwprep` keeps it as it is too (`codeKeep`). Code outside the cache
  (dyld, programs, apps' frameworks) is not rewritten either: no region is reserved beside
  it, and its mappings do not live across exec. Its sites still trap.
- **Off switch.** `--pacga-trap` in `files/ikernel.args` keeps the old path, for A/B
  measurements. A host with FEAT_PAuth never traps, so none of this runs there.

## Why not in `fwprep`

`fwprep` rewrites the cache file once, so it could write the `b`s. But the stubs need the
key, and the file cannot hold it: a key in a file is the same on every boot, and anyone
who reads the file can read it. Putting the stubs in the file and the key in a page that
`ikernel` fills would split one design across two tools for nothing. It would also make
every one of the cache's `pacga`s branch into code that only a matching `ikernel` provides.
The lazy rewrite needs no list of sites, and it touches only the pages that run. `fwprep` is
therefore unchanged. Its comment on what stays trapped now points here.

## Tests

- `tests/host/pacgatest.cpp` (`scripts/test-host.sh`, run on the device) checks SipHash's
  test vector and checks the routine against `pacga::code` on 20,000 inputs. It checks that
  the routine reads the key at each call. It then runs 7,239 stubs: every `Xd` against `Xn`
  and `Xm` from the saved registers, the others, XZR and SP, plus random triples. An
  emitted harness loads x0–x30 and NZCV, runs the rewritten site and stores everything back.
  The test checks `Xd`, every other register, NZCV, SP and the red zone below SP. It also
  checks the branch reach.
- On-device A/B on SM-G998B (Exynos 2100, upstream APPS mode with `--gpu-not backboardd`,
  same APK toggling `--pacga-trap` in `files/ikernel.args` across four boots: trap, stubs,
  trap, stubs; two warm-up and two measured Home drags per boot, 37.8–39.5 °C): SpringBoard
  CPU fell from 31.9–36.5% of a core (mean 34.2%, or 32.2% on the fresh trap boot) to
  28.0–28.6% (mean 28.3%), a 12–17% drop with no overlap between arms, while
  SurfaceFlinger delivery stayed at 17.4–18.0 FPS (median 49.7–49.8 ms, p95 66.3–66.4 ms)
  and `backboardd`'s CPU compositing load (~142–148% of a core on fresh boots) was within
  boot-to-boot noise. SpringBoard mapped 34 stub regions with stubs on and 0 with
  `--pacga-trap`.
