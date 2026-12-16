// Host fixture: drive the real JpegToFramebufferConverter (with the real JPEGDEC) over a
// small and a large baseline JPEG. The decode peak is the fixed JPEGDEC object plus the
// streamed cache band, so the gate (sizeof(JPEGDEC) + 4 KB) admits both images at a
// simulated largest block far below the old 53 KB estimate, and refuses cleanly (no decode,
// untouched framebuffer) one byte below it. This is the evidence the device run could not
// produce: the SD card had no illustrated book.
#include <JPEGDEC.h>
#include <JpegToFramebufferConverter.h>
#include <esp_heap_caps.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "GfxRenderer.h"

static int failures = 0;
static void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

namespace {

// True when every framebuffer byte is still the cleared 0xFF the constructor wrote.
bool framebufferUntouched(const GfxRenderer& renderer) {
  for (const uint8_t byte : renderer.framebuffer()) {
    if (byte != 0xFF) return false;
  }
  return true;
}

bool decode(JpegToFramebufferConverter& converter, GfxRenderer& renderer, const std::string& path,
            const std::string& cachePath, const size_t largestBlock) {
  hostLargestFreeBlock() = largestBlock;
  hostFreeHeap() = largestBlock;
  RenderConfig config;
  config.x = 0;
  config.y = 0;
  config.maxWidth = GfxRenderer::kLogicalWidth;
  config.maxHeight = GfxRenderer::kLogicalHeight - 72;
  config.useGrayscale = true;
  config.useDithering = true;
  config.cachePath = cachePath.c_str();
  return converter.decodeToFramebuffer(path.c_str(), renderer, config);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::printf("usage: %s <fixture-dir> <scratch-dir>\n", argv[0]);
    return 2;
  }
  const std::string fixtureDir = argv[1];
  const std::string scratchDir = argv[2];
  const std::string smallPath = fixtureDir + "/small_135x226.jpg";
  const std::string largePath = fixtureDir + "/large_600x800.jpg";
  const std::string smallCache = scratchDir + "/small.pxc";
  const std::string largeCache = scratchDir + "/large.pxc";

  JpegToFramebufferConverter converter;
  const size_t need = converter.requiredHeapBytes();
  std::printf("measured need=%zu (sizeof(JPEGDEC)=%zu + 4096 headroom)\n", need, sizeof(JPEGDEC));
  // A heap the device actually has (~23-30 KB free), well below the old 53 KB estimate.
  constexpr size_t kSimulatedMaxAlloc = 24 * 1024;
  require(need > 0 && need <= kSimulatedMaxAlloc, "the gate must fit the simulated device heap");
  require(need == sizeof(JPEGDEC) + 4096, "the gate must be the decoder object plus the headroom");

  // Small image: decodes on a device-sized heap, and writes the framebuffer.
  {
    GfxRenderer renderer;
    const bool ok = decode(converter, renderer, smallPath, smallCache, kSimulatedMaxAlloc);
    require(ok, "small image must decode at the measured gate");
    require(!framebufferUntouched(renderer), "small image must write pixels");
  }

  // Small image one byte short: refused before the decoder, framebuffer untouched.
  {
    GfxRenderer renderer;
    const bool ok = decode(converter, renderer, smallPath, smallCache, need - 1);
    require(!ok, "small image must be refused below the gate");
    require(framebufferUntouched(renderer), "the refused decode must not run the decoder");
  }

  // Large image: the peak is fixed, so it decodes on the same device-sized heap.
  {
    GfxRenderer renderer;
    const bool ok = decode(converter, renderer, largePath, largeCache, kSimulatedMaxAlloc);
    require(ok, "large image must decode at the same gate (fixed decode peak)");
    require(!framebufferUntouched(renderer), "large image must write pixels");
  }

  // Large image one byte short: refused cleanly too.
  {
    GfxRenderer renderer;
    const bool ok = decode(converter, renderer, largePath, largeCache, need - 1);
    require(!ok, "large image must be refused below the gate");
    require(framebufferUntouched(renderer), "the refused large decode must not run the decoder");
  }

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("JPEG_DECODE_FIXTURE_OK\n");
  return 0;
}
