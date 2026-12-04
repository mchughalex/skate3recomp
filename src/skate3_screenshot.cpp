#include "skate3_screenshot.h"

#include <rex/logging.h>
#include <rex/ui/presenter.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

// gdiplus.h uses unqualified min/max, which NOMINMAX removes.
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <objidl.h>
#include <gdiplus.h>

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif
#endif  // _WIN32

namespace skate3::screenshot {
namespace {

std::atomic<void*> g_remembered_window{nullptr};
std::atomic<rex::ui::Presenter*> g_remembered_presenter{nullptr};

// Self-contained, cross-platform PNG writer (24-bit RGB, valid zlib stored
// DEFLATE stream). Zero external dependencies; used on Linux/macOS and as a
// fallback on Windows.
uint32_t PngCrc32(const uint8_t* data, size_t len) {
  static uint32_t table[256];
  static bool initialized = [] {
    for (uint32_t n = 0; n < 256; ++n) {
      uint32_t c = n;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      table[n] = c;
    }
    return true;
  }();
  (void)initialized;
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  }
  return c ^ 0xFFFFFFFFu;
}

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(uint8_t((v >> 24) & 0xFFu));
  out.push_back(uint8_t((v >> 16) & 0xFFu));
  out.push_back(uint8_t((v >> 8) & 0xFFu));
  out.push_back(uint8_t(v & 0xFFu));
}

void AppendPngChunk(std::vector<uint8_t>& out, const char type[4],
                    const uint8_t* data, size_t len) {
  AppendBe32(out, uint32_t(len));
  const size_t type_offset = out.size();
  out.insert(out.end(), type, type + 4);
  if (len > 0) {
    out.insert(out.end(), data, data + len);
  }
  const uint32_t crc = PngCrc32(out.data() + type_offset, 4 + len);
  AppendBe32(out, crc);
}

bool WriteRawImagePngPortable(const rex::ui::RawImage& img,
                              const std::filesystem::path& path) {
  if (img.width == 0 || img.height == 0 || img.data.empty()) {
    return false;
  }
  const size_t row_bytes = 1 + size_t(img.width) * 3;  // filter byte + RGB
  const size_t raw_size = row_bytes * img.height;

  std::vector<uint8_t> scanlines(raw_size);
  for (uint32_t y = 0; y < img.height; ++y) {
    uint8_t* dst = scanlines.data() + size_t(y) * row_bytes;
    const uint8_t* src = img.data.data() + size_t(y) * img.stride;
    dst[0] = 0;  // filter type 0 (None)
    uint8_t* px = dst + 1;
    for (uint32_t x = 0; x < img.width; ++x) {
      px[0] = src[0];
      px[1] = src[1];
      px[2] = src[2];
      px += 3;
      src += 4;
    }
  }

  // Adler-32 over uncompressed scanlines.
  uint32_t s1 = 1, s2 = 0;
  constexpr uint32_t kModAdler = 65521u;
  for (size_t i = 0; i < raw_size; ++i) {
    s1 = (s1 + scanlines[i]) % kModAdler;
    s2 = (s2 + s1) % kModAdler;
  }
  const uint32_t adler = (s2 << 16) | s1;

  // Zlib stream: 2-byte header (0x78, 0x01) + stored DEFLATE blocks (<=65535B) + Adler-32.
  constexpr size_t kMaxBlock = 65535;
  const size_t block_count = (raw_size + kMaxBlock - 1) / kMaxBlock;
  std::vector<uint8_t> zlib;
  zlib.reserve(2 + raw_size + block_count * 5 + 4);
  zlib.push_back(0x78);
  zlib.push_back(0x01);
  size_t offset = 0;
  while (offset < raw_size) {
    const size_t chunk = std::min(kMaxBlock, raw_size - offset);
    const bool last = (offset + chunk) >= raw_size;
    const uint16_t len = uint16_t(chunk);
    const uint16_t nlen = uint16_t(~len);
    zlib.push_back(last ? 0x01 : 0x00);
    zlib.push_back(uint8_t(len & 0xFFu));
    zlib.push_back(uint8_t((len >> 8) & 0xFFu));
    zlib.push_back(uint8_t(nlen & 0xFFu));
    zlib.push_back(uint8_t((nlen >> 8) & 0xFFu));
    zlib.insert(zlib.end(), scanlines.data() + offset,
                scanlines.data() + offset + chunk);
    offset += chunk;
  }
  AppendBe32(zlib, adler);

  std::vector<uint8_t> png;
  png.reserve(64 + zlib.size());
  static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  png.insert(png.end(), kSig, kSig + 8);

  uint8_t ihdr[13] = {};
  ihdr[0] = uint8_t((img.width >> 24) & 0xFFu);
  ihdr[1] = uint8_t((img.width >> 16) & 0xFFu);
  ihdr[2] = uint8_t((img.width >> 8) & 0xFFu);
  ihdr[3] = uint8_t(img.width & 0xFFu);
  ihdr[4] = uint8_t((img.height >> 24) & 0xFFu);
  ihdr[5] = uint8_t((img.height >> 16) & 0xFFu);
  ihdr[6] = uint8_t((img.height >> 8) & 0xFFu);
  ihdr[7] = uint8_t(img.height & 0xFFu);
  ihdr[8] = 8;   // bit depth
  ihdr[9] = 2;   // color type: truecolor RGB
  ihdr[10] = 0;  // compression: deflate
  ihdr[11] = 0;  // filter: adaptive
  ihdr[12] = 0;  // interlace: none
  AppendPngChunk(png, "IHDR", ihdr, sizeof(ihdr));
  AppendPngChunk(png, "IDAT", zlib.data(), zlib.size());
  AppendPngChunk(png, "IEND", nullptr, 0);

  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f.is_open()) {
    REXLOG_ERROR("screenshot: failed to open {} for write", path.string());
    return false;
  }
  f.write(reinterpret_cast<const char*>(png.data()),
          static_cast<std::streamsize>(png.size()));
  if (!f.good()) {
    REXLOG_ERROR("screenshot: write failed for {}", path.string());
    return false;
  }
  REXLOG_INFO("screenshot: saved {} ({}x{})", path.string(), img.width,
              img.height);
  return true;
}

#if defined(_WIN32)

bool EnsureGdiplus() {
  static bool initialized = [] {
    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR token = 0;
    return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
  }();
  return initialized;
}

bool PngEncoderClsid(CLSID* clsid) {
  UINT count = 0;
  UINT bytes = 0;
  if (Gdiplus::GetImageEncodersSize(&count, &bytes) != Gdiplus::Ok || bytes == 0) {
    return false;
  }
  std::string storage(bytes, '\0');
  auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(storage.data());
  if (Gdiplus::GetImageEncoders(count, bytes, codecs) != Gdiplus::Ok) {
    return false;
  }
  for (UINT i = 0; i < count; ++i) {
    if (wcscmp(codecs[i].MimeType, L"image/png") == 0) {
      *clsid = codecs[i].Clsid;
      return true;
    }
  }
  return false;
}

bool WriteRawImagePngGdiplus(const rex::ui::RawImage& img,
                             const std::filesystem::path& path) {
  if (!EnsureGdiplus()) {
    return false;
  }
  CLSID png;
  if (!PngEncoderClsid(&png)) {
    return false;
  }
  const int w = int(img.width);
  const int h = int(img.height);
  const int stride = w * 4;
  // RawImage is R8G8B8X8; GDI+ PixelFormat32bppRGB expects B8G8R8X8.
  std::vector<uint8_t> bgrx(size_t(stride) * size_t(h));
  for (int y = 0; y < h; ++y) {
    const uint8_t* src = img.data.data() + size_t(y) * img.stride;
    uint8_t* dst = bgrx.data() + size_t(y) * size_t(stride);
    for (int x = 0; x < w; ++x) {
      dst[0] = src[2];
      dst[1] = src[1];
      dst[2] = src[0];
      dst[3] = 0xFF;
      src += 4;
      dst += 4;
    }
  }
  Gdiplus::Bitmap bmp(w, h, stride, PixelFormat32bppRGB, bgrx.data());
  if (bmp.GetLastStatus() != Gdiplus::Ok) {
    return false;
  }
  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  if (bmp.Save(path.wstring().c_str(), &png, nullptr) != Gdiplus::Ok) {
    return false;
  }
  REXLOG_INFO("screenshot: saved {} ({}x{})", path.string(), img.width,
              img.height);
  return true;
}

std::filesystem::path ScreenshotPath(const char* tag) {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  localtime_s(&tm, &t);
  char name[96];
  if (tag != nullptr && tag[0] != '\0') {
    std::snprintf(name, sizeof(name), "shot_%04d%02d%02d_%02d%02d%02d_%s.png",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                  tm.tm_sec, tag);
  } else {
    std::snprintf(name, sizeof(name), "shot_%04d%02d%02d_%02d%02d%02d.png",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
                  tm.tm_sec);
  }
  return std::filesystem::absolute(std::filesystem::path("screenshots") / name);
}

void EncodeAndSave(HBITMAP bitmap, int crop_x, int crop_y, int crop_w, int crop_h,
                   std::filesystem::path path) {
  if (!EnsureGdiplus()) {
    REXLOG_ERROR("screenshot: GDI+ startup failed");
    DeleteObject(bitmap);
    return;
  }
  CLSID png;
  if (!PngEncoderClsid(&png)) {
    REXLOG_ERROR("screenshot: no PNG encoder");
    DeleteObject(bitmap);
    return;
  }
  Gdiplus::Bitmap full(bitmap, nullptr);
  std::unique_ptr<Gdiplus::Bitmap> crop(
      full.Clone(crop_x, crop_y, crop_w, crop_h, PixelFormat32bppRGB));
  DeleteObject(bitmap);
  if (!crop || crop->GetLastStatus() != Gdiplus::Ok) {
    REXLOG_ERROR("screenshot: client-area crop failed");
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  if (crop->Save(path.wstring().c_str(), &png, nullptr) != Gdiplus::Ok) {
    REXLOG_ERROR("screenshot: PNG save failed for {}", path.string());
    return;
  }
  REXLOG_INFO("screenshot: saved {} ({}x{})", path.string(), crop_w, crop_h);
}

#endif  // _WIN32

bool SaveRawImagePng(const rex::ui::RawImage& img,
                     const std::filesystem::path& path) {
#if defined(_WIN32)
  if (WriteRawImagePngGdiplus(img, path)) {
    return true;
  }
#endif
  return WriteRawImagePngPortable(img, path);
}

}  // namespace

void RememberWindow(void* hwnd) {
  g_remembered_window.store(hwnd, std::memory_order_relaxed);
}

void* RememberedWindow() { return g_remembered_window.load(std::memory_order_relaxed); }

void RememberPresenter(rex::ui::Presenter* presenter) {
  g_remembered_presenter.store(presenter, std::memory_order_relaxed);
}

rex::ui::Presenter* RememberedPresenter() {
  return g_remembered_presenter.load(std::memory_order_relaxed);
}

bool CaptureGuestOutputToPath(const std::filesystem::path& output_path,
                              bool sync) {
  rex::ui::Presenter* presenter = RememberedPresenter();
  if (presenter == nullptr) {
    REXLOG_WARN("screenshot: no presenter available for guest output capture");
    return false;
  }
  auto img = std::make_shared<rex::ui::RawImage>();
  if (!presenter->CaptureGuestOutput(*img) || img->width == 0 ||
      img->height == 0 || img->data.empty()) {
    REXLOG_WARN("screenshot: presenter guest output capture failed for {}",
                output_path.string());
    return false;
  }
  const std::filesystem::path abs_path = std::filesystem::absolute(output_path);
  if (sync) {
    return SaveRawImagePng(*img, abs_path);
  }
  std::thread([img = std::move(img), abs_path]() {
    SaveRawImagePng(*img, abs_path);
  }).detach();
  return true;
}

#if defined(_WIN32)

void CaptureWindow(void* window_handle, const char* tag) {
  HWND hwnd = static_cast<HWND>(window_handle);
  if (hwnd == nullptr) {
    REXLOG_WARN("screenshot: no window handle");
    return;
  }
  RECT wr{};
  RECT cr{};
  if (!GetWindowRect(hwnd, &wr) || !GetClientRect(hwnd, &cr)) {
    REXLOG_WARN("screenshot: window rect query failed");
    return;
  }
  const int win_w = wr.right - wr.left;
  const int win_h = wr.bottom - wr.top;
  const int crop_w = cr.right - cr.left;
  const int crop_h = cr.bottom - cr.top;
  if (win_w <= 0 || win_h <= 0 || crop_w <= 0 || crop_h <= 0) {
    REXLOG_WARN("screenshot: window is zero-sized (minimized?)");
    return;
  }
  POINT client_origin{0, 0};
  ClientToScreen(hwnd, &client_origin);

  HDC screen_dc = GetDC(nullptr);
  HDC mem_dc = CreateCompatibleDC(screen_dc);
  HBITMAP bitmap = CreateCompatibleBitmap(screen_dc, win_w, win_h);
  HGDIOBJ old = SelectObject(mem_dc, bitmap);
  const BOOL printed = PrintWindow(hwnd, mem_dc, PW_RENDERFULLCONTENT);
  SelectObject(mem_dc, old);
  DeleteDC(mem_dc);
  ReleaseDC(nullptr, screen_dc);
  if (!printed) {
    DeleteObject(bitmap);
    REXLOG_WARN("screenshot: PrintWindow failed");
    return;
  }

  std::thread(EncodeAndSave, bitmap, int(client_origin.x - wr.left),
              int(client_origin.y - wr.top), crop_w, crop_h, ScreenshotPath(tag))
      .detach();
}

#else  // !_WIN32

void CaptureWindow(void* /*window_handle*/, const char* tag) {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  localtime_r(&t, &tm);
  char name[96];
  if (tag != nullptr && tag[0] != '\0') {
    std::snprintf(name, sizeof(name), "shot_%04d%02d%02d_%02d%02d%02d_%s.png",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                  tm.tm_min, tm.tm_sec, tag);
  } else {
    std::snprintf(name, sizeof(name), "shot_%04d%02d%02d_%02d%02d%02d.png",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                  tm.tm_min, tm.tm_sec);
  }
  CaptureGuestOutputToPath(std::filesystem::path("screenshots") / name, false);
}

#endif  // _WIN32

}  // namespace skate3::screenshot
