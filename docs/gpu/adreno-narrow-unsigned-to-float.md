# Stretched Photos thumbnails on the Adreno 750: `float()` of a narrow load

On the Adreno 750 (Galaxy S24 and S24 Ultra, Qualcomm's driver), the Photos Library grid drew
each thumbnail squeezed whole into its square instead of square-cropped (#915). The full-size
view and the scrubber, which Core Animation draws, were right. The cause is a comparison that
Qualcomm's shader compiler folds wrongly. The [metal2vulkan fix](https://github.com/steelbrain/metal2vulkan/pull/53)
avoids it on every device by converting a narrow unsigned integer to float as a signed one,
which gives the same value.

## What the grid computes

PhotosUICore's grid renderer (PXG) compiles its shaders from source at run time
(`vertex_main`, `fragment_main`). Its vertex function computes the crop of a sprite's texture
itself. It chooses between the aspect-fill crop and a plain stretch with a factor in which
`float(contentsGravity) >= 1.5` appears. `contentsGravity` is a `uchar` in the sprite style
buffer: 160 bytes a sprite, the gravity at byte 70, beside the `ushort` index of the resizable
cap insets at 68. A thumbnail's gravity selects the crop.

metal2vulkan read the byte and converted it as AIR's `uitofp i8` says:

```
%b = OpLoad %uchar %p Aligned 1
%w = OpUConvert %uint %b
%m = OpBitwiseAnd %uint %w %uint_255
%f = OpConvertUToF %float %m
%c = OpFOrdGreaterThanEqual %bool %f %float_1_5
```

On the Adreno 750, `%c` was true for every gravity, so every thumbnail took the stretch.

## The driver's fold

A Vulkan probe (GLSL compiled with glslc, run by a small C program through
`VK_KHR_buffer_device_address`) shows the fault on its own. The probe ran on a Galaxy S24
(SM-S9210) with Qualcomm's driver 0x802fa001 (`VK_DRIVER_ID_QUALCOMM_PROPRIETARY`), compiler
E031.45.02.43, Android 17. The table is a compute shader's, the same from coherent and from
cached memory; `float(u8) >= 1.5` fails the same way in a vertex shader. `u8` and `u16` are
zero-extended 8- and 16-bit loads:

| Expression, over every value of the load | Wrong answers |
| --- | --- |
| `float(u8) >= 1.5` | 0 and 1 (true) |
| `float(u8) >= 100.25` | 0 to 100 (true) |
| `float(u16) >= 40000.25` | 0 to 40000 (true) |
| `float(u8 & 255u) >= 1.5` | 0 and 1 |
| `float(u8) > 1.5`, `< 1.5`, `<= 1.5`, `>= 2.0`, `== 1.0` | none |
| `float(u8) * 0.5 >= 0.75` | none |
| `float(i8) >= 1.5` (a signed load) | none |
| the byte taken from a 32-bit load, `>= 1.5` | none |
| an 8-bit value not from memory, `>= 1.5` | none |
| `OpConvertSToF` of the same `u8` or `u16`, against 1.5, 100.25, 254.5, 300.5, 40000.25, 65534.5 | none |

The 8-bit loads themselves are right: the probe read every byte at every offset correctly, as
an integer and as a float's bits. The fault is in the compiler, which folds a `>=` of an
`OpConvertUToF` of a narrow load and a constant that is not an integer to true.

## The fix

A narrow unsigned integer is held zero-extended in a 32- or 64-bit container. Its top bit is
clear, so `OpConvertSToF` gives the same value as `OpConvertUToF`. In `lower/arith/ops.rs`,
`int_to_float` emits `OpConvertSToF` for an unsigned integer narrower than its container.
This covers `uitofp` and `air.convert.f.*.u.*` of `i8`, `i16` and their vectors. An integer as
wide as its container keeps `OpConvertUToF`. The same form is used on every device.

To check the form before writing the patch, the two cached PXG vertex translations in the
app's `files/gpu/.cache/reims-vgpu-rt/g3/translations` were edited by hand: the
`OpConvertUToF` of the gravity became `OpConvertSToF`, and no other word changed. With them,
the grid on the S24 showed square-cropped thumbnails again.

The upstream fix advanced `cache::SEMANTICS_VERSION` to 2457 so the cache would rebuild
those translations. [Upstream refreshed the golden hashes](https://github.com/steelbrain/metal2vulkan/commit/4328769fbe63f38f5f99d9bb44ced24e1f2db15a)
for the affected `air.convert.f.*.u.i8` and `.u.i16` conversions. The final iDroid patch
regenerates the table for the remaining local changes.
