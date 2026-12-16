<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Splitting a 64-bit integer on Adreno 840

On the Adreno 840 with Qualcomm's Vulkan driver `0x8034a003`, a compute shader
that copies an eight-byte integer can lose the upper 16 bits of **each** 32-bit
word. Both of metal2vulkan's `copy_pairs` tests exposed this in the first
eight bytes of a nine-byte `set_bytes` copy.

| Input bytes, in order | Expected words | Observed words |
| --- | --- | --- |
| `01 02 03 04 05 06 07 08` | `04030201 08070605` | `00000201 00000605` |

The runtime checks both a storage view in a reused ring chunk and an address with
a bound. Each gave the expected result past the end. The first pair fits entirely
inside the copy, so changing padding or the bound cannot recover those bits.

## Isolating the operation

Use two disjoint storage ranges in a Vulkan compute pipeline. In GLSL with
`GL_EXT_shader_explicit_arithmetic_types_int64`, declare `src.words` as a
`uint64_t` array and `dst.words` as a `uvec2` array, both `std430`. Dispatch
one invocation per input. Check the disassembly for `OpBitcast` before comparing
the output with the bytes uploaded by the host.

```glsl
uint i = gl_GlobalInvocationID.x;
dst.words[i] = unpackUint2x32(src.words[i]);
```

In a 512-word comparison, `ulong` to `uint2` and `ulong2` to `uint4` each lost
bits in every word. The inverse cast, copying a 64-bit integer, copying the
two words directly and splitting to floating-point lanes all preserved the bits.

## Emission and checks

[metal2vulkan #59](https://github.com/steelbrain/metal2vulkan/pull/59) splits
each 64-bit integer lane in the SPIR-V builder. `OpUConvert` gives the low
word. A logical right shift by 32 followed by `OpUConvert` gives the high one.
Signed destinations take a final equal-width conversion of the word vector.
This preserves the vector load and store, the descriptor layout and the order
of words. Every device gets the same instructions.

The translator test `integer_lanes_keep_both_words` covers both lane counts and
signedness on both sides. For the runtime, run the `reads_zero_past_a_set_bytes_copy`
tests. On this phone the address and storage-view cases passed. The uniform-view
case skipped because the device did not use that view.

In a separate 2 MiB comparison, unpacking changed 524,282 of 524,288 words before
the fix and zero after. GPU timestamp medians over 200 batches after 20 warmups
were 64.35 and 64.40 µs for unpacking alone, 64.38 and 64.14 µs for packing and
then unpacking, and 63.80 µs for copying the vector. Each command buffer ran all
five variants with their order rotated and reversed across batches. These times
describe this copy on this driver.
