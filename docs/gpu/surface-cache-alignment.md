# Safari tiles and cached IOSurface rows

On the MEIZU 21 Pro, a 1170-pixel-wide Safari tile had a 4736-byte row stride. That meets
the 16-byte alignment for a cache copy but fails the device's 256-byte requirement for a
linear texture. Without `SURFACE_CACHE_EVERY`, the bundle's `RgfxIOSurface.mm` checks
the latter in `placeInPlace`. It falls back to a copy. Since `gpu-host` does not implement
the three-input shared-copy request, WebKit and the compositor can end up with separate
copies. The compositor can keep an empty tile even after WebKit has drawn it.

The library ties `SURFACE_CACHE_EVERY` to its Shared pool. iDroid manages its own surface
RAM and holder tables. When that RAM and the device's surface pages and cache are
available, `surface_block` accepts only cached blocks. Reporting this to the bundle lets
it use the copy alignment for those rows. Ordinary linear textures keep their alignment.

Sharing the tile fixed its initial import in the device trace. A live page could still
go black after a repaint. A write to an existing texture need not import it again.
On the cached path the host also takes `SURFACE_ORDER` and `COMMIT_ORDER` when offered.
The bundle can then name dependencies between readers and writers of a surface across
queues and preserve the order in which a process commits work on different queues.

## Check in guest Safari

1. Run `python3 -m http.server 8080 --bind 127.0.0.1 --directory gpu/tests/fixtures`
   and `adb reverse tcp:8080 tcp:8080`. Open `http://127.0.0.1:8080/surface-cache.html`
   in Safari with hardware rendering. Check the host log for `in place, cached`.
2. Restart iDroid and reopen the restored tab without reloading it. Check that the
   numbered rows are visible, with alternating blue and yellow backgrounds.
3. Scroll down and back up, then background and resume iDroid. The row counters should
   keep advancing and the colours should swap each second, with no stale or black tiles.
4. Stop the server and remove the forwarding with `adb reverse --remove tcp:8080`.
