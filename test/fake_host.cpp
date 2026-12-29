// 替身宿主：加载 .8li / .plugin，按 Photoshop 的顺序发送启动/关闭消息，脚本执行结果为原样返回。
// 用法：fake_host <HenjiBridge.8li|HenjiBridge> <运行毫秒数> [主窗口延迟显示毫秒数]
// Windows 主窗口和真 Photoshop 同类名，可用来测试悬浮窗跟随；默认放在屏幕外。
#ifdef _WIN32
#include <windows.h>
#else
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <chrono>
#include <vector>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "PIActions.h"
#include "PIActionsPlugin.h"
#include "PIGeneral.h"
#include "SPBasic.h"
#include "SPInterf.h"
#include "SPMData.h"
#include "JSScriptingSuite.h"

#ifdef _WIN32
static DWORD gMain;
static std::wstring gResult;
#else
static std::vector<ASUnicode> gResult;
#endif
static bool gShown;
static PIEventNotifier gNotifier;
static JSScriptingSuite1 gJs;
static PSActionControlProcs gActions;

static void RequireMain() {
#ifdef _WIN32
  if (GetCurrentThreadId() != gMain) {
    puts("FAIL: SDK called off the main thread");
    ExitProcess(3);
  }
#else
  if (pthread_main_np() == 0) {
    puts("FAIL: SDK called off the main thread");
    _exit(3);
  }
#endif
}

static ASAPI ASBoolean IsRunning() { RequireMain(); return !gShown; }
static ASAPI ASErr CreateEng(JSEngineRef* e) { RequireMain(); *e = (JSEngineRef)1; return 0; }
static ASAPI ASErr DeleteEng(JSEngineRef) { RequireMain(); return 0; }

#ifndef _WIN32
static bool StartsWithAscii(const ASUnicode* s, const char* prefix) {
  if (!s) return false;
  for (size_t i = 0; prefix[i] != 0; ++i) {
    if (s[i] != (ASUnicode)(unsigned char)prefix[i]) return false;
  }
  return true;
}

static std::vector<ASUnicode> AsciiToUtf16(const char* s) {
  std::vector<ASUnicode> out;
  for (size_t i = 0; s[i] != 0; ++i) out.push_back((ASUnicode)(unsigned char)s[i]);
  out.push_back(0);
  return out;
}
#endif

static ASAPI ASErr Exec(JSEngineRef, const ASUnicode* s, JavaScriptExecutionMode, const ASUnicode** out) {
  RequireMain();
  if (!gShown) {
    puts("FAIL: script ran before the main window showed");
    std::exit(4);
  }
#ifdef _WIN32
  gResult = (const wchar_t*)s;
  if (gResult.rfind(L"henji.call(\"state\"", 0) == 0) {
    gResult = L"{\"ok\":{\"version\":\"22.0.0\",\"document\":{\"id\":1,\"name\":\"示例.psd\",\"width\":1920,"
              L"\"height\":1080,\"depth\":16,\"mode\":\"RGB\",\"selection\":[100,100,612,612]}}}";
  }
  *out = (const ASUnicode*)gResult.c_str();
  if (gNotifier) gNotifier('Fake', nullptr, (PIDialogRecordOptions)0, nullptr);  // 执行期间的事件应被忽略
  return gResult.rfind(L"throw", 0) == 0 ? kJSScriptExecutionError : 0;
#else
  if (StartsWithAscii(s, "henji.call(\"state\"")) {
    gResult = AsciiToUtf16(
        "{\"ok\":{\"version\":\"22.0.0\",\"document\":{\"id\":1,\"name\":\"demo.psd\",\"width\":1920,"
        "\"height\":1080,\"depth\":16,\"mode\":\"RGB\",\"selection\":[100,100,612,612]}}}");
  } else {
    gResult.clear();
    if (s) {
      for (size_t i = 0; s[i] != 0; ++i) gResult.push_back(s[i]);
    }
    gResult.push_back(0);
  }
  *out = gResult.data();
  if (gNotifier) gNotifier('Fake', nullptr, (PIDialogRecordOptions)0, nullptr);
  return StartsWithAscii(s, "throw") ? kJSScriptExecutionError : 0;
#endif
}
static SPAPI OSErr ToStr(DescriptorTypeID id, char* s, uint32 n) {
  strncpy(s, id == 'slct' ? "select" : "", n);
  return 0;
}
static SPAPI OSErr AddN(SPPluginRef, DescriptorEventID, PIEventNotifier n, void*) { gNotifier = n; return 0; }
static SPAPI OSErr RemN(SPPluginRef, DescriptorEventID) { gNotifier = nullptr; return 0; }

static SPAPI SPErr Acquire(const char* name, int32 version, const void** suite) {
  RequireMain();
  if (!strcmp(name, kJSScriptingSuite) && version == 3) { *suite = &gJs; return 0; }
  if (!strcmp(name, kPSActionControlSuite)) { *suite = &gActions; return 0; }
  return 'S!Fd';
}
static SPAPI SPErr Release(const char*, int32) { return 0; }
static SPAPI SPBoolean Equal(const char* a, const char* b) { return !strcmp(a, b); }

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  if (argc < 3) return 2;
  gMain = GetCurrentThreadId();
  gJs.ScriptIsRunning = IsRunning;
  gJs.CreateEngine = CreateEng;
  gJs.DeleteEngine = DeleteEng;
  gJs.ExecuteScript = Exec;
  gActions.TypeIDToStringID = ToStr;
  gActions.AddNotify = AddN;
  gActions.RemoveNotify = RemN;
  SPBasicSuite basic{};
  basic.AcquireSuite = Acquire;
  basic.ReleaseSuite = Release;
  basic.IsEqual = Equal;

  HMODULE dll = LoadLibraryW(argv[1]);
  auto entry = dll ? (SPErr(*)(const char*, const char*, void*))GetProcAddress(dll, "AutoPluginMain") : nullptr;
  if (!entry) { printf("FAIL: load %lu\n", GetLastError()); return 1; }
  HWND window;
  {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Photoshop";
    wc.hbrBackground = (HBRUSH)(COLOR_APPWORKSPACE + 1);
    RegisterClassW(&wc);
    window = CreateWindowW(L"Photoshop", L"fake", WS_OVERLAPPEDWINDOW, argc > 3 ? 200 : -5000, 150, 1000, 700, nullptr, nullptr, wc.hInstance, nullptr);
  }
  SPMessageData msg{};
  msg.basic = &basic;
  entry(kSPInterfaceCaller, kSPInterfaceStartupSelector, &msg);
  printf("pid %lu\n", GetCurrentProcessId());
  fflush(stdout);

  const ULONGLONG start = GetTickCount64(), end = start + _wtoi(argv[2]);
  const ULONGLONG showAt = start + (argc > 3 ? _wtoi(argv[3]) : 300);
  SetTimer(nullptr, 0, 100, nullptr);
  MSG m;
  while (GetTickCount64() < end && GetMessageW(&m, nullptr, 0, 0)) {
    if (!gShown && GetTickCount64() >= showAt) {
      gShown = true;
      ShowWindow(window, SW_SHOWNOACTIVATE);
      ShowWindow(window, SW_SHOWNOACTIVATE);
    }
    if (m.message == WM_TIMER && !m.hwnd && gNotifier) gNotifier('slct', nullptr, (PIDialogRecordOptions)0, nullptr);
    DispatchMessageW(&m);
  }
  entry(kSPInterfaceCaller, kSPInterfaceShutdownSelector, &msg);
  puts("clean shutdown");
  return 0;
}
#else
int main(int argc, char** argv) {
  if (argc < 3) return 2;
  gJs.ScriptIsRunning = IsRunning;
  gJs.CreateEngine = CreateEng;
  gJs.DeleteEngine = DeleteEng;
  gJs.ExecuteScript = Exec;
  gActions.TypeIDToStringID = ToStr;
  gActions.AddNotify = AddN;
  gActions.RemoveNotify = RemN;
  SPBasicSuite basic{};
  basic.AcquireSuite = Acquire;
  basic.ReleaseSuite = Release;
  basic.IsEqual = Equal;

  void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  auto entry = lib ? (SPErr(*)(const char*, const char*, void*))dlsym(lib, "AutoPluginMain") : nullptr;
  auto exportEntry = lib ? dlsym(lib, "ExportMain") : nullptr;
  if (!entry || !exportEntry) {
    printf("FAIL: dlopen/dlsym %s\n", dlerror());
    return 1;
  }

  SPMessageData msg{};
  msg.basic = &basic;
  entry(kSPInterfaceCaller, kSPInterfaceStartupSelector, &msg);
  printf("pid %ld\n", (long)getpid());
  fflush(stdout);

  const int runMs = std::atoi(argv[2]);
  const int showDelayMs = argc > 3 ? std::atoi(argv[3]) : 150;
  const auto start = std::chrono::steady_clock::now();
  const auto endAt = start + std::chrono::milliseconds(runMs);
  const auto showAt = start + std::chrono::milliseconds(showDelayMs);

  CFRunLoopTimerRef timer = CFRunLoopTimerCreateWithHandler(
      kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.1, 0.1, 0, 0, ^(CFRunLoopTimerRef) {
        const auto now = std::chrono::steady_clock::now();
        if (!gShown && now >= showAt) gShown = true;
        if (gShown && gNotifier) gNotifier('slct', nullptr, (PIDialogRecordOptions)0, nullptr);
      });
  CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);

  while (std::chrono::steady_clock::now() < endAt) {
    const auto now = std::chrono::steady_clock::now();
    if (!gShown && now >= showAt) gShown = true;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
  }

  CFRunLoopTimerInvalidate(timer);
  CFRelease(timer);
  entry(kSPInterfaceCaller, kSPInterfaceShutdownSelector, &msg);
  dlclose(lib);
  puts("clean shutdown");
  return 0;
}
#endif
