// Photoshop 侧入口。SDK 接口只能在主线程调用，后台线程收到的脚本一律经隐藏窗口转回主线程。
#include "bridge_version.h"
#include "pixels.h"
#include "server.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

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

constexpr UINT kRunJobs = WM_APP + 1;
const wchar_t kWindowClass[] = L"HenjiPsBridge";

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
HWND gWindow = nullptr;
henji::Server* gServer = nullptr;
std::mutex gJobsMutex;
std::deque<Job> gJobs;
bool gRunning = false;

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

std::wstring DataDir() {
  PWSTR base = nullptr;
  std::wstring dir;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
    dir = std::wstring(base) + L"\\HenjiAI";
  }
  CoTaskMemFree(base);
  return dir;
}

// 主窗口可用才执行脚本：启动途中它还没显示，弹出模态对话框时会被禁用。
bool ReadyForScripts() {
  struct Search {
    bool ready = false;
  } search;
  EnumThreadWindows(
      GetCurrentThreadId(),
      [](HWND hwnd, LPARAM param) -> BOOL {
        wchar_t name[32] = {};
        GetClassNameW(hwnd, name, 32);
        if (wcscmp(name, L"Photoshop") != 0) return TRUE;
        ((Search*)param)->ready = IsWindowVisible(hwnd) && IsWindowEnabled(hwnd);
        return FALSE;
      },
      (LPARAM)&search);
  return search.ready;
}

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
  const std::wstring script = ToWide(job.script);
  const ASUnicode* result = nullptr;
  const ASErr err = gScripting->ExecuteScript(gEngine, (const ASUnicode*)script.c_str(),
                                              kJSExecutionModeNoDebug, &result);
  std::string text = ToUtf8((const wchar_t*)result);
  if (err && text.empty()) text = "script error " + std::to_string(err);
  // 像素先于结果发出，客户端收到结果时就已齐全。
  const std::string pixels = henji::TakeCapture();
  if (!pixels.empty() && !err) gServer->Reply(job.client, FrameType::Pixels, job.id, pixels);
  gServer->Reply(job.client, err ? FrameType::Error : FrameType::Result, job.id, text);
}

void RunJobs() {
  // 脚本执行期间 Photoshop 可能继续派发窗口消息，不能重入；剩余任务由外层循环处理。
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

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == kRunJobs) {
    RunJobs();
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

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

HMODULE SelfModule() {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     (LPCWSTR)&SelfModule, &module);
  return module;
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
  if (gWindow) {
    DestroyWindow(gWindow);
    UnregisterClassW(kWindowClass, SelfModule());
    gWindow = nullptr;
  }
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
  WNDCLASSW wc{};
  wc.lpfnWndProc = WindowProc;
  wc.hInstance = SelfModule();
  wc.lpszClassName = kWindowClass;
  RegisterClassW(&wc);
  gWindow = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (!gWindow) return;

  const std::wstring root = DataDir();
  if (root.empty()) return;
  const std::wstring dir = root + L"\\ps-bridge";
  CreateDirectoryW(root.c_str(), nullptr);
  CreateDirectoryW(dir.c_str(), nullptr);

  const std::string pid = std::to_string(GetCurrentProcessId());
  const std::string hello =
      "{\"protocol\":" + std::to_string(HENJI_BRIDGE_PROTOCOL) +
      ",\"version\":\"" HENJI_BRIDGE_VERSION "\",\"pid\":" + pid + "}";
  gServer = new henji::Server;
  const HWND window = gWindow;
  const bool ok = gServer->Start(
      ToUtf8((dir + L"\\").c_str()) + pid + ".sock", hello,
      [window](uint64_t client, uint32_t id, std::string script) {
        {
          std::lock_guard<std::mutex> lock(gJobsMutex);
          gJobs.push_back({client, id, std::move(script)});
        }
        PostMessageW(window, kRunJobs, 0, 0);
      });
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
  HANDLE f = CreateFileW((DataDir() + L"\\companion-path.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  char buf[4096];
  DWORD n = 0;
  ReadFile(f, buf, sizeof(buf), &n, nullptr);
  CloseHandle(f);
  std::string raw(buf, n);
  while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n')) raw.pop_back();
  const std::wstring exe = ToWide(raw);
  if (!exe.empty()) ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

}  // namespace

extern "C" __declspec(dllexport) SPErr AutoPluginMain(const char* caller, const char* selector, void* message) {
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
