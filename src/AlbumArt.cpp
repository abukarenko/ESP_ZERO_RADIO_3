#include "AlbumArt.h"
#include "WiFiRadio.h"
#include <esp_rom_tjpgd.h>
#include <img_converters.h>
#include <memory>

namespace {
constexpr int side = 96;
struct Source {
  File &file;
  uint32_t remaining;
  uint8_t *pixels;
  int crop, x0, y0;
};

uint32_t readJpeg(esp_rom_tjpgd_dec_t *decoder, uint8_t *buffer, uint32_t length) {
  auto &src = *static_cast<Source *>(decoder->device);
  length = min(length, src.remaining);
  if (!length) return 0;
  if (buffer) length = src.file.read(buffer, length);
  else if (!src.file.seek(src.file.position()+length)) return 0;
  src.remaining -= length;
  return length;
}

// Sample the centered square directly from decoder tiles. No full-size bitmap in RAM.
uint32_t sample(esp_rom_tjpgd_dec_t *decoder, void *bitmap, esp_rom_tjpgd_rect_t *tile) {
  auto &s = *static_cast<Source *>(decoder->device);
  auto *rgb = static_cast<uint8_t *>(bitmap);
  int stride = tile->right - tile->left + 1;
  int top = max(0, ((int)tile->top-s.y0)*side/s.crop);
  int left = max(0, ((int)tile->left-s.x0)*side/s.crop);
  for (int y=top; y<side; ++y) {
    int sy = s.y0 + (y*s.crop + s.crop/2)/side;
    if (sy > tile->bottom) break;
    if (sy < tile->top) continue;
    for (int x=left; x<side; ++x) {
      int sx = s.x0 + (x*s.crop + s.crop/2)/side;
      if (sx > tile->right) break;
      if (sx < tile->left) continue;
      auto *p = rgb + 3*((sy-tile->top)*stride + sx-tile->left);
      auto *dst = s.pixels + 3*(y*side+x);
      // The ESP camera JPEG encoder expects BGR for PIXFORMAT_RGB888.
      dst[0] = p[2]; dst[1] = p[1]; dst[2] = p[0];
    }
  }
  return 1;
}

size_t collect(void *arg, size_t offset, const void *bytes, size_t len) {
  auto &art = *static_cast<AlbumArt *>(arg);
  if (!len) return 0;
  if (offset > art.capacity || len > art.capacity-offset) {
    art.overflow = true;
    return 0;
  }
  memcpy(art.jpeg+offset,bytes,len);
  art.size = offset+len;
  return len;
}
}

bool AlbumArt::load(const char *path) {
  size = 0;
  overflow = false;
  File file = SD.open(path,FILE_READ);
  uint32_t offset, length;
  char mime[32]{};
  if (!file || !findID3Cover(file,offset,length,mime,sizeof(mime)) ||
      !file.seek(offset) || file.peek()!=0xff) return false;
  constexpr size_t bytes = side*side*3;
  std::unique_ptr<uint8_t[]> pixels(new(std::nothrow) uint8_t[bytes]());
  std::unique_ptr<uint8_t[]> work(new(std::nothrow) uint8_t[4096]);
  if (!pixels || !work) return false;
  Source src{file,length,pixels.get(),0,0,0};
  esp_rom_tjpgd_dec_t decoder{};
  if (esp_rom_tjpgd_prepare(&decoder,readJpeg,work.get(),4096,&src)!=JDR_OK) return false;
  int w = decoder.width, h = decoder.height;
  if (!w || !h || w>4096 || h>4096) return false;
  int scale = 0;
  while (scale<3 && min(w,h)>=side*2) { ++scale; w/=2; h/=2; }
  src.crop = min(w,h);
  src.x0 = (w-src.crop)/2;
  src.y0 = (h-src.crop)/2;
  if (esp_rom_tjpgd_decomp(&decoder,sample,scale)!=JDR_OK) return false;
  work.reset();
  file.close();
  return fmt2jpg_cb(pixels.get(),bytes,side,side,PIXFORMAT_RGB888,84,collect,this)
         && !overflow && size>2 && jpeg[size-2]==0xff && jpeg[size-1]==0xd9;
}
