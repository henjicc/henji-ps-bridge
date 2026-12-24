// 导出模块：直接从 Photoshop 内存读合并图像和选区，避免复制文档和临时文件。只由脚本调用。
#include "pixels.h"

#ifdef _WIN32
#include <windows.h>
#define HENJI_EXPORT __declspec(dllexport)
#else
#define HENJI_EXPORT __attribute__((visibility("default")))
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "PIExport.h"
#include "PIGeneral.h"

namespace {

constexpr int32 kStrip = 256;
constexpr size_t kMaxPixels = 900u * 1024 * 1024;

#pragma pack(push, 1)
struct Header {
  int32_t left, top, right, bottom;
  uint16_t depth;
  uint8_t planes, mask;  // planes 为 0 表示只有选区，颜色由脚本另行导出
  uint32_t icc;
};
#pragma pack(pop)

std::string gCapture;

bool ReadPlane(ChannelPortProcs* procs, const ReadChannelDesc* ch, const VRect& area, int32 depth, char* out) {
  if (!ch || !ch->port || ch->depth != depth) return false;
  const int32 width = area.right - area.left, bytes = depth / 8;
  for (int32 top = area.top; top < area.bottom; top += kStrip) {
    VRect strip = area, wrote{};
    strip.top = top;
    strip.bottom = std::min(top + kStrip, area.bottom);
    PSScaling scaling{strip, strip};
    PixelMemoryDesc to{};
    to.data = out + (size_t)(top - area.top) * width * bytes;
    to.rowBits = width * depth;
    to.colBits = depth;
    to.depth = depth;
    if (procs->readPixelsProc(ch->port, &scaling, &strip, &to, &wrote) != noErr) return false;
  }
  return true;
}

// 选区位深可能跟随文档，统一成 8 位。
bool ReadMask(ChannelPortProcs* procs, const ReadChannelDesc* ch, const VRect& area, char* out, size_t count) {
  if (ch && ch->depth == 16) {
    std::vector<uint16_t> wide(count);
    if (!ReadPlane(procs, ch, area, 16, (char*)wide.data())) return false;
    for (size_t i = 0; i < count; ++i) out[i] = (char)((wide[i] * 255u + 16384u) / 32768u);
    return true;
  }
  if (ch && ch->depth == 32) {
    std::vector<float> wide(count);
    if (!ReadPlane(procs, ch, area, 32, (char*)wide.data())) return false;
    for (size_t i = 0; i < count; ++i) out[i] = (char)(int)(std::min(std::max(wide[i], 0.0f), 1.0f) * 255.0f + 0.5f);
    return true;
  }
  return ReadPlane(procs, ch, area, 8, out);
}

int16 Export(ExportRecord* r) {
  r->PluginUsing32BitCoordinates = 1;
  r->theRect = Rect{};
  r->theRect32 = VRect{};
  const ReadImageDocumentDesc* doc = r->documentInfo;
  if (!doc || !r->channelPortProcs || !r->HostSupports32BitCoordinates) return errPlugInHostInsufficient;
  const bool rgb = doc->imageMode == plugInModeRGBColor || doc->imageMode == plugInModeRGB48;
  const bool color = rgb && (doc->depth == 8 || doc->depth == 16);
  if (color && !doc->mergedCompositeChannels) return exportBadMode;

  VRect area = r->selectBBox32;
  if (!doc->selection || area.right <= area.left || area.bottom <= area.top) area = doc->bounds;
  area.left = std::max(area.left, doc->bounds.left);
  area.top = std::max(area.top, doc->bounds.top);
  area.right = std::min(area.right, doc->bounds.right);
  area.bottom = std::min(area.bottom, doc->bounds.bottom);
  if (area.right <= area.left || area.bottom <= area.top) return exportBadParameters;

  const size_t count = (size_t)(area.right - area.left) * (area.bottom - area.top);
  const size_t plane = count * (doc->depth / 8);
  Header h{area.left, area.top, area.right, area.bottom, (uint16_t)doc->depth, 0, (uint8_t)(doc->selection != nullptr), 0};
  if (doc->iCCprofileData && doc->iCCprofileSize > 0) h.icc = (uint32_t)doc->iCCprofileSize;
  if (color) h.planes = doc->mergedTransparency ? 4 : 3;
  const size_t size = sizeof(h) + plane * h.planes + (h.mask ? count : 0) + h.icc;
  if (size > kMaxPixels) return memFullErr;

  std::string out(size, '\0');
  std::memcpy(&out[0], &h, sizeof(h));
  char* p = &out[sizeof(h)];
  const ReadChannelDesc* ch = doc->mergedCompositeChannels;
  for (int i = 0; i < h.planes; ++i, p += plane) {
    if (!ReadPlane(r->channelPortProcs, i == 3 ? doc->mergedTransparency : ch, area, doc->depth, p)) return readErr;
    if (ch) ch = ch->next;
  }
  if (h.mask) {
    if (!ReadMask(r->channelPortProcs, doc->selection, area, p, count)) return readErr;
    p += count;
  }
  if (h.icc) std::memcpy(p, doc->iCCprofileData, h.icc);
  gCapture = std::move(out);
  return noErr;
}

}  // namespace

namespace henji {

std::string TakeCapture() {
  std::string out;
  out.swap(gCapture);
  return out;
}

}  // namespace henji

extern "C" HENJI_EXPORT void ExportMain(const int16 selector, ExportRecord* record, intptr_t*, int16* result) {
  // Photoshop 每进出一次插件阶段都要禁用、启用全部面板，约 0.15 秒。
  // 所以在准备阶段就读完，再以“用户取消”结束，跳过其余阶段；脚本以是否收到像素判断成败。
  if (selector != exportSelectorPrepare && selector != exportSelectorStart) return;
  try {
    *result = Export(record);
    if (*result == noErr) *result = userCanceledErr;
    else if (selector == exportSelectorPrepare) *result = noErr;  // 留到开始阶段再试
  } catch (...) {
    *result = memFullErr;  // 只可能是内存不足
  }
}
