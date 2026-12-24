// 导出模块：直接从 Photoshop 内存读合并图像、选区或各图层缩略图/像素，避免复制文档和临时文件。只由脚本调用。
#include "pixels.h"

#ifdef _WIN32
#include <windows.h>
#define HENJI_EXPORT __declspec(dllexport)
#else
#define HENJI_EXPORT __attribute__((visibility("default")))
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "PIActions.h"
#include "PIExport.h"
#include "PIGeneral.h"

namespace {

constexpr int32 kStrip = 256;
constexpr size_t kMaxPixels = 900u * 1024 * 1024;
constexpr size_t kMaxThumbPackBytes = 48u * 1024 * 1024;

// Script descriptor parameter keys (4-char OSType integer keys).
constexpr DescriptorKeyID kKeyMode = 'hjMd';      // 0 = merged (legacy), 1 = layerThumbs, 2 = singleLayer
constexpr DescriptorKeyID kKeyMaxEdge = 'hjMx';   // max thumbnail/layer edge (px)
constexpr DescriptorKeyID kKeyMaxCount = 'hjCn';  // max layers in mode 1
constexpr DescriptorKeyID kKeyLayerId = 'hjLy';   // target sheetID in mode 2
constexpr DescriptorKeyID kKeyCompEdge = 'hjCm';  // optional scaled merged composite edge in mode 1

constexpr int32 kModeMerged = 0;
constexpr int32 kModeLayerThumbs = 1;
constexpr int32 kModeSingleLayer = 2;
constexpr uint32_t kCompositeSheetID = 0xFFFFFFFFu;

#pragma pack(push, 1)
struct Header {
  int32_t left, top, right, bottom;
  uint16_t depth;
  uint8_t planes, mask;  // planes 为 0 表示只有选区，颜色由脚本另行导出
  uint32_t icc;
};

struct LayerPackHeader {
  char magic[4];  // {'H', 'J', 'L', 'T'}
  uint16_t version;
  uint16_t flags;  // bit 0: includes merged composite entry (sheetID == 0)
  uint32_t docWidth;
  uint32_t docHeight;
  uint32_t iccSize;
  uint32_t count;
};

struct LayerEntryHeader {
  uint32_t sheetID;  // 0xFFFFFFFF = merged composite, 0..N-1 = 0-based ReadLayerDesc::sheetID
  int32_t left;
  int32_t top;
  int32_t right;
  int32_t bottom;
  uint16_t width;
  uint16_t height;
  uint8_t planes;  // 3 (RGB) or 4 (RGBA), 8-bit chunky interleaved
  uint8_t flags;   // bit 0: visible, bit 1: pixelBased, bit 2: rendered, bit 3: adjustor
  uint16_t reserved;
};
#pragma pack(pop)

struct CaptureParams {
  int32 mode = kModeMerged;
  int32 maxEdge = 56;
  int32 maxCount = 128;
  int32 layerId = -1;
  int32 compEdge = 512;
};

std::string gCapture;

CaptureParams ParseParams(const ExportRecord* r) {
  CaptureParams p;
  if (!r || !r->descriptorParameters || !r->descriptorParameters->descriptor) {
    return p;
  }

  // Prefer modern PSActionDescriptorProcs::HandleToDescriptor (matches Adobe Export SDK).
  if (r->sSPBasic) {
    PSActionDescriptorProcs* descProcs = nullptr;
    if (r->sSPBasic->AcquireSuite(kPSActionDescriptorSuite, kPSActionDescriptorSuiteVersion,
                                  const_cast<const void**>(reinterpret_cast<void**>(&descProcs))) == kSPNoError &&
        descProcs) {
      PIActionDescriptor desc = nullptr;
      if (descProcs->HandleToDescriptor(r->descriptorParameters->descriptor, &desc) == kSPNoError && desc) {
        int32 val = 0;
        if (descProcs->GetInteger(desc, kKeyMode, &val) == kSPNoError) p.mode = val;
        if (descProcs->GetInteger(desc, kKeyMaxEdge, &val) == kSPNoError) p.maxEdge = val;
        if (descProcs->GetInteger(desc, kKeyMaxCount, &val) == kSPNoError) p.maxCount = val;
        if (descProcs->GetInteger(desc, kKeyLayerId, &val) == kSPNoError) p.layerId = val;
        if (descProcs->GetInteger(desc, kKeyCompEdge, &val) == kSPNoError) p.compEdge = val;
        descProcs->Free(desc);
        r->sSPBasic->ReleaseSuite(kPSActionDescriptorSuite, kPSActionDescriptorSuiteVersion);
        return p;
      }
      r->sSPBasic->ReleaseSuite(kPSActionDescriptorSuite, kPSActionDescriptorSuiteVersion);
    }
  }

  if (!r->descriptorParameters->readDescriptorProcs) {
    return p;
  }
  ReadDescriptorProcs* procs = r->descriptorParameters->readDescriptorProcs;
  PIReadDescriptor token = procs->openReadDescriptorProc(r->descriptorParameters->descriptor, nullptr);
  if (!token) return p;
  DescriptorKeyID key = 0;
  DescriptorTypeID type = 0;
  int32 flags = 0;
  while (procs->getKeyProc(token, &key, &type, &flags)) {
    int32 val = 0;
    if (key == kKeyMode) {
      if (procs->getIntegerProc(token, &val) == noErr) p.mode = val;
    } else if (key == kKeyMaxEdge) {
      if (procs->getIntegerProc(token, &val) == noErr) p.maxEdge = val;
    } else if (key == kKeyMaxCount) {
      if (procs->getIntegerProc(token, &val) == noErr) p.maxCount = val;
    } else if (key == kKeyLayerId) {
      if (procs->getIntegerProc(token, &val) == noErr) p.layerId = val;
    } else if (key == kKeyCompEdge) {
      if (procs->getIntegerProc(token, &val) == noErr) p.compEdge = val;
    }
  }
  procs->closeReadDescriptorProc(token);
  return p;
}

bool IsNonEmptyRect(const VRect& rc) {
  return rc.right > rc.left && rc.bottom > rc.top;
}

VRect ChannelBestBounds(const ReadChannelDesc* ch) {
  VRect empty{};
  if (!ch) return empty;
  if (ch->maxVersion >= 5 && IsNonEmptyRect(ch->limitBounds)) return ch->limitBounds;
  if (IsNonEmptyRect(ch->bounds)) return ch->bounds;
  return empty;
}

void ComputeScaledSize(int32 srcW, int32 srcH, int32 maxEdge, int32& outW, int32& outH) {
  outW = std::max<int32>(1, srcW);
  outH = std::max<int32>(1, srcH);
  if (maxEdge <= 0) return;
  const int32 longest = std::max(outW, outH);
  if (longest <= maxEdge) return;
  const double scale = static_cast<double>(maxEdge) / static_cast<double>(longest);
  outW = std::max<int32>(1, static_cast<int32>(std::lround(outW * scale)));
  outH = std::max<int32>(1, static_cast<int32>(std::lround(outH * scale)));
}

bool ReadPlane(ChannelPortProcs* procs, const ReadChannelDesc* ch, const VRect& area, int32 depth, char* out) {
  if (!ch || !ch->port || ch->depth != depth) return false;
  const int32 width = area.right - area.left, bytes = depth / 8;
  for (int32 top = area.top; top < area.bottom; top += kStrip) {
    VRect strip = area, wrote{};
    strip.top = top;
    strip.bottom = std::min(top + kStrip, area.bottom);
    PSScaling scaling{};
    scaling.sourceRect = strip;
    scaling.destinationRect = strip;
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

// 用 Photoshop 原生 ChannelPort 金字塔缩放读取单通道并统一为 8 位。
bool ReadChannelScaled8(ChannelPortProcs* procs, const ReadChannelDesc* ch, const VRect& srcRect, int32 dstW,
                        int32 dstH, uint8_t* out, uint8_t defaultFill, bool gamma32, bool* coveredAll = nullptr) {
  if (!ch || !ch->port || dstW <= 0 || dstH <= 0) return false;
  const int32 depth = ch->depth;
  if (depth != 8 && depth != 16 && depth != 32) return false;

  const size_t total = static_cast<size_t>(dstW) * static_cast<size_t>(dstH);
  std::memset(out, defaultFill, total);

  PSScaling scaling{};
  scaling.sourceRect = srcRect;
  scaling.destinationRect.top = 0;
  scaling.destinationRect.left = 0;
  scaling.destinationRect.bottom = dstH;
  scaling.destinationRect.right = dstW;

  bool allCovered = true;
  if (depth == 8) {
    for (int32 top = 0; top < dstH; top += kStrip) {
      VRect strip{};
      strip.top = top;
      strip.left = 0;
      strip.bottom = std::min(top + kStrip, dstH);
      strip.right = dstW;
      VRect wrote{};
      PixelMemoryDesc to{};
      to.data = out + static_cast<size_t>(top) * dstW;
      to.rowBits = dstW * 8;
      to.colBits = 8;
      to.depth = 8;
      if (procs->readPixelsProc(ch->port, &scaling, &strip, &to, &wrote) != noErr) return false;
      if (wrote.top > strip.top || wrote.left > strip.left || wrote.bottom < strip.bottom || wrote.right < strip.right) {
        allCovered = false;
      }
    }
  } else if (depth == 16) {
    const uint16_t fill16 = defaultFill == 0 ? 0 : static_cast<uint16_t>((static_cast<uint32_t>(defaultFill) * 32768u + 127u) / 255u);
    std::vector<uint16_t> wide(total, fill16);
    for (int32 top = 0; top < dstH; top += kStrip) {
      VRect strip{};
      strip.top = top;
      strip.left = 0;
      strip.bottom = std::min(top + kStrip, dstH);
      strip.right = dstW;
      VRect wrote{};
      PixelMemoryDesc to{};
      to.data = wide.data() + static_cast<size_t>(top) * dstW;
      to.rowBits = dstW * 16;
      to.colBits = 16;
      to.depth = 16;
      if (procs->readPixelsProc(ch->port, &scaling, &strip, &to, &wrote) != noErr) return false;
      if (wrote.top > strip.top || wrote.left > strip.left || wrote.bottom < strip.bottom || wrote.right < strip.right) {
        allCovered = false;
      }
    }
    for (size_t i = 0; i < total; ++i) {
      const uint32_t clamped = std::min<uint32_t>(wide[i], 32768u);
      out[i] = static_cast<uint8_t>((clamped * 255u + 16384u) / 32768u);
    }
  } else {
    const float fill32 = static_cast<float>(defaultFill) / 255.0f;
    std::vector<float> wide(total, fill32);
    for (int32 top = 0; top < dstH; top += kStrip) {
      VRect strip{};
      strip.top = top;
      strip.left = 0;
      strip.bottom = std::min(top + kStrip, dstH);
      strip.right = dstW;
      VRect wrote{};
      PixelMemoryDesc to{};
      to.data = wide.data() + static_cast<size_t>(top) * dstW;
      to.rowBits = dstW * 32;
      to.colBits = 32;
      to.depth = 32;
      if (procs->readPixelsProc(ch->port, &scaling, &strip, &to, &wrote) != noErr) return false;
      if (wrote.top > strip.top || wrote.left > strip.left || wrote.bottom < strip.bottom || wrote.right < strip.right) {
        allCovered = false;
      }
    }
    for (size_t i = 0; i < total; ++i) {
      float v = std::min(std::max(wide[i], 0.0f), 1.0f);
      if (gamma32) v = std::pow(v, 1.0f / 2.2f);
      out[i] = static_cast<uint8_t>(static_cast<int>(v * 255.0f + 0.5f));
    }
  }
  if (coveredAll) *coveredAll = allCovered;
  return true;
}

bool IsRgbMode(int32 mode) {
  return mode == plugInModeRGBColor || mode == plugInModeRGB48 || mode == plugInModeRGB96;
}

bool IsGrayMode(int32 mode) {
  return mode == plugInModeGrayScale || mode == plugInModeGray16 || mode == plugInModeGray32;
}

bool ResolveColorChannels(const ReadChannelDesc* list, int32 imageMode, const ReadChannelDesc* outCh[3], bool& isGray) {
  outCh[0] = outCh[1] = outCh[2] = nullptr;
  isGray = false;
  if (!list) return false;
  if (IsGrayMode(imageMode)) {
    if (!list->port) return false;
    outCh[0] = list;
    isGray = true;
    return true;
  }
  if (!IsRgbMode(imageMode)) return false;

  const ReadChannelDesc* positional[3] = {nullptr, nullptr, nullptr};
  int posIdx = 0;
  for (const ReadChannelDesc* ch = list; ch; ch = ch->next) {
    if (!ch->port) continue;
    if (ch->channelType == ctRed && !outCh[0]) outCh[0] = ch;
    else if (ch->channelType == ctGreen && !outCh[1]) outCh[1] = ch;
    else if (ch->channelType == ctBlue && !outCh[2]) outCh[2] = ch;
    if (posIdx < 3) positional[posIdx++] = ch;
  }
  for (int i = 0; i < 3; ++i) {
    if (!outCh[i]) outCh[i] = positional[i];
  }
  return outCh[0] && outCh[1] && outCh[2];
}

// 读取一组彩色通道 (+ 可选透明度 + 可选蒙版) 为交错 RGB/RGBA 8 位缓冲。
bool ReadChunkyEntry(ChannelPortProcs* procs, int32 imageMode, const ReadChannelDesc* colorList,
                     const ReadChannelDesc* transparency, const ReadChannelDesc* maskCh, const VRect& srcRect,
                     int32 dstW, int32 dstH, bool applyMaskIfComplete, uint8_t& outPlanes, std::vector<uint8_t>& outBuf,
                     bool& outAllTransparent) {
  outAllTransparent = false;
  const ReadChannelDesc* ch[3] = {nullptr, nullptr, nullptr};
  bool isGray = false;
  if (!ResolveColorChannels(colorList, imageMode, ch, isGray)) return false;

  const size_t total = static_cast<size_t>(dstW) * static_cast<size_t>(dstH);
  const bool hasAlpha = (transparency != nullptr && transparency->port != nullptr);
  const bool hasEnabledMask = applyMaskIfComplete && maskCh != nullptr && maskCh->port != nullptr &&
                              (maskCh->maxVersion < 4 || maskCh->isEnabled);
  outPlanes = (hasAlpha || hasEnabledMask) ? 4 : 3;

  std::vector<uint8_t> rBuf(total), gBuf, bBuf, aBuf, mBuf;
  if (!ReadChannelScaled8(procs, ch[0], srcRect, dstW, dstH, rBuf.data(), 0, true)) return false;
  if (!isGray) {
    gBuf.resize(total);
    bBuf.resize(total);
    if (!ReadChannelScaled8(procs, ch[1], srcRect, dstW, dstH, gBuf.data(), 0, true)) return false;
    if (!ReadChannelScaled8(procs, ch[2], srcRect, dstW, dstH, bBuf.data(), 0, true)) return false;
  }
  if (hasAlpha) {
    aBuf.resize(total);
    if (!ReadChannelScaled8(procs, transparency, srcRect, dstW, dstH, aBuf.data(), 0, false)) return false;
  } else if (hasEnabledMask) {
    aBuf.assign(total, 255);
  }
  if (hasEnabledMask) {
    mBuf.resize(total);
    bool maskComplete = false;
    if (!ReadChannelScaled8(procs, maskCh, srcRect, dstW, dstH, mBuf.data(), 255, false, &maskComplete)) {
      return false;
    }
    if (!maskComplete) {
      // Partial mask bounds have an implicit out-of-bounds fill color not exposed on ReadChannelDesc.
      return false;
    }
    const bool invert = (maskCh->channelType == ctInvertedLayerMask);
    for (size_t i = 0; i < total; ++i) {
      const uint32_t mv = invert ? static_cast<uint32_t>(255 - mBuf[i]) : static_cast<uint32_t>(mBuf[i]);
      aBuf[i] = static_cast<uint8_t>((static_cast<uint32_t>(aBuf[i]) * mv + 127u) / 255u);
    }
  }

  outBuf.resize(total * outPlanes);
  bool anyOpaque = (outPlanes == 3);
  for (size_t i = 0; i < total; ++i) {
    const size_t base = i * outPlanes;
    outBuf[base] = rBuf[i];
    outBuf[base + 1] = isGray ? rBuf[i] : gBuf[i];
    outBuf[base + 2] = isGray ? rBuf[i] : bBuf[i];
    if (outPlanes == 4) {
      const uint8_t a = aBuf[i];
      outBuf[base + 3] = a;
      if (a > 0) anyOpaque = true;
    }
  }
  outAllTransparent = !anyOpaque;
  return true;
}

VRect ResolveLayerBounds(const ReadLayerDesc* layer, const ReadChannelDesc* firstColor) {
  if (layer->transparency) {
    VRect tb = ChannelBestBounds(layer->transparency);
    if (IsNonEmptyRect(tb)) return tb;
  }
  VRect cb = ChannelBestBounds(firstColor);
  if (IsNonEmptyRect(cb)) {
    // Only fall back to composite channel bounds when transparency is absent or layer is generated/rendered.
    if (!layer->transparency || (layer->maxVersion >= 2 && (layer->isContentGenerator || layer->isRendered))) {
      return cb;
    }
  }
  return VRect{};
}

uint8_t PackLayerFlags(const ReadLayerDesc* layer) {
  uint8_t f = 0;
  if (layer->maxVersion < 2 || layer->isVisible) f |= 1u << 0;
  if (layer->isPixelBased) f |= 1u << 1;
  if (layer->maxVersion >= 2 && layer->isRendered) f |= 1u << 2;
  if (layer->maxVersion >= 2 && layer->isAdjustor) f |= 1u << 3;
  return f;
}

void AppendEntry(std::string& out, uint32_t sheetID, const VRect& srcRect, int32 dstW, int32 dstH, uint8_t planes,
                 uint8_t flags, const std::vector<uint8_t>& pixels) {
  LayerEntryHeader eh{};
  eh.sheetID = sheetID;
  eh.left = srcRect.left;
  eh.top = srcRect.top;
  eh.right = srcRect.right;
  eh.bottom = srcRect.bottom;
  eh.width = static_cast<uint16_t>(dstW);
  eh.height = static_cast<uint16_t>(dstH);
  eh.planes = planes;
  eh.flags = flags;
  eh.reserved = 0;
  out.append(reinterpret_cast<const char*>(&eh), sizeof(eh));
  out.append(reinterpret_cast<const char*>(pixels.data()), pixels.size());
}

int16 ExportLayerThumbs(ExportRecord* r, const CaptureParams& params) {
  const ReadImageDocumentDesc* doc = r->documentInfo;
  if (!IsRgbMode(doc->imageMode) && !IsGrayMode(doc->imageMode)) return exportBadMode;

  const int32 maxEdge = std::clamp<int32>(params.maxEdge > 0 ? params.maxEdge : 56, 8, 512);
  const int32 maxCount = std::clamp<int32>(params.maxCount > 0 ? params.maxCount : 128, 1, 512);
  const int32 compEdge = std::clamp<int32>(params.compEdge, 0, 1024);

  const uint32_t iccSize = (doc->iCCprofileData && doc->iCCprofileSize > 0) ? static_cast<uint32_t>(doc->iCCprofileSize) : 0;
  std::string out;
  out.reserve(sizeof(LayerPackHeader) + iccSize + 256u * 1024);
  LayerPackHeader hdr{};
  hdr.magic[0] = 'H';
  hdr.magic[1] = 'J';
  hdr.magic[2] = 'L';
  hdr.magic[3] = 'T';
  hdr.version = 1;
  hdr.flags = 0;
  hdr.docWidth = static_cast<uint32_t>(std::max<int32>(0, doc->bounds.right - doc->bounds.left));
  hdr.docHeight = static_cast<uint32_t>(std::max<int32>(0, doc->bounds.bottom - doc->bounds.top));
  hdr.iccSize = iccSize;
  hdr.count = 0;
  out.append(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
  if (iccSize > 0) {
    out.append(reinterpret_cast<const char*>(doc->iCCprofileData), iccSize);
  }

  // Optional Entry #0: scaled merged composite (used for Artboard thumbnails without shipping full-res pixels).
  if (compEdge > 0 && doc->mergedCompositeChannels && IsNonEmptyRect(doc->bounds)) {
    int32 cw = 0, ch = 0;
    ComputeScaledSize(doc->bounds.right - doc->bounds.left, doc->bounds.bottom - doc->bounds.top, compEdge, cw, ch);
    uint8_t planes = 0;
    std::vector<uint8_t> buf;
    bool allTrans = false;
    if (ReadChunkyEntry(r->channelPortProcs, doc->imageMode, doc->mergedCompositeChannels, doc->mergedTransparency,
                        nullptr, doc->bounds, cw, ch, false, planes, buf, allTrans)) {
      if (out.size() + sizeof(LayerEntryHeader) + buf.size() <= kMaxThumbPackBytes) {
        AppendEntry(out, kCompositeSheetID, doc->bounds, cw, ch, planes, 1, buf);
        hdr.flags |= 1u;
        hdr.count += 1;
      }
    }
  }

  // Collect layers and walk top-to-bottom (layersDescriptor is ordered bottom-to-top in Photoshop).
  if (doc->maxVersion >= 2 && doc->layersDescriptor) {
    std::vector<const ReadLayerDesc*> layers;
    for (const ReadLayerDesc* l = doc->layersDescriptor; l; l = l->next) {
      layers.push_back(l);
      if (layers.size() >= 1024) break;
    }

    int32 written = 0;
    for (auto it = layers.rbegin(); it != layers.rend() && written < maxCount; ++it) {
      const ReadLayerDesc* layer = *it;
      if (!layer || layer->sheetID == kCompositeSheetID || !layer->compositeChannelsList) continue;
      if (layer->maxVersion >= 2 && layer->isAdjustor) continue;

      VRect srcRect = ResolveLayerBounds(layer, layer->compositeChannelsList);
      if (!IsNonEmptyRect(srcRect)) continue;

      int32 tw = 0, th = 0;
      ComputeScaledSize(srcRect.right - srcRect.left, srcRect.bottom - srcRect.top, maxEdge, tw, th);
      uint8_t planes = 0;
      std::vector<uint8_t> buf;
      bool allTrans = false;
      if (!ReadChunkyEntry(r->channelPortProcs, doc->imageMode, layer->compositeChannelsList, layer->transparency,
                           nullptr, srcRect, tw, th, false, planes, buf, allTrans)) {
        continue;
      }
      if (allTrans) continue;
      if (out.size() + sizeof(LayerEntryHeader) + buf.size() > kMaxThumbPackBytes) break;

      AppendEntry(out, layer->sheetID, srcRect, tw, th, planes, PackLayerFlags(layer), buf);
      hdr.count += 1;
      written += 1;
    }
  }

  std::memcpy(&out[0], &hdr, sizeof(hdr));
  gCapture = std::move(out);
  return noErr;
}

int16 ExportSingleLayer(ExportRecord* r, const CaptureParams& params) {
  const ReadImageDocumentDesc* doc = r->documentInfo;
  if (!IsRgbMode(doc->imageMode) && !IsGrayMode(doc->imageMode)) return exportBadMode;
  if (params.layerId < 0 || doc->maxVersion < 2 || !doc->layersDescriptor) return exportBadParameters;

  const ReadLayerDesc* target = nullptr;
  for (const ReadLayerDesc* l = doc->layersDescriptor; l; l = l->next) {
    if (l->sheetID == static_cast<uint32_t>(params.layerId)) {
      target = l;
      break;
    }
  }
  if (!target || !target->compositeChannelsList) return exportBadParameters;
  if (target->maxVersion >= 2 && target->isAdjustor) return exportBadParameters;

  // Defer vector-masked or smart-filter-masked layers to the host fallback so Photoshop renders them faithfully.
  if (target->maxVersion >= 2 && target->vectorMask && target->vectorMask->port &&
      (target->vectorMask->maxVersion < 4 || target->vectorMask->isEnabled)) {
    return exportBadParameters;
  }
  if (target->maxVersion >= 3 && target->smartFilterMask && target->smartFilterMask->port &&
      (target->smartFilterMask->maxVersion < 4 || target->smartFilterMask->isEnabled)) {
    return exportBadParameters;
  }

  VRect srcRect = ResolveLayerBounds(target, target->compositeChannelsList);
  if (!IsNonEmptyRect(srcRect)) return exportBadParameters;

  int32 dstW = 0, dstH = 0;
  ComputeScaledSize(srcRect.right - srcRect.left, srcRect.bottom - srcRect.top,
                    params.maxEdge > 0 ? params.maxEdge : 0, dstW, dstH);
  if (dstW > 65535 || dstH > 65535) return exportBadParameters;

  const uint32_t iccSize = (doc->iCCprofileData && doc->iCCprofileSize > 0) ? static_cast<uint32_t>(doc->iCCprofileSize) : 0;
  const size_t approx = sizeof(LayerPackHeader) + iccSize + sizeof(LayerEntryHeader) + static_cast<size_t>(dstW) * dstH * 4u;
  if (approx > kMaxPixels) return memFullErr;

  uint8_t planes = 0;
  std::vector<uint8_t> buf;
  bool allTrans = false;
  if (!ReadChunkyEntry(r->channelPortProcs, doc->imageMode, target->compositeChannelsList, target->transparency,
                       target->layerMask, srcRect, dstW, dstH, true, planes, buf, allTrans)) {
    return exportBadParameters;
  }

  std::string out;
  out.reserve(sizeof(LayerPackHeader) + iccSize + sizeof(LayerEntryHeader) + buf.size());
  LayerPackHeader hdr{};
  hdr.magic[0] = 'H';
  hdr.magic[1] = 'J';
  hdr.magic[2] = 'L';
  hdr.magic[3] = 'T';
  hdr.version = 1;
  hdr.flags = 0;
  hdr.docWidth = static_cast<uint32_t>(std::max<int32>(0, doc->bounds.right - doc->bounds.left));
  hdr.docHeight = static_cast<uint32_t>(std::max<int32>(0, doc->bounds.bottom - doc->bounds.top));
  hdr.iccSize = iccSize;
  hdr.count = 1;
  out.append(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
  if (iccSize > 0) {
    out.append(reinterpret_cast<const char*>(doc->iCCprofileData), iccSize);
  }
  AppendEntry(out, target->sheetID, srcRect, dstW, dstH, planes, PackLayerFlags(target), buf);
  gCapture = std::move(out);
  return noErr;
}

int16 ExportMerged(ExportRecord* r) {
  const ReadImageDocumentDesc* doc = r->documentInfo;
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

int16 Export(ExportRecord* r) {
  r->PluginUsing32BitCoordinates = 1;
  r->theRect = Rect{};
  r->theRect32 = VRect{};
  const ReadImageDocumentDesc* doc = r->documentInfo;
  if (!doc || !r->channelPortProcs || !r->HostSupports32BitCoordinates) return errPlugInHostInsufficient;

  const CaptureParams params = ParseParams(r);
  if (params.mode == kModeLayerThumbs) return ExportLayerThumbs(r, params);
  if (params.mode == kModeSingleLayer) return ExportSingleLayer(r, params);
  return ExportMerged(r);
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
    // 若准备阶段尚未填充脚本参数句柄，留到开始阶段读取，防止忽略模式参数。
    if (selector == exportSelectorPrepare && record && record->descriptorParameters &&
        !record->descriptorParameters->descriptor) {
      *result = noErr;
      return;
    }
    *result = Export(record);
    if (*result == noErr) *result = userCanceledErr;
    else if (selector == exportSelectorPrepare) *result = noErr;  // 留到开始阶段再试
  } catch (...) {
    *result = memFullErr;  // 只可能是内存不足
  }
}
