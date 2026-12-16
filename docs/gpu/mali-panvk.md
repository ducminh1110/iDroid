# ARM Mali Bifrost/Valhall support via Mesa PanVK (`mali_kbase`)

Unrooted Vulkan hardware acceleration for ARM Mali Bifrost and Valhall GPUs
(such as **MediaTek Helio G99 / G100 / Mali-G57 MC2**) whose vendor Vulkan driver
is below `metal2vulkan-runtime`'s Vulkan 1.3 floor (e.g. Vulkan 1.1.177).

## How it works

1. **Mesa PanVK (`libvulkan_panfrost.so`) via `libadrenotools`:**
   When the device's vendor driver is refused, `Gpu.java` probes `libvulkan_panfrost.so`
   (tested with `JimVulkan/mali-panvk` `mali-panvk-27.0.0-devel-r10`, Mesa 27 over stock
   `/dev/mali0` `mali_kbase`) with `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` and `M2V_SMALL_FLOOR=1`
   (512-thread compute workgroups and optional `shaderOutputLayer`; `shaderOutputViewportIndex`
   is already optional in `metal2vulkan`'s floor).
2. **Driver identity check (`gpu/host/vulkan_shim.c`):**
   When `IDROID_VULKAN_DRIVER_NAME=libvulkan_panfrost.so`, `vulkan_shim.c` verifies
   `VkPhysicalDeviceDriverProperties::driverID == VK_DRIVER_ID_MESA_PANVK` in `vkCreateDevice`
   so a silent `libadrenotools` fallback to the vendor driver cannot enter the phone's
   small-floor PanVK path.
3. **Zero-copy MediaTek `AHardwareBuffer` display (`gpu/host/display_out.hpp`):**
   When running on PanVK, `DisplayOut` allocates linear uncompressed `AImageReader` buffers
   (`GPU_FRAMEBUFFER | GPU_SAMPLED_IMAGE | CPU_READ_OFTEN`, without `COMPOSER_OVERLAY`) and
   waits on PanVK's acquire fence (`poll` with `EINTR` retry; timed-out frames are returned
   via `AImage_deleteAsync` without publishing) before handing the buffer to the app,
   avoiding black frames on MediaTek SurfaceFlinger while keeping hardware AFBC enabled on
   internal offscreen render targets.
4. **Runtime tuning (`app/src/dev/idroid/panel/Gpu.java`):**
   - Keeps refresh rate at 60 Hz only when running under `M2V_SMALL_FLOOR=1` (e.g. 2-core
     Mali-G57); GPUs that pass the standard floor keep native high refresh rates (e.g. 120 Hz).
   - Enables Mesa's size-bounded disk shader cache (`MESA_SHADER_CACHE_DIR`, 512 MiB) and
     async submit thread (`MESA_VK_ENABLE_SUBMIT_THREAD=1`).
5. **Host-memory imports on a Mali that does not snoop (`gpu/patches/metal2vulkan`):**
   PanVK on a Mali whose kbase runs `COHERENCY_NONE` (MediaTek's Mali-G610) offers a host
   pointer only cached, non-coherent memory types. `metal2vulkan-runtime` takes those imports
   as it takes ARM's proprietary driver's: mapped in place and flushed and invalidated by the
   shared memory's coherence tracking. Without it every import of guest memory is refused and
   copied instead.

## Building

Follow the standard GPU build instructions in [gpu/README.md](../../gpu/README.md) to build the
GPU host and Metal bundle, and pass a prebuilt `libvulkan_panfrost.so` with its license notices
to `scripts/build-gpu.sh driver`:

```sh
scripts/build-gpu.sh lib bundle host
PANVK=/path/to/libvulkan_panfrost.so PANVK_NOTICES=/path/to/NOTICE.txt \
    scripts/build-gpu.sh driver
scripts/build.sh && scripts/build-apk.sh
```
