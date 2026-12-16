// SPDX-License-Identifier: GPL-3.0-or-later

// A triangle drawn by the Metal device and read back, and a compute kernel's output: the
// first pixels and words a GPU makes for this process.
//   metaltri        prints what each step gave; "done" where every value read back is right
// The triangle is drawn four times, its corners and its colour each from the shader itself or
// from a buffer, so a failure says which way the data did not go. Its shaders
// (metaltri.metal) are compiled at build time and carried in the binary's __DATA,__metallib
// section: no shader compiler runs in the guest.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdio.h>
#include <string.h>

enum { kSide = 64, kWords = 1024 };

static int fail(const char* what, NSError* error) {
  printf("metaltri: %s%s%s\n", what, error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
  return 1;
}

// The pixels of a target the triangle was drawn into, rows top down, BGRA: how many are
// wrong. Metal's y is up in clip space, so the triangle's corners (-1, -1), (1, -1) and
// (-1, 1) are the target's bottom left, bottom right and top left, and it covers the pixels
// below the diagonal from the top left to the bottom right.
static int check_triangle(const char* name, const uint8_t* p) {
  const uint8_t inside[4] = {64, 128, 255, 255};  // (1, 0.5, 0.25, 1)
  const uint8_t outside[4] = {255, 0, 0, 255};    // the clear colour, (0, 0, 1, 1)
  int bad = 0, checked = 0;
  for (int y = 0; y < kSide; ++y) {
    for (int x = 0; x < kSide; ++x) {
      const uint8_t* px = p + (y * kSide + x) * 4;
      // A pixel whose centre the diagonal crosses is the rasteriser's to decide.
      if (x == y) continue;
      const uint8_t* want = x < y ? inside : outside;
      checked++;
      if (memcmp(px, want, 4) != 0 && bad++ < 2)
        printf("metaltri: %s: pixel (%d, %d) is %u %u %u %u, expected %u %u %u %u\n", name, x, y, px[0],
               px[1], px[2], px[3], want[0], want[1], want[2], want[3]);
    }
  }
  const uint8_t* in = p + (56 * kSide + 8) * 4;
  const uint8_t* out = p + (8 * kSide + 56) * 4;
  printf("metaltri: %s: %d of %d pixels wrong; inside (8, 56) is %u %u %u %u, outside (56, 8) is %u %u %u %u\n",
         name, bad, checked, in[0], in[1], in[2], in[3], out[0], out[1], out[2], out[3]);
  return bad;
}

int main(void) {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return fail("no Metal device", nil);
    printf("metaltri: device %s \"%s\"\n", NSStringFromClass([device class]).UTF8String,
           device.name.UTF8String);

    unsigned long size = 0;
    const uint8_t* lib = getsectiondata(&_mh_execute_header, "__DATA", "__metallib", &size);
    if (!lib || !size) return fail("no metallib in the binary", nil);
    NSError* error = nil;
    dispatch_data_t data = dispatch_data_create(lib, size, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
    if (!library) return fail("no library", error);
    printf("metaltri: library of %lu bytes, %lu functions\n", size, (unsigned long)library.functionNames.count);

    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) return fail("no command queue", nil);

    // The four triangles: corners and colour, each the shader's own or a buffer's.
    struct { const char* name; NSString* vs; NSString* fs; } kinds[4] = {
        {"own corners, own colour", @"tri_vertex_own", @"tri_fragment_own"},
        {"corners from a buffer", @"tri_vertex_buffer", @"tri_fragment_own"},
        {"colour from a buffer", @"tri_vertex_own", @"tri_fragment_buffer"},
        {"corners and colour from buffers", @"tri_vertex_buffer", @"tri_fragment_buffer"},
    };
    id<MTLRenderPipelineState> pipelines[4];
    for (int i = 0; i < 4; ++i) {
      MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
      pd.vertexFunction = [library newFunctionWithName:kinds[i].vs];
      pd.fragmentFunction = [library newFunctionWithName:kinds[i].fs];
      if (!pd.vertexFunction || !pd.fragmentFunction) return fail("a function is missing from the library", nil);
      pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
      pipelines[i] = [device newRenderPipelineStateWithDescriptor:pd error:&error];
      if (!pipelines[i]) return fail("no render pipeline", error);
    }
    id<MTLFunction> ks = [library newFunctionWithName:@"triple_plus_one"];
    if (!ks) return fail("the kernel is missing from the library", nil);
    id<MTLComputePipelineState> compute = [device newComputePipelineStateWithFunction:ks error:&error];
    if (!compute) return fail("no compute pipeline", error);
    printf("metaltri: pipelines made\n");

    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:kSide
                                                                                 height:kSide
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;

    const float positions[6] = {-1, -1, 1, -1, -1, 1};
    const float colour[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    id<MTLBuffer> vb = [device newBufferWithBytes:positions length:sizeof positions options:MTLResourceStorageModeShared];
    id<MTLBuffer> ub = [device newBufferWithBytes:colour length:sizeof colour options:MTLResourceStorageModeShared];
    id<MTLBuffer> words_in = [device newBufferWithLength:kWords * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> words_out = [device newBufferWithLength:kWords * 4 options:MTLResourceStorageModeShared];
    if (!vb || !ub || !words_in || !words_out) return fail("no buffer", nil);
    uint32_t* in = words_in.contents;
    for (uint32_t i = 0; i < kWords; ++i) in[i] = i * i + 7;
    memset(words_out.contents, 0x5a, words_out.length);

    id<MTLTexture> targets[4];
    id<MTLBuffer> pixels[4];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (int i = 0; i < 4; ++i) {
      targets[i] = [device newTextureWithDescriptor:td];
      pixels[i] = [device newBufferWithLength:kSide * kSide * 4 options:MTLResourceStorageModeShared];
      if (!targets[i] || !pixels[i]) return fail("no target", nil);
      memset(pixels[i].contents, 0x5a, pixels[i].length);
      MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = targets[i];
      rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:pipelines[i]];
      [re setVertexBuffer:vb offset:0 atIndex:0];
      [re setFragmentBuffer:ub offset:0 atIndex:0];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
      [be copyFromTexture:targets[i]
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(kSide, kSide, 1)
                 toBuffer:pixels[i]
        destinationOffset:0
   destinationBytesPerRow:kSide * 4
 destinationBytesPerImage:kSide * kSide * 4];
      [be endEncoding];
    }
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:compute];
    [ce setBuffer:words_in offset:0 atIndex:0];
    [ce setBuffer:words_out offset:0 atIndex:1];
    [ce dispatchThreads:MTLSizeMake(kWords, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
      printf("metaltri: the command buffer ended with status %lu\n", (unsigned long)cb.status);
      return fail("the command buffer did not complete", cb.error);
    }
    printf("metaltri: command buffer completed, GPU time %.3f ms\n", (cb.GPUEndTime - cb.GPUStartTime) * 1000.0);

    int bad = 0;
    for (int i = 0; i < 4; ++i) bad += check_triangle(kinds[i].name, pixels[i].contents);
    const uint32_t* w = words_out.contents;
    int bad_words = 0;
    for (uint32_t i = 0; i < kWords; ++i) bad_words += w[i] != (i * i + 7) * 3 + 1;
    printf("metaltri: compute: %d of %d words wrong; word 1000 is %u\n", bad_words, kWords, w[1000]);
    if (bad || bad_words) return 1;

    // Cross-queue replaceRegion: visibility: repeatedly upload distinct pixels via replaceRegion:
    // (internal copy queue) and immediately read them back on this separate command queue.
    MTLTextureDescriptor* up_td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:16
                                                                                    height:16
                                                                                 mipmapped:NO];
    up_td.usage = MTLTextureUsageShaderRead;
    up_td.storageMode = MTLStorageModeShared;
    id<MTLTexture> upload_tex = [device newTextureWithDescriptor:up_td];
    id<MTLBuffer> readback = [device newBufferWithLength:16 * 16 * 4 options:MTLResourceStorageModeShared];
    if (!upload_tex || !readback) return fail("no upload test texture", nil);
    uint32_t src_px[16 * 16];
    int bad_upload = 0;
    for (uint32_t iter = 0; iter < 32; ++iter) {
      uint32_t expected = 0xff000000u | ((iter * 7u & 0xffu) << 16) | ((iter * 13u & 0xffu) << 8) | (iter * 29u & 0xffu);
      for (int k = 0; k < 16 * 16; ++k) src_px[k] = expected;
      [upload_tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:src_px bytesPerRow:16 * 4];
      id<MTLCommandBuffer> rcb = [queue commandBuffer];
      id<MTLBlitCommandEncoder> rbe = [rcb blitCommandEncoder];
      [rbe copyFromTexture:upload_tex
               sourceSlice:0
               sourceLevel:0
              sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(16, 16, 1)
                  toBuffer:readback
         destinationOffset:0
    destinationBytesPerRow:16 * 4
  destinationBytesPerImage:16 * 16 * 4];
      [rbe endEncoding];
      [rcb commit];
      [rcb waitUntilCompleted];
      const uint32_t* got = readback.contents;
      if (rcb.status != MTLCommandBufferStatusCompleted || got[0] != expected || got[16 * 16 - 1] != expected) {
        printf("metaltri: replaceRegion iter %u got %#x/%#x expected %#x\n", iter, got[0], got[16 * 16 - 1], expected);
        ++bad_upload;
        break;
      }
    }
    printf("metaltri: cross-queue replaceRegion: %s\n", bad_upload ? "FAIL" : "ok");
    if (bad_upload) return 1;

    // Concurrent multi-threaded replaceRegion: visibility: multiple threads upload concurrently
    // through the shared copy queue and each immediately reads back on its own command queue.
    enum { kWorkers = 4, kWorkerIters = 16 };
    _Atomic int bad_concurrent = 0;
    _Atomic int* bad_concurrent_p = &bad_concurrent;
    dispatch_apply(kWorkers, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t w) {
      @autoreleasepool {
        id<MTLCommandQueue> wq = [device newCommandQueue];
        id<MTLTexture> wtex = [device newTextureWithDescriptor:up_td];
        id<MTLBuffer> wrb = [device newBufferWithLength:16 * 16 * 4 options:MTLResourceStorageModeShared];
        if (!wq || !wtex || !wrb) {
          ++(*bad_concurrent_p);
          return;
        }
        uint32_t wpx[16 * 16];
        for (uint32_t iter = 0; iter < kWorkerIters; ++iter) {
          uint32_t expected = 0xff000000u | (((uint32_t)w * 53u + iter * 7u) & 0xffu) << 16 |
                              ((iter * 19u + (uint32_t)w * 11u) & 0xffu) << 8 |
                              ((iter * 31u + (uint32_t)w * 3u + 1u) & 0xffu);
          for (int k = 0; k < 16 * 16; ++k) wpx[k] = expected;
          [wtex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:wpx bytesPerRow:16 * 4];
          id<MTLCommandBuffer> wcb = [wq commandBuffer];
          id<MTLBlitCommandEncoder> wbe = [wcb blitCommandEncoder];
          [wbe copyFromTexture:wtex
                   sourceSlice:0
                   sourceLevel:0
                  sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(16, 16, 1)
                      toBuffer:wrb
             destinationOffset:0
        destinationBytesPerRow:16 * 4
      destinationBytesPerImage:16 * 16 * 4];
          [wbe endEncoding];
          [wcb commit];
          [wcb waitUntilCompleted];
          const uint32_t* got = wrb.contents;
          if (wcb.status != MTLCommandBufferStatusCompleted || got[0] != expected || got[16 * 16 - 1] != expected) {
            printf("metaltri: concurrent replaceRegion w=%zu iter=%u got %#x/%#x expected %#x\n",
                   w, iter, got[0], got[16 * 16 - 1], expected);
            ++(*bad_concurrent_p);
            return;
          }
        }
      }
    });
    printf("metaltri: concurrent replaceRegion: %s\n", bad_concurrent ? "FAIL" : "ok");
    if (bad_concurrent) return 1;

    // Overflow consumer (>256 live queues, RgfxCommitOrder::kSlots): a consumer queue created
    // after the commit-order table is full must still name the already-registered copy queue.
    NSMutableArray<id<MTLCommandQueue>>* hold_queues = [NSMutableArray arrayWithCapacity:260];
    for (int qi = 0; qi < 260; ++qi) {
      id<MTLCommandQueue> q = [device newCommandQueue];
      if (q) [hold_queues addObject:q];
    }
    id<MTLCommandQueue> overflow_q = [device newCommandQueue];
    if (hold_queues.count < 256 || !overflow_q) return fail("could not exhaust commit-order slots", nil);
    int bad_overflow = 0;
    for (uint32_t iter = 0; iter < 16; ++iter) {
      uint32_t expected = 0xff000000u | ((iter * 41u + 3u) & 0xffu) << 16 |
                          ((iter * 23u + 9u) & 0xffu) << 8 | ((iter * 17u + 5u) & 0xffu);
      for (int k = 0; k < 16 * 16; ++k) src_px[k] = expected;
      [upload_tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:src_px bytesPerRow:16 * 4];
      id<MTLCommandBuffer> ocb = [overflow_q commandBuffer];
      id<MTLBlitCommandEncoder> obe = [ocb blitCommandEncoder];
      [obe copyFromTexture:upload_tex
               sourceSlice:0
               sourceLevel:0
              sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(16, 16, 1)
                  toBuffer:readback
         destinationOffset:0
    destinationBytesPerRow:16 * 4
  destinationBytesPerImage:16 * 16 * 4];
      [obe endEncoding];
      [ocb commit];
      [ocb waitUntilCompleted];
      const uint32_t* got = readback.contents;
      if (ocb.status != MTLCommandBufferStatusCompleted || got[0] != expected || got[16 * 16 - 1] != expected) {
        printf("metaltri: overflow replaceRegion iter %u got %#x/%#x expected %#x\n",
               iter, got[0], got[16 * 16 - 1], expected);
        ++bad_overflow;
        break;
      }
    }
    [hold_queues removeAllObjects];
    printf("metaltri: overflow replaceRegion: %s\n", bad_overflow ? "FAIL" : "ok");
    if (bad_overflow) return 1;

  }
  printf("done\n");
  return 0;
}
