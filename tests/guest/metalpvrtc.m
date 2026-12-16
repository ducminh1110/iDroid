// SPDX-License-Identifier: GPL-3.0-or-later

// Run on an Apple GPU or with scripts/test-gpu.sh /usr/local/bin/metalpvrtc.
// The reported descriptor, host copies in Morton order, and a pitched partial blit. Read the
// block centres in the same command buffer as the upload, then check the compressed bytes too.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

enum { side = 2048, count = (side / 4) * (side / 4) };
static const uint64_t red = 0xfc00fc0000000000ull, green = 0x83e083e000000000ull;
static const uint64_t blue = 0x801f801e00000000ull, white = 0xfffffffe00000000ull;

int main(void) {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatPVRTC_RGBA_4BPP
                                                                                width:side height:side mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:d];
    if (!texture || texture.pixelFormat != d.pixelFormat || texture.usage != d.usage) {
      puts("metalpvrtc: failed to create the sampled PVRTC texture");
      return 1;
    }
    NSError* error = nil;
    NSString* source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                       @"kernel void centres(texture2d<float> t [[texture(0)]], device uchar4* out [[buffer(0)]],"
                       @" uint i [[thread_position_in_grid]]) { constexpr sampler s(coord::pixel, filter::nearest);"
                       @" float2 p = float2(i % 2, i / 2) * 4.0f + 2.5f;"
                       @" out[i] = uchar4(round(t.sample(s, p) * 255.0f)); }";
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
    id<MTLFunction> fn = [lib newFunctionWithName:@"centres"];
    id<MTLComputePipelineState> pipeline = fn ? [device newComputePipelineStateWithFunction:fn error:&error] : nil;
    if (!pipeline) {
      printf("metalpvrtc: no pipeline: %s\n", error.localizedDescription.UTF8String);
      return 1;
    }
    id<MTLBuffer> samples = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> data = [device newBufferWithLength:count * 8 options:MTLResourceStorageModeShared];
    if (!samples || !data || !queue) return 1;
    uint64_t* words = data.contents;
    for (int i = 0; i < count; ++i) words[i] = red;
    words[1] = blue;
    words[2] = green;
    words[3] = white;
    MTLRegion whole = MTLRegionMake2D(0, 0, side, side);
    [texture replaceRegion:whole mipmapLevel:0 withBytes:words bytesPerRow:0];
    for (int pass = 0; pass < 2; ++pass) {
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      if (pass) {
        const uint64_t rows[] = {0, white, blue, 0, green, red};
        memcpy(words, rows, sizeof rows);
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:data sourceOffset:8 sourceBytesPerRow:24 sourceBytesPerImage:0
                  sourceSize:MTLSizeMake(8, 8, 1) toTexture:texture destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionRowLinearPVRTC];
        [blit endEncoding];
      }
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:pipeline];
      [enc setTexture:texture atIndex:0];
      [enc setBuffer:samples offset:0 atIndex:0];
      [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
      [enc endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      if (cb.status != MTLCommandBufferStatusCompleted) return 1;
      const uint32_t colors[] = {0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff};
      const uint64_t morton[] = {red, blue, green, white};
      memset(words, 0, count * 8);
      [texture getBytes:words bytesPerRow:0 fromRegion:whole mipmapLevel:0];
      for (int i = 0; i < 4; ++i) {
        int j = pass ? 3 - i : i;
        if (((uint32_t*)samples.contents)[i] != colors[j] || words[i] != morton[j]) {
          printf("metalpvrtc: pass %d block %d: rgba %08x, bytes %016llx\n", pass, i,
                 ((uint32_t*)samples.contents)[i], (unsigned long long)words[i]);
          return 1;
        }
      }
      for (int i = 4; i < count; ++i) if (words[i] != red) return 1;
    }
    puts("metalpvrtc: 2048x2048 PVRTC samples and compressed readbacks match");
    return 0;
  }
}
