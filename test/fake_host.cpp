// 替身宿主：加载 .8li，按 Photoshop 的顺序发送启动/关闭消息，脚本执行结果为原样返回。
// 用法：fake_host <HenjiBridge.8li> <运行毫秒数> [主窗口延迟显示毫秒数]
// 主窗口和真 Photoshop 同类名，可用来测试悬浮窗跟随；默认放在屏幕外。
#include <windows.h>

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

static DWORD gMain;
static bool gShown;
static PIEventNotifier gNotifier;
static std::wstring gResult;
static JSScriptingSuite1 gJs;
static PSActionControlProcs gActions;

static void RequireMain() {
  if (GetCurrentThreadId() != gMain) {
    puts("FAIL: SDK called off the main thread");
    ExitProcess(3);
  }
}

static ASAPI ASBoolean IsRunning() { RequireMain(); return false; }
static ASAPI ASErr CreateEng(JSEngineRef* e) { RequireMain(); *e = (JSEngineRef)1; return 0; }
static ASAPI ASErr DeleteEng(JSEngineRef) { RequireMain(); return 0; }
static ASAPI ASErr Exec(JSEngineRef, const ASUnicode* s, JavaScriptExecutionMode, const ASUnicode** out) {
  RequireMain();
  if (!gShown) {
    puts("FAIL: script ran before the main window showed");
    ExitProcess(4);
  }
  gResult = (const wchar_t*)s;
  if (gResult.rfind(L"henji.call(\"state\"", 0) == 0) {
    gResult = L"{\"ok\":{\"version\":\"22.0.0\",\"document\":{\"id\":1,\"name\":\"示例.psd\",\"width\":1920,"
              L"\"height\":1080,\"depth\":16,\"mode\":\"RGB\",\"selection\":[100,100,612,612]}}}";
  }
  *out = (const ASUnicode*)gResult.c_str();
  if (gNotifier) gNotifier('Fake', nullptr, (PIDialogRecordOptions)0, nullptr);  // 执行期间的事件应被忽略
  return gResult.rfind(L"throw", 0) == 0 ? kJSScriptExecutionError : 0;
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
