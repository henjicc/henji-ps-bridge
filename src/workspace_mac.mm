#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include "workspace_mac.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <vector>

namespace henji {
namespace {

struct QRect {
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;

  int width() const { return right - left; }
  int height() const { return bottom - top; }
  bool empty() const { return right <= left || bottom <= top; }
  bool intersects(const QRect& o) const {
    return left < o.right && right > o.left && top < o.bottom && bottom > o.top;
  }
};

QRect AppKitToQuartz(NSRect r, double primaryH) {
  QRect q;
  q.left = (int)std::llround(r.origin.x);
  q.top = (int)std::llround(primaryH - (r.origin.y + r.size.height));
  q.right = (int)std::llround(r.origin.x + r.size.width);
  q.bottom = (int)std::llround(primaryH - r.origin.y);
  return q;
}

double PrimaryDisplayHeight() {
  NSArray<NSScreen*>* screens = [NSScreen screens];
  if (screens && screens.count > 0) {
    double h = screens.firstObject.frame.size.height;
    if (h > 0) return h;
  }
  CGRect b = CGDisplayBounds(CGMainDisplayID());
  return b.size.height > 0 ? b.size.height : 1080.0;
}

struct ViewCandidate {
  NSView* view = nil;
  QRect rect;
  bool isOwl = false;
};

bool ViewContainsDescendant(NSView* ancestor, NSView* target) {
  if (!ancestor || !target) return false;
  for (NSView* cur = target; cur != nil; cur = cur.superview) {
    if (cur == ancestor) return true;
  }
  return false;
}

void CollectViewTree(NSWindow* win, NSView* root, double primaryH, int depth,
                     std::vector<ViewCandidate>& owlViews,
                     NSView*& bestVScroller, QRect& bestVScrollerRect,
                     bool& foundZoom, int& zoomLeft,
                     const QRect& host) {
  if (!root || depth > 5) return;
  for (NSView* sub in root.subviews) {
    if (sub.hidden || sub.alphaValue < 0.01) continue;
    NSRect winRect = [sub convertRect:sub.bounds toView:nil];
    if (winRect.size.width < 12 || winRect.size.height < 12) continue;
    NSRect scrRect = [win convertRectToScreen:winRect];
    QRect qr = AppKitToQuartz(scrRect, primaryH);
    if (qr.empty() || !qr.intersects(host)) continue;

    if ([sub isKindOfClass:[NSScroller class]]) {
      if (qr.width() <= 32 && qr.height() > host.height() * 40 / 100) {
        if (!bestVScroller || qr.height() > bestVScrollerRect.height()) {
          bestVScroller = sub;
          bestVScrollerRect = qr;
        }
      }
    } else if ([sub isKindOfClass:[NSTextField class]]) {
      if (qr.bottom >= host.bottom - 28 && qr.width() >= 30 && qr.width() <= 120 &&
          qr.left >= host.left + 20 && qr.left < host.left + host.width() / 2) {
        if (!foundZoom || qr.left < zoomLeft) {
          zoomLeft = qr.left;
          foundZoom = true;
        }
      }
    } else {
      NSString* clsName = NSStringFromClass([sub class]);
      bool isOwl = clsName && ([clsName hasPrefix:@"AdobeOwl"] || [clsName rangeOfString:@"OWL"].location != NSNotFound);
      if (isOwl || depth <= 2) {
        owlViews.push_back({sub, qr, isOwl});
      }
    }
    CollectViewTree(win, sub, primaryH, depth + 1, owlViews, bestVScroller, bestVScrollerRect, foundZoom, zoomLeft, host);
  }
}

}  // namespace

std::string QueryMacWorkspaceEventJson() {
  @autoreleasepool {
    @try {
      if (!NSApp) return {};
      NSArray<NSWindow*>* windows = [NSApp windows];
      if (!windows || windows.count == 0) return {};

      NSWindow* mainWin = nil;
      double bestArea = 0;
      for (NSWindow* w in windows) {
        if (!w.visible || w.miniaturized) continue;
        if (w.level != NSNormalWindowLevel) continue;
        NSRect fr = w.frame;
        if (fr.size.width < 200 || fr.size.height < 200) continue;
        double area = fr.size.width * fr.size.height;
        if (area > bestArea) {
          bestArea = area;
          mainWin = w;
        }
      }
      if (!mainWin) return {};

      const double primaryH = PrimaryDisplayHeight();
      const QRect host = AppKitToQuartz(mainWin.frame, primaryH);
      if (host.empty()) return {};

      QRect client = host;
      if (mainWin.contentView) {
        NSRect cWin = [mainWin.contentView convertRect:mainWin.contentView.bounds toView:nil];
        QRect cq = AppKitToQuartz([mainWin convertRectToScreen:cWin], primaryH);
        if (!cq.empty() && cq.width() >= 200 && cq.height() >= 200) {
          client = cq;
        }
      }

      QRect ws = client;
      const int cw = client.width();
      const int ch = client.height();

      // 1. Inspect view tree inside main Application Frame window.
      std::vector<ViewCandidate> owlViews;
      NSView* bestVScroller = nil;
      QRect bestVScrollerRect;
      bool foundZoom = false;
      int zoomLeft = 0;
      if (mainWin.contentView) {
        CollectViewTree(mainWin, mainWin.contentView, primaryH, 0, owlViews,
                        bestVScroller, bestVScrollerRect, foundZoom, zoomLeft, host);
      }

      // Also include any other visible Photoshop floating windows (Application Frame OFF).
      std::vector<QRect> dockRects;
      for (NSWindow* w in windows) {
        if (w == mainWin || !w.visible || w.miniaturized) continue;
        QRect qr = AppKitToQuartz(w.frame, primaryH);
        if (qr.empty() || !qr.intersects(host)) continue;
        if (qr.width() < 16 || qr.height() < 16) continue;
        dockRects.push_back(qr);
      }
      for (const auto& vc : owlViews) {
        if (vc.rect.left == client.left && vc.rect.top == client.top &&
            vc.rect.right == client.right && vc.rect.bottom == client.bottom) {
          continue;
        }
        // Never treat the canvas container (which owns the document scrollbar) as a dock.
        if (bestVScroller && ViewContainsDescendant(vc.view, bestVScroller)) {
          continue;
        }
        dockRects.push_back(vc.rect);
      }

      // Top & bottom horizontal bars (Options Bar / Timeline).
      for (const auto& r : dockRects) {
        const int rw = r.width();
        const int rh = r.height();
        if (rw > cw * 60 / 100 && r.top <= client.top + 48 && rh >= 20 && rh < ch / 3) {
          if (r.bottom > ws.top) ws.top = r.bottom;
        } else if (rw > cw * 60 / 100 && r.bottom >= client.bottom - 48 && rh >= 24 && rh < ch / 2) {
          if (r.top < ws.bottom) ws.bottom = r.top;
        }
      }

      // Iteratively peel edge-touching left/right vertical dock columns inward (handles
      // both single-column Toolbar/Layers and multi-column Layers+Properties+Icon strips).
      for (int pass = 0; pass < 4; ++pass) {
        bool changed = false;
        for (const auto& r : dockRects) {
          const int rw = r.width();
          const int rh = r.height();
          if (rh <= ch * 40 / 100 || rw < 24 || rw >= cw / 2) continue;
          if (r.left >= ws.left - 8 && r.left <= ws.left + 8 && r.right > ws.left && r.right < ws.right - 200) {
            ws.left = r.right;
            changed = true;
          }
          if (r.right >= ws.right - 8 && r.right <= ws.right + 8 && r.left < ws.right && r.left > ws.left + 200) {
            ws.right = r.left;
            changed = true;
          }
        }
        if (!changed) break;
      }

      // Cross-check with exact document canvas vertical scrollbar & bottom-left zoom box
      // whenever a document is open (guarantees pixel-flush alignment beside Layers & Toolbar).
      if (bestVScroller) {
        if (bestVScrollerRect.right > host.left + 200 && bestVScrollerRect.right <= host.right) {
          ws.right = bestVScrollerRect.right;
        }
        if (ws.top <= client.top + 8) {
          const int topCand = bestVScrollerRect.top - 28;
          if (topCand >= client.top && topCand <= host.top + 120) {
            ws.top = topCand;
          }
        }
      }
      if (foundZoom && zoomLeft > host.left + 16 && zoomLeft < ws.right - 200) {
        ws.left = zoomLeft;
      }

      // Default top chrome below Options bar if Options bar view was not exposed separately.
      if (ws.top <= host.top + 36 && host.height() > 264) {
        ws.top = std::max(ws.top, host.top + 64);
      }

      // Clamp safely inside host.
      ws.left = std::max(ws.left, host.left);
      ws.top = std::max(ws.top, host.top);
      ws.right = std::min(ws.right, host.right);
      ws.bottom = std::min(ws.bottom, host.bottom);
      if (ws.width() < 200 || ws.height() < 200) {
        ws = host;
        if (ws.height() > 264) ws.top += 64;
      }

      char buf[256];
      std::snprintf(buf, sizeof(buf),
                    "{\"event\":\"henjiWorkspace\",\"descriptor\":{\"host\":[%d,%d,%d,%d],\"workspace\":[%d,%d,%d,%d]}}",
                    host.left, host.top, host.right, host.bottom,
                    ws.left, ws.top, ws.right, ws.bottom);
      return std::string(buf);
    } @catch (...) {
      return {};
    }
  }
}

void ShowMacLaunchFailedAlert() {
  static std::atomic<bool> showing{false};
  bool expected = false;
  if (!showing.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      @try {
        NSString* firstLang = [NSLocale preferredLanguages].firstObject;
        BOOL zh = firstLang && [[firstLang lowercaseString] hasPrefix:@"zh"];
        NSAlert* alert = [[[NSAlert alloc] init] autorelease];
        alert.alertStyle = NSAlertStyleWarning;
        alert.messageText = zh ? @"痕迹 AI" : @"Henji AI";
        alert.informativeText = zh
            ? @"痕迹 AI 启动失败，请重新安装或检查安全软件是否拦截了 henji-companion。"
            : @"Henji AI failed to start. Please reinstall or check whether security software blocked henji-companion.";
        [alert addButtonWithTitle:zh ? @"好" : @"OK"];
        [alert runModal];
      } @catch (...) {
      }
      showing.store(false, std::memory_order_release);
    }
  });
}

}  // namespace henji
