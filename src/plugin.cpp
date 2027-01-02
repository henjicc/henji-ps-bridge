// Photoshop 侧入口。SDK 接口只能在主线程调用：
// - Windows 经隐藏消息窗口投递回主线程；
// - macOS 经系统主队列（dispatch_get_main_queue）投递回主线程。
#include "bridge_version.h"
#include "pixels.h"
#include "server.h"
#ifndef _WIN32
#include "workspace_mac.h"
#endif

#ifdef _WIN32
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#define HENJI_EXPORT __declspec(dllexport)
#else
#include <dispatch/dispatch.h>
#include <spawn.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <fstream>
#include <vector>
extern char** environ;
#define HENJI_EXPORT __attribute__((visibility("default")))
#endif

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

#include "PIActions.h"
#include "PIActionsPlugin.h"
#include "PIGeneral.h"
#include "PITerminology.h"
#include "SPBasic.h"
#include "SPInterf.h"
#include "SPMData.h"
#include "JSScriptingSuite.h"

namespace {

using henji::FrameType;

struct Job {
  uint64_t client;
  uint32_t id;
  std::string script;
};

SPBasicSuite* gBasic = nullptr;
SPPluginRef gPlugin = nullptr;
PSActionControlProcs* gControl = nullptr;
PSActionDescriptorProcs* gDesc = nullptr;
JSScriptingSuite1* gScripting = nullptr;  // 各版本开头的函数布局一致
int32 gScriptingVersion = 0;
JSEngineRef gEngine = nullptr;
henji::Server* gServer = nullptr;
std::mutex gJobsMutex;
std::deque<Job> gJobs;
bool gRunning = false;

#ifdef _WIN32
constexpr UINT kRunJobs = WM_APP + 1;
constexpr UINT kRunControls = WM_APP + 2;
constexpr UINT kShowLaunchAlert = WM_APP + 3;
constexpr UINT_PTR kPsShieldSubclassId = 0x48454E4Au;
const wchar_t kWindowClass[] = L"HenjiPsBridge";
HWND gWindow = nullptr;
std::atomic<bool> gLaunchAlertShowing{false};

struct ControlMsg {
  uint64_t client = 0;
  std::string payload;  // empty => disconnect cleanup
};

std::mutex gControlsMutex;
std::deque<ControlMsg> gControls;
std::atomic<uint64_t> gArmShieldUntilMs{0};

// Main-thread-only state for the targeted Photoshop deactivation shield.
uint64_t gCompanionClient = 0;
DWORD gCompanionPid = 0;
DWORD gCompanionTid = 0;
HWND gCompanionHwnd = nullptr;
HWND gSubclassedPsHwnd = nullptr;
bool gShieldActive = false;
bool gReplayingDeactivate = false;

std::wstring ToWide(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

std::string ToUtf8(const wchar_t* w) {
  if (!w || !*w) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
  s.pop_back();
  return s;
}

std::wstring DataDirWin() {
  PWSTR base = nullptr;
  std::wstring dir;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
    dir = std::wstring(base) + L"\\HenjiAI";
  }
  CoTaskMemFree(base);
  return dir;
}

HWND FindPhotoshopMainWindow() {
  HWND found = nullptr;
  EnumThreadWindows(
      GetCurrentThreadId(),
      [](HWND hwnd, LPARAM param) -> BOOL {
        wchar_t name[32] = {};
        GetClassNameW(hwnd, name, 32);
        if (wcscmp(name, L"Photoshop") != 0) return TRUE;
        *(HWND*)param = hwnd;
        return FALSE;
      },
      (LPARAM)&found);
  return found;
}

// 主窗口可用才执行脚本：启动途中它还没显示，弹出模态对话框时会被禁用。
bool ReadyForScripts() {
  HWND hwnd = FindPhotoshopMainWindow();
  return hwnd && IsWindowVisible(hwnd) && IsWindowEnabled(hwnd);
}

bool ParseJsonUint64(const std::string& json, const char* key, uint64_t& out) {
  const std::string needle = std::string("\"") + key + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos) return false;
  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return false;
  ++pos;
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
  if (pos >= json.size() || json[pos] < '0' || json[pos] > '9') return false;
  uint64_t val = 0;
  while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
    val = val * 10 + (uint64_t)(json[pos] - '0');
    ++pos;
  }
  out = val;
  return true;
}

bool HasJsonCmd(const std::string& json, const char* cmd) {
  const std::string pat1 = std::string("\"cmd\":\"") + cmd + "\"";
  const std::string pat2 = std::string("\"cmd\": \"") + cmd + "\"";
  return json.find(pat1) != std::string::npos || json.find(pat2) != std::string::npos;
}

bool IsWindowOfCompanion(HWND h) {
  if (!h || gCompanionPid == 0) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  return pid == gCompanionPid;
}

bool IsCompanionBecomingActive(DWORD tidHint) {
  if (gCompanionPid == 0) return false;
  // When tidHint is provided (WM_ACTIVATEAPP), match strictly against the companion's
  // thread/process so switching to a third-party app is never mistakenly shielded.
  if (tidHint != 0) {
    if (tidHint == gCompanionTid) return true;
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg && GetWindowThreadProcessId(fg, &fgPid) == tidHint && fgPid == gCompanionPid) return true;
    if (gCompanionHwnd && IsWindow(gCompanionHwnd)) {
      DWORD compPid = 0;
      if (GetWindowThreadProcessId(gCompanionHwnd, &compPid) == tidHint && compPid == gCompanionPid) return true;
    }
    return false;
  }
  // For WM_NCACTIVATE / WM_ACTIVATE(WA_INACTIVE, lParam==0), foreground may either already
  // point to the companion or still be transitioning right after armShield.
  if (IsWindowOfCompanion(GetForegroundWindow())) return true;
  if (GetTickCount64() <= gArmShieldUntilMs.load(std::memory_order_acquire)) return true;
  if ((GetKeyState(VK_LBUTTON) & 0x8000) != 0) {
    POINT pt{};
    if (GetCursorPos(&pt)) {
      HWND under = WindowFromPoint(pt);
      if (under && IsWindowOfCompanion(GetAncestor(under, GA_ROOT))) return true;
    }
  }
  return false;
}

LRESULT CALLBACK PhotoshopSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
  if (msg == WM_NCDESTROY) {
    RemoveWindowSubclass(hwnd, PhotoshopSubclassProc, kPsShieldSubclassId);
    if (gSubclassedPsHwnd == hwnd) gSubclassedPsHwnd = nullptr;
    gShieldActive = false;
    return DefSubclassProc(hwnd, msg, wp, lp);
  }
  if (!gReplayingDeactivate && gCompanionPid != 0) {
    switch (msg) {
      case WM_NCACTIVATE:
        if (wp == FALSE && IsCompanionBecomingActive(0)) {
          gShieldActive = true;
          return DefSubclassProc(hwnd, msg, TRUE, lp);
        }
        break;
      case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) {
          // Only shield cross-process deactivation (lp == 0); never touch Photoshop's own dialogs.
          if (lp == 0 && IsCompanionBecomingActive(0)) {
            gShieldActive = true;
            return 0;
          }
        } else {
          gShieldActive = false;
          gArmShieldUntilMs.store(0, std::memory_order_release);
        }
        break;
      case WM_ACTIVATEAPP:
        if (wp == FALSE) {
          if (IsCompanionBecomingActive((DWORD)lp)) {
            gShieldActive = true;
            return 0;
          }
          gShieldActive = false;
          gArmShieldUntilMs.store(0, std::memory_order_release);
        } else {
          gShieldActive = false;
          gArmShieldUntilMs.store(0, std::memory_order_release);
        }
        break;
      default:
        break;
    }
  }
  return DefSubclassProc(hwnd, msg, wp, lp);
}

void EnsurePhotoshopSubclass() {
  if (gSubclassedPsHwnd && IsWindow(gSubclassedPsHwnd)) return;
  gSubclassedPsHwnd = nullptr;
  HWND ps = FindPhotoshopMainWindow();
  if (!ps) return;
  if (SetWindowSubclass(ps, PhotoshopSubclassProc, kPsShieldSubclassId, 0)) {
    gSubclassedPsHwnd = ps;
  }
}

void ReleasePhotoshopShield(DWORD fgTid) {
  gArmShieldUntilMs.store(0, std::memory_order_release);
  if (!gShieldActive || !gSubclassedPsHwnd || !IsWindow(gSubclassedPsHwnd)) {
    gShieldActive = false;
    return;
  }
  HWND fg = GetForegroundWindow();
  DWORD fgPid = 0;
  if (fg) GetWindowThreadProcessId(fg, &fgPid);
  if (fgPid == GetCurrentProcessId()) {
    gShieldActive = false;
    return;
  }
  gShieldActive = false;
  gReplayingDeactivate = true;
  SendMessageW(gSubclassedPsHwnd, WM_NCACTIVATE, FALSE, 0);
  SendMessageW(gSubclassedPsHwnd, WM_ACTIVATE, MAKEWPARAM(WA_INACTIVE, FALSE), 0);
  SendMessageW(gSubclassedPsHwnd, WM_ACTIVATEAPP, FALSE, (LPARAM)fgTid);
  gReplayingDeactivate = false;
}

void UninstallPhotoshopSubclass() {
  gCompanionClient = 0;
  gCompanionPid = 0;
  gCompanionTid = 0;
  gCompanionHwnd = nullptr;
  gArmShieldUntilMs.store(0, std::memory_order_release);
  if (gSubclassedPsHwnd && IsWindow(gSubclassedPsHwnd)) {
    if (gShieldActive) {
      DWORD fgTid = 0;
      if (HWND fg = GetForegroundWindow()) fgTid = GetWindowThreadProcessId(fg, nullptr);
      ReleasePhotoshopShield(fgTid);
    }
    RemoveWindowSubclass(gSubclassedPsHwnd, PhotoshopSubclassProc, kPsShieldSubclassId);
  }
  gSubclassedPsHwnd = nullptr;
  gShieldActive = false;
}

void RunControls() {
  for (;;) {
    ControlMsg item;
    {
      std::lock_guard<std::mutex> lock(gControlsMutex);
      if (gControls.empty()) break;
      item = std::move(gControls.front());
      gControls.pop_front();
    }
    if (item.payload.empty()) {
      // Companion disconnected: clear registration and restore normal PS deactivation if needed.
      if (item.client == gCompanionClient) {
        gCompanionClient = 0;
        gCompanionPid = 0;
        gCompanionTid = 0;
        gCompanionHwnd = nullptr;
        DWORD fgTid = 0;
        if (HWND fg = GetForegroundWindow()) fgTid = GetWindowThreadProcessId(fg, nullptr);
        ReleasePhotoshopShield(fgTid);
      }
      continue;
    }
    if (HasJsonCmd(item.payload, "registerCompanion")) {
      uint64_t pid = 0, tid = 0, hwndVal = 0;
      if (ParseJsonUint64(item.payload, "pid", pid) && pid > 0) {
        gCompanionClient = item.client;
        gCompanionPid = (DWORD)pid;
        ParseJsonUint64(item.payload, "tid", tid);
        gCompanionTid = (DWORD)tid;
        ParseJsonUint64(item.payload, "hwnd", hwndVal);
        gCompanionHwnd = (HWND)(uintptr_t)hwndVal;
        EnsurePhotoshopSubclass();
      }
    } else if (HasJsonCmd(item.payload, "releaseShield")) {
      if (item.client == gCompanionClient) {
        uint64_t fgTid = 0;
        ParseJsonUint64(item.payload, "fgTid", fgTid);
        ReleasePhotoshopShield((DWORD)fgTid);
      }
    } else if (HasJsonCmd(item.payload, "armShield")) {
      if (item.client == gCompanionClient) {
        EnsurePhotoshopSubclass();
      }
    }
  }
}

HMODULE SelfModule() {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     (LPCWSTR)&SelfModule, &module);
  return module;
}

bool IsChineseUILangWin() {
  return (GetUserDefaultUILanguage() & 0x3FF) == LANG_CHINESE;
}

void ShowLaunchFailedAlertWin() {
  try {
    const bool zh = IsChineseUILangWin();
    const wchar_t* title = zh ? L"痕迹 AI" : L"Henji AI";
    const wchar_t* msg = zh
        ? L"痕迹 AI 启动失败，请重新安装或检查杀毒软件是否隔离了 henji-companion.exe。"
        : L"Henji AI failed to start. Please reinstall or check whether your antivirus software quarantined henji-companion.exe.";
    HWND owner = FindPhotoshopMainWindow();
    MessageBoxW(owner, msg, title, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
  } catch (...) {
  }
  gLaunchAlertShowing.store(false, std::memory_order_release);
}

void ScheduleLaunchFailedAlertWin() {
  bool expected = false;
  if (!gLaunchAlertShowing.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  if (gWindow && IsWindow(gWindow) && PostMessageW(gWindow, kShowLaunchAlert, 0, 0)) {
    return;
  }
  ShowLaunchFailedAlertWin();
}
#else
std::vector<ASUnicode> Utf8ToUtf16(const std::string& s) {
  std::vector<ASUnicode> out;
  out.reserve(s.size() + 1);
  size_t i = 0;
  while (i < s.size()) {
    uint32_t cp = 0;
    unsigned char ch = (unsigned char)s[i];
    if (ch < 0x80) {
      cp = ch;
      i += 1;
    } else if ((ch & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = ((ch & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F);
      i += 2;
    } else if ((ch & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((ch & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) | ((unsigned char)s[i + 2] & 0x3F);
      i += 3;
    } else if ((ch & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = ((ch & 0x07) << 18) | (((unsigned char)s[i + 1] & 0x3F) << 12) | (((unsigned char)s[i + 2] & 0x3F) << 6) |
           ((unsigned char)s[i + 3] & 0x3F);
      i += 4;
    } else {
      cp = 0xFFFD;
      i += 1;
    }
    if (cp <= 0xFFFF) {
      out.push_back((ASUnicode)cp);
    } else {
      cp -= 0x10000;
      out.push_back((ASUnicode)(0xD800 + (cp >> 10)));
      out.push_back((ASUnicode)(0xDC00 + (cp & 0x3FF)));
    }
  }
  out.push_back(0);
  return out;
}

std::string Utf16ToUtf8(const ASUnicode* u) {
  if (!u) return {};
  std::string out;
  for (size_t i = 0; u[i] != 0; ++i) {
    uint32_t cp = u[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
      cp = 0x10000 + (((cp - 0xD800) << 10) | (u[i + 1] - 0xDC00));
      ++i;
    }
    if (cp < 0x80) {
      out.push_back((char)cp);
    } else if (cp < 0x800) {
      out.push_back((char)(0xC0 | (cp >> 6)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back((char)(0xE0 | (cp >> 12)));
      out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
      out.push_back((char)(0xF0 | (cp >> 18)));
      out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

std::string DataDirMac() {
  const char* home = std::getenv("HOME");
  if (!home || !*home) return {};
  return std::string(home) + "/Library/Caches/HenjiAI";
}

bool ReadyForScripts() {
  // macOS 主队列在主事件循环活跃时触发；执行中或嵌套模态由 ScriptIsRunning 拦截。
  return true;
}
#endif

bool AcquireScripting() {
  if (gScripting) return true;
  for (int32 v = kJSScriptingSuiteVersion4; v >= kJSScriptingSuiteVersion1; --v) {
    if (gBasic->AcquireSuite(kJSScriptingSuite, v, (const void**)&gScripting) == kSPNoError && gScripting) {
      gScriptingVersion = v;
      return true;
    }
    gScripting = nullptr;
  }
  return false;
}

void Run(const Job& job) {
  if (!AcquireScripting()) {
    return gServer->Reply(job.client, FrameType::Error, job.id, "scripting suite unavailable");
  }
  if (!ReadyForScripts() || gScripting->ScriptIsRunning()) {
    return gServer->Reply(job.client, FrameType::Busy, job.id, "");
  }
  if (!gEngine) {
    if (ASErr err = gScripting->CreateEngine(&gEngine)) {
      gEngine = nullptr;
      return gServer->Reply(job.client, FrameType::Error, job.id, "cannot create script engine: " + std::to_string(err));
    }
  }
  const ASUnicode* result = nullptr;
#ifdef _WIN32
  const std::wstring script = ToWide(job.script);
  const ASErr err = gScripting->ExecuteScript(gEngine, (const ASUnicode*)script.c_str(),
                                              kJSExecutionModeNoDebug, &result);
  std::string text = ToUtf8((const wchar_t*)result);
#else
  const std::vector<ASUnicode> script = Utf8ToUtf16(job.script);
  const ASErr err = gScripting->ExecuteScript(gEngine, script.data(), kJSExecutionModeNoDebug, &result);
  std::string text = Utf16ToUtf8(result);
#endif
  if (err && text.empty()) text = "script error " + std::to_string(err);
  // 像素先于结果发出，客户端收到结果时就已齐全。
  const std::string pixels = henji::TakeCapture();
  if (!pixels.empty() && !err) gServer->Reply(job.client, FrameType::Pixels, job.id, pixels);
  gServer->Reply(job.client, err ? FrameType::Error : FrameType::Result, job.id, text);
}

void RunJobs() {
  // 脚本执行期间 Photoshop 可能继续派发事件，不能重入；剩余任务由外层循环处理。
  if (gRunning || !gServer) return;
  gRunning = true;
  for (;;) {
    Job job;
    {
      std::lock_guard<std::mutex> lock(gJobsMutex);
      if (gJobs.empty()) break;
      job = std::move(gJobs.front());
      gJobs.pop_front();
    }
    try {
      Run(job);
    } catch (...) {
      gServer->Reply(job.client, FrameType::Error, job.id, "bridge exception");
    }
  }
  gRunning = false;
}

#ifdef _WIN32
LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == kRunJobs) {
    RunJobs();
    return 0;
  }
  if (msg == kRunControls) {
    RunControls();
    return 0;
  }
  if (msg == kShowLaunchAlert) {
    ShowLaunchFailedAlertWin();
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}
#endif

const char* UnitIdToName(DescriptorUnitID unit) {
  switch (unit) {
    case unitPixels:
      return "pixelsUnit";
    case unitDistance:
      return "distanceUnit";
    case unitPercent:
      return "percentUnit";
    case unitAngle:
      return "angleUnit";
    case unitDensity:
      return "densityUnit";
    default:
      return "pixelsUnit";
  }
}

std::string FormatFiniteDouble(double v) {
  if (!std::isfinite(v)) return "0";
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.6g", v);
  return std::string(buf);
}

std::string BuildCropEventJson(PIActionDescriptor desc) {
  if (!desc || !gDesc) return {};
  std::string fields;
  auto appendField = [&](const std::string& kv) {
    if (!fields.empty()) fields += ",";
    fields += kv;
  };

  DescriptorClassID toType = 0;
  PIActionDescriptor toDesc = nullptr;
  if (gDesc->GetObject(desc, keyTo, &toType, &toDesc) == kSPNoError && toDesc) {
    const struct {
      const char* name;
      DescriptorKeyID key;
    } sides[4] = {
        {"top", keyTop},
        {"left", keyLeft},
        {"bottom", keyBottom},
        {"right", keyRight},
    };
    std::string rectFields;
    int gotSides = 0;
    for (const auto& side : sides) {
      DescriptorUnitID unit = unitPixels;
      double val = 0;
      if (gDesc->GetUnitFloat(toDesc, side.key, &unit, &val) == kSPNoError && std::isfinite(val)) {
        if (!rectFields.empty()) rectFields += ",";
        rectFields += std::string("\"") + side.name + "\":{\"_unit\":\"" + UnitIdToName(unit) +
                      "\",\"_value\":" + FormatFiniteDouble(val) + "}";
        ++gotSides;
      }
    }
    gDesc->Free(toDesc);
    if (gotSides == 4) {
      appendField("\"to\":{" + rectFields + "}");
    }
  }

  DescriptorUnitID angleUnit = unitAngle;
  double angleVal = 0;
  if (gDesc->GetUnitFloat(desc, keyAngle, &angleUnit, &angleVal) == kSPNoError && std::isfinite(angleVal)) {
    appendField("\"angle\":{\"_unit\":\"" + std::string(UnitIdToName(angleUnit)) +
                "\",\"_value\":" + FormatFiniteDouble(angleVal) + "}");
  }

  Boolean delFlag = false;
  if (gDesc->GetBoolean(desc, eventDelete, &delFlag) == kSPNoError) {
    appendField(std::string("\"delete\":") + (delFlag ? "true" : "false"));
  }

  if (fields.empty()) return {};
  return "{\"event\":\"crop\",\"descriptor\":{" + fields + "}}";
}

SPAPI void OnEvent(DescriptorEventID event, PIActionDescriptor desc, PIDialogRecordOptions, void*) {
  try {
    if (gRunning || !gServer || !gServer->HasClient()) return;
    char name[256] = {};
    if (gControl->TypeIDToStringID(event, name, sizeof(name)) != 0 || !name[0]) {
      const uint32_t id = (uint32_t)event;
      for (int i = 0; i < 4; ++i) name[i] = (char)(id >> (24 - 8 * i));
      name[4] = 0;
    }
    if (std::strcmp(name, "crop") == 0 && desc && gDesc) {
      std::string rich = BuildCropEventJson(desc);
      if (!rich.empty()) {
        gServer->SendEvent(rich);
        return;
      }
    }
    gServer->SendEvent(name);
  } catch (...) {
    // 异常不能越过插件边界进入 Photoshop。
  }
}

void Shutdown() {
  if (gControl) {
    gControl->RemoveNotify(gPlugin, eventAll);
    gBasic->ReleaseSuite(kPSActionControlSuite, kPSActionControlSuiteVersion);
    gControl = nullptr;
  }
  if (gDesc) {
    gBasic->ReleaseSuite(kPSActionDescriptorSuite, kPSActionDescriptorSuiteVersion);
    gDesc = nullptr;
  }
  if (gServer) {
    gServer->Stop();
    delete gServer;
    gServer = nullptr;
  }
#ifdef _WIN32
  UninstallPhotoshopSubclass();
  if (gWindow) {
    DestroyWindow(gWindow);
    UnregisterClassW(kWindowClass, SelfModule());
    gWindow = nullptr;
  }
  gLaunchAlertShowing.store(false, std::memory_order_release);
#endif
  if (gScripting) {
    if (gEngine) gScripting->DeleteEngine(gEngine);
    gBasic->ReleaseSuite(kJSScriptingSuite, gScriptingVersion);
    gEngine = nullptr;
    gScripting = nullptr;
  }
}

// 启动失败只会让外部程序连不上，绝不向 Photoshop 返回错误，以免弹窗打扰用户。
void Startup() {
  if (gServer) return;
#ifdef _WIN32
  WNDCLASSW wc{};
  wc.lpfnWndProc = WindowProc;
  wc.hInstance = SelfModule();
  wc.lpszClassName = kWindowClass;
  RegisterClassW(&wc);
  gWindow = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (!gWindow) return;

  const std::wstring root = DataDirWin();
  if (root.empty()) return;
  const std::wstring dir = root + L"\\ps-bridge";
  CreateDirectoryW(root.c_str(), nullptr);
  CreateDirectoryW(dir.c_str(), nullptr);

  const std::string pid = std::to_string(GetCurrentProcessId());
  const std::string sockPath = ToUtf8((dir + L"\\").c_str()) + pid + ".sock";
  const HWND window = gWindow;
  auto scheduleMain = [window]() { PostMessageW(window, kRunJobs, 0, 0); };
#else
  const std::string root = DataDirMac();
  if (root.empty()) return;
  const std::string dir = root + "/ps-bridge";
  mkdir(root.c_str(), 0700);
  mkdir(dir.c_str(), 0700);

  const std::string pid = std::to_string((long)getpid());
  const std::string sockPath = dir + "/" + pid + ".sock";
  auto scheduleMain = []() {
    dispatch_async_f(dispatch_get_main_queue(), nullptr, [](void*) { RunJobs(); });
  };
#endif

  const std::string hello =
      "{\"protocol\":" + std::to_string(HENJI_BRIDGE_PROTOCOL) +
      ",\"version\":\"" HENJI_BRIDGE_VERSION "\",\"pid\":" + pid + "}";
  gServer = new henji::Server;
#ifdef _WIN32
  auto onControl = [window](uint64_t client, std::string payload) {
    if (HasJsonCmd(payload, "armShield")) {
      gArmShieldUntilMs.store(GetTickCount64() + 500, std::memory_order_release);
    } else if (HasJsonCmd(payload, "releaseShield")) {
      gArmShieldUntilMs.store(0, std::memory_order_release);
    }
    {
      std::lock_guard<std::mutex> lock(gControlsMutex);
      gControls.push_back({client, std::move(payload)});
    }
    PostMessageW(window, kRunControls, 0, 0);
  };
  auto onDisconnect = [window](uint64_t client) {
    gArmShieldUntilMs.store(0, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(gControlsMutex);
      gControls.push_back({client, {}});
    }
    PostMessageW(window, kRunControls, 0, 0);
  };
#else
  henji::Server::ControlHandler onControl = [](uint64_t, std::string payload) {
    if (payload.find("\"queryWorkspace\"") == std::string::npos) return;
    dispatch_async_f(dispatch_get_main_queue(), nullptr, [](void*) {
      try {
        if (!gServer || !gServer->HasClient()) return;
        std::string ev = henji::QueryMacWorkspaceEventJson();
        if (!ev.empty()) gServer->SendEvent(ev);
      } catch (...) {
      }
    });
  };
  henji::Server::DisconnectHandler onDisconnect = nullptr;
#endif
  const bool ok = gServer->Start(
      sockPath, hello,
      [scheduleMain](uint64_t client, uint32_t id, std::string script) {
        {
          std::lock_guard<std::mutex> lock(gJobsMutex);
          gJobs.push_back({client, id, std::move(script)});
        }
        scheduleMain();
      },
      std::move(onControl), std::move(onDisconnect));
  if (!ok) return Shutdown();

  if (gBasic->AcquireSuite(kPSActionDescriptorSuite, kPSActionDescriptorSuiteVersion, (const void**)&gDesc) !=
      kSPNoError) {
    gDesc = nullptr;
  }
  if (gBasic->AcquireSuite(kPSActionControlSuite, kPSActionControlSuiteVersion, (const void**)&gControl) == kSPNoError &&
      gControl) {
    gControl->AddNotify(gPlugin, eventAll, OnEvent, nullptr);
  }
}

// 菜单命令：外部程序在线就让它显示窗口，否则按它登记的位置启动。
void Open() {
  if (gServer && gServer->HasClient()) return gServer->SendEvent("henjiOpen");
#ifdef _WIN32
  const std::wstring dir = DataDirWin();
  if (dir.empty()) {
    ScheduleLaunchFailedAlertWin();
    return;
  }
  HANDLE f = CreateFileW((dir + L"\\companion-path.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    ScheduleLaunchFailedAlertWin();
    return;
  }
  char buf[4096];
  DWORD n = 0;
  const BOOL readOk = ReadFile(f, buf, sizeof(buf), &n, nullptr);
  CloseHandle(f);
  if (!readOk || n == 0) {
    ScheduleLaunchFailedAlertWin();
    return;
  }
  std::string raw(buf, n);
  while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n' || raw.back() == ' ' || raw.back() == '\t')) {
    raw.pop_back();
  }
  const std::wstring exe = ToWide(raw);
  if (exe.empty()) {
    ScheduleLaunchFailedAlertWin();
    return;
  }
  const DWORD attr = GetFileAttributesW(exe.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    ScheduleLaunchFailedAlertWin();
    return;
  }
  const HINSTANCE launched = ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  if (reinterpret_cast<INT_PTR>(launched) <= 32) {
    ScheduleLaunchFailedAlertWin();
  }
#else
  const std::string dir = DataDirMac();
  if (dir.empty()) {
    henji::ShowMacLaunchFailedAlert();
    return;
  }
  std::ifstream in(dir + "/companion-path.txt");
  std::string raw;
  if (!std::getline(in, raw)) {
    henji::ShowMacLaunchFailedAlert();
    return;
  }
  while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n' || raw.back() == ' ' || raw.back() == '\t')) {
    raw.pop_back();
  }
  if (raw.empty()) {
    henji::ShowMacLaunchFailedAlert();
    return;
  }
  struct stat st{};
  const bool isAppBundle = raw.size() > 4 && raw.compare(raw.size() - 4, 4, ".app") == 0;
  if (stat(raw.c_str(), &st) != 0 ||
      (isAppBundle ? !S_ISDIR(st.st_mode) : (!S_ISREG(st.st_mode) || access(raw.c_str(), X_OK) != 0))) {
    henji::ShowMacLaunchFailedAlert();
    return;
  }
  pid_t child = 0;
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
  int spawnErr = 0;
  if (isAppBundle) {
    char* argv[] = {(char*)"/usr/bin/open", (char*)raw.c_str(), nullptr};
    spawnErr = posix_spawn(&child, "/usr/bin/open", nullptr, &attr, argv, environ);
  } else {
    char* argv[] = {(char*)raw.c_str(), nullptr};
    spawnErr = posix_spawn(&child, raw.c_str(), nullptr, &attr, argv, environ);
  }
  posix_spawnattr_destroy(&attr);
  if (spawnErr != 0) {
    henji::ShowMacLaunchFailedAlert();
  }
#endif
}

}  // namespace

extern "C" HENJI_EXPORT SPErr AutoPluginMain(const char* caller, const char* selector, void* message) {
  try {
    auto* data = (SPMessageData*)message;
    gBasic = data->basic;
    gPlugin = data->self;
    if (gBasic->IsEqual(caller, kSPInterfaceCaller)) {
      if (gBasic->IsEqual(selector, kSPInterfaceStartupSelector)) Startup();
      if (gBasic->IsEqual(selector, kSPInterfaceShutdownSelector)) Shutdown();
    } else if (gBasic->IsEqual(caller, kPSPhotoshopCaller) && gBasic->IsEqual(selector, kPSDoIt)) {
      Open();
    }
  } catch (...) {
  }
  return kSPNoError;
}
