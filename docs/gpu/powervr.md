# Frame rate on PowerVR C-Series (Pixel 11 Pro, Tensor G6)

The Tensor G6's GPU, Imagination's PowerVR C-Series CXTP-48-1536 MC1, draws for iOS through
Imagination's own driver (`PowerVR C-Series Vulkan Driver` 26.1, Vulkan 1.4). It is above
metal2vulkan's floor once `shaderOutputViewportIndex` is optional (#21, #687), and its
`[[color(n)]]` reads are ordered within a draw through `VK_EXT_shader_tile_image` (#663). This
note is about what it took to draw a Home Screen drag at the 120 Hz panel's rate on top of that.
Each change is chosen by what the device does, not by its vendor, and applies to every GPU.

## Measuring without root

`gpu/perf/drag.sh` needs root, and a Pixel on a stock build has none. Without it:

- swipes through `adb shell input swipe` (a page drag is
  `input swipe 950 1300 130 1300 500` on the Pixel 11 Pro's 1080×2410 screen);
- the frames from `gpu-host`'s log, `the display: N frames to the app in 1.00 s`, once a second
  per second of frames: what the window sent to the app's layer, so what the panel can show;
- the phone's temperature from `dumpsys thermalservice` (`VIRTUAL-SKIN`). It changes the
  numbers most: compare runs at the same time since boot, with the phone below 37 °C, and
  alternate the two runs compared (on, off, on).

## The host's performance hint session

`gpu-host --no-frame-hint` turns it off (`gpu/host/frame_hint.hpp`).

Each frame crosses `gpu-host` in short stages: the command buffers' translation and submission,
their completion, which the compositor's swap waits for, and the present, which the window
draws. Each runs on a thread that wakes for it, and Android's CPU governor kept those threads'
CPUs slow, since no thread's load looked heavy. The compositor draws into two surfaces and starts
a frame only once the one two before is off its surface, so where the stages add up to more than
a refresh, the next frame starts a refresh late.

The host now keeps one performance hint session (`APerformanceHint`, API 33) of all of its
threads, the way a game's renderer does. For each present the window drew it reports how long
the frame took from the compositor's swap (ikernel's `SwapEnd`, passed in `kPresent`) to the
window's picture, against the panel's refresh period. Android raises the threads' clamps while
frames run long and lowers them as they fit; with no frames nothing is reported and the boost
lapses. A session over a single stage's threads did little, and one of no thread of the host's
(the GPU's headroom alone) nothing. `gpu-host -v` logs once a second how many frames were
reported, their median and longest time, and the target.

Home Screen page drags on the Pixel 11 Pro's 120 Hz panel, **measured** 2026-12-11 on v0.5
with this change, #21 and #663: three boots in a row, each left until the system used about a
third of one CPU, then three runs of eight drags. The numbers are each whole second of frames
during the drags (`gpu-host`'s log); the phone's skin was at 37 °C throughout.

| Boot | `gpu-host` | Frames a second |
| --- | --- | --- |
| 1 | the frame hint (the default) | 101 to 109 |
| 2 | `--no-frame-hint` | 83 to 93 |
| 3 | the frame hint | 100 to 108 |

With the hint, a frame took 12.2 to 13.4 ms from its swap to the window's picture at the median,
against the panel's 8.33. An earlier build on the same phone, before v0.5, showed 87 to 92
without the hint and 110 to 117 with it.

## The D-Series (Pixel 10 Pro, Tensor G5)

The Pixel 10 Pro's GPU, a PowerVR D-Series DXT-48-1536 MC1, has the same driver (26.1) and reads
`[[color(n)]]` through `VK_EXT_shader_tile_image` too, so it takes the same paths and every change
here. Home Screen page drags, **measured** 2026-12-12 on v0.6 in the same way (on its 1280×2856
screen a page drag is `input swipe 1126 1540 154 1540 500`): one boot, three runs of eight drags,
the phone's skin at 34.5 °C. The system never fell to a third of one CPU: the Clock icon's
second hand keeps the Home Screen drawing about 11 frames a second, so the drags started with
it at about two CPUs.

| Run | Drags | Frames a second |
| --- | --- | --- |
| 1 | back to back | 101 to 109 |
| 2 | a quarter of a second apart | 86 to 99 |
| 3 | a quarter of a second apart | 85 to 104 |

The pauses between drags fall inside some seconds, which is why the second and third runs show
fewer frames. A frame took 12.1 to 13.2 ms from its swap to the window's picture at the median,
against a target of 6.25 ms. Drags into the App Library are bound by the GPU instead. Its blurred
backgrounds kept the GPU busy about 940 ms of each second (about 14 render passes and 15 compute
dispatches a frame), and frames held at 40 a second.

## Fewer bytes synced and copied per frame

reims-vgpu keeps a copy of each piece of guest memory the GPU uses (the GPU cannot import the
guest's pages), and syncs it with the pages at each commit. Two costs grew with the size of the
copy, not with what a frame changed:

- **The scan.** A buffer bound to a shader's slot, an index or indirect buffer, a visibility
  result buffer and a texture over a buffer reached every byte of their copy, so a commit compared
  the whole copy, 4 KiB at a time. They now reach the buffer's own bytes, as Metal's bounds have
  it, and up to 64 ranges a copy stay apart (16 before). A commit's scan went from about 4 ms to
  1.4 ms.
- **The copy in.** PowerVR keeps a texture over a buffer in an image of its own even at the rows'
  own pitch, and metal2vulkan copied a Shared block's bytes into such an image at every submission
  that used it. A copy of guest pages is written by the host only as it syncs it, so each copy
  now announces its host writes to metal2vulkan (`Block::announce_host_writes`). At each sync,
  reims-vgpu names the chunks it wrote (`host_writes_done`). A texture over the copy takes
  its bytes in only after a write changed them.

## Testing

`tests::announced_overs` (metal2vulkan-runtime) counts the copies in of a texture over an
announced block: one after each announced write or GPU fill and none after no write, against one
per submission over a block that is not announced. It returns early on a device that keeps the
texture in place. Like the runtime's other device tests, it is built only under `--cfg m2v_gpu`
(or `m2v_cpu_icd`). On the phone, its test binary runs on the device's own driver:

```sh
cd work/src/metal2vulkan && . ../../../gpu/env.sh
RUSTFLAGS="--cfg m2v_gpu" CARGO_TARGET_DIR=target-gpu \
    cargo test --no-run --target aarch64-linux-android -p metal2vulkan-runtime --lib   # prints the binary's path
adb push target-gpu/aarch64-linux-android/debug/deps/metal2vulkan_runtime-<hash> \
    /data/local/tmp/m2vrt
adb shell 'cd /data/local/tmp && METAL2VULKAN_TEST_UNVALIDATED=1 ./m2vrt --nocapture announced_overs'
```

On the Pixel 11 Pro it prints `writes not announced: 4; after an announced write, another, a fill
and none: 1 1 1 0`. (Device tests that read the validation crate's fixtures fail run this way,
since the fixtures are not on the phone; this one reads none.)

`a_sync_announces_its_written_chunks_in_at_most_max_runs` (reims-vgpu) checks the runs a sync
announces.
