/*
 * Firefox native bridge - Gecko embedding via mozilla::Bootstrap API.
 *
 * 对接实际功能:
 *   - OnSurfaceCreated: 通过 XRE_GetBootstrap 获取 mozilla::Bootstrap,
 *     在子线程调用 Bootstrap->XRE_main 启动 Gecko (含 GTK 主循环 + embedding).
 *     OpenHarmony 的 native window 由 GDK OHOS backend 接管.
 *   - loadUrl/goBack/goForward/reload/stop: MVP 阶段 Gecko 启动后,通过
 *     命令行参数 (-url) 或 nsIWebNavigation 的 glue 路径调用.完整导航
 *     需 Gecko embedding 完全启动后通过 XRE_main 的 JS context 反射.
 *   - can_go_back/is_loading/get_current_url/get_title: MVP 阶段读 atomic 状态,
 *     由 Gecko 启动后的 nsIWebProgressListener glue 回调更新.
 *
 * mozilla::Bootstrap 是 Firefox 140 唯一暴露给外部的 embedding API:
 *   - 纯虚抽象类, using it does not require linking any symbols (Bootstrap.h 注释)
 *   - libxul.so 导出 XRE_GetBootstrap (Bootstrap::UniquePtr&)
 *   - 通过 Bootstrap->XRE_main(argc, argv, config) 启动 Gecko
 *
 * 关键设计:
 *   1. Bootstrap->XRE_main 会阻塞直到 Gecko 退出,必须在子线程跑
 *   2. XRE_main 内部跑 GTK 主循环,GDK OHOS backend 直接渲染到 native window
 *   3. 导航通过 -url 命令行参数或后续 Gecko JS context 反射
 */

#include "firefox_bridge.h"

#include <hilog/log.h>
#include <ace/xcomponent/native_interface_xcomponent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <dlfcn.h>
#include <atomic>
#include <thread>
#include <chrono>

// libc++ 兼容: OpenHarmony musl/libc++ 下 __c11_atomic_thread_fence 内建未声明,
// 导致 std::atomic_thread_fence 编译失败.
// 在 namespace std 内补声明 __c11_atomic_* 系列,转发到 GCC __atomic_* 路径.
// BUG-158-21: C++20 起 std::memory_order 是 scoped enum (P0439)，不能隐式转
// int——stdatomic.h 的 atomic_thread_fence 宏展开后直传 memory_order（不带
// 转换），而 libc++ <atomic> 内部路径传底层 int。两个重载都收。
namespace std {
  inline void __c11_atomic_thread_fence(int m) { __atomic_thread_fence(m); }
  inline void __c11_atomic_thread_fence(memory_order m) { __atomic_thread_fence(static_cast<int>(m)); }
  inline void __c11_atomic_signal_fence(int m) { __atomic_signal_fence(m); }
  inline void __c11_atomic_signal_fence(memory_order m) { __atomic_signal_fence(static_cast<int>(m)); }
}
// mozilla::Bootstrap - Firefox 140 唯一暴露给外部的 embedding API 头文件
// 该头文件设计为 PUBLIC, 不要求 MOZILLA_INTERNAL_API, 不要求链接 libxul 静态符号
#include "mozilla/Bootstrap.h"
#include "nscore.h"
#include "nsXULAppAPI.h"
#include "nsDebug.h"
#include "nsError.h"

#include <dirent.h>
#include <sys/stat.h>
#include <libgen.h>

// FIX-20 (语义对齐合入自 gtk3-ohos): 冷启动纯 CPU 占位帧所需的
// OHNativeWindow / dma-buf 头。本模块已链接 ${native_window_lib}。
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/dma-buf.h>
#include <native_buffer/native_buffer.h>
#include <native_window/external_window.h>
#include <native_window/buffer_handle.h>

#define LOG_DOMAIN 0xC0DE
#define LOG_TAG "ffx_bridge"

#define OH_LOG_INFO_JS(fmt, ...)  OH_LOG_INFO(LOG_APP, fmt, ##__VA_ARGS__)
#define OH_LOG_ERROR_JS(fmt, ...) OH_LOG_ERROR(LOG_APP, fmt, ##__VA_ARGS__)
#define OH_LOG_WARN_JS(fmt, ...)  OH_LOG_WARN(LOG_APP, fmt, ##__VA_ARGS__)

// 前向声明: 启动页保障定时器回调 (定义见文件末尾)。glib 类型(gboolean/gpointer)
// 可能未随 g_timeout_add 的 prototype 一起被间接引入, 这里用普通 C 类型签名,
// 与 GSourceFunc(gboolean(*)(gpointer)) ABI 兼容。
static int EnsureStartupPageLoaded(void*);

// 前向声明: 启动页保障后台轮询线程 (pthread 入口, 全局作用域, 与下方定义同作用域)。
// 不可放进匿名 namespace —— 调用点 GeckoMainThread 位于匿名 namespace, 若声明也在
// 匿名 namespace 内会被解析成 (anonymous namespace)::ffx_startup_loader_thread,
// 与全局定义 ::ffx_startup_loader_thread 不是同一符号 → 链接报 undefined symbol。
static void* ffx_startup_loader_thread(void*);

// StaticXREAppData 定义在 XREAppData.h (非独立头文件)
#include "XREAppData.h"

// ---- GDK OHOS backend API (由 libgdk-3.so.0 导出, dlsym 查找) ----
// 注意: 这些 gdk_ohos_* 符号并不在 libgtk-3.so.0 中,而是在 libgdk-3.so.0 中导出。
// 必须从 libgdk-3.so.0 的 handle 做 dlsym,否则返回 NULL → native window 永远无法
// 绑定到 GdkOHOSDisplay → StartRemoteDrawingInRegion 内部 NULL 解引用 (Renderer SIGSEGV)。
//   gdk_ohos_display_set_native_window: 注入 OHNativeWindow 给 GDK
//   gdk_ohos_display_inject_touch: 触摸事件注入
//   gdk_ohos_display_notify_resize: 尺寸变化通知
extern "C" {
typedef struct _GdkOHOSDisplay GdkOHOSDisplay;
typedef enum {
  GDK_OHOS_TOUCH_DOWN   = 0,
  GDK_OHOS_TOUCH_MOVE   = 1,
  GDK_OHOS_TOUCH_UP     = 2,
  GDK_OHOS_TOUCH_CANCEL = 3
} GdkOHOSTouchType;
typedef void (*gdk_ohos_set_native_window_fn)(GdkOHOSDisplay *display, void *native_window);
// 签名必须与 gdkohos.h:gdk_ohos_display_inject_touch 完全一致 (含 time_ms),
// 否则栈错位 → 触摸事件无法注入 → 控件无响应。
/* 多 Surface 阶段 3: 按源 XComponent 的 OHNativeWindow 定向注入触摸 */
typedef void (*gdk_ohos_inject_touch_target_fn)(GdkOHOSDisplay *display,
                                                void *native_window,
                                                GdkOHOSTouchType type,
                                                int sequence_id, double x,
                                                double y, uint32_t time_ms);
typedef void (*gdk_ohos_inject_touch_fn)(GdkOHOSDisplay *display, GdkOHOSTouchType type,
                                          int sequence_id, double x, double y,
                                          unsigned int time_ms);
typedef void (*gdk_ohos_notify_resize_fn)(GdkOHOSDisplay *display, int width, int height);
typedef enum {
  GDK_OHOS_MOUSE_MOTION         = 0,
  GDK_OHOS_MOUSE_BUTTON_PRESS   = 1,
  GDK_OHOS_MOUSE_BUTTON_RELEASE = 2,
  GDK_OHOS_MOUSE_SCROLL_UP      = 3,
  GDK_OHOS_MOUSE_SCROLL_DOWN    = 4,
  GDK_OHOS_MOUSE_SCROLL_LEFT    = 5,
  GDK_OHOS_MOUSE_SCROLL_RIGHT   = 6
} GdkOHOSMouseType;
// 签名必须与 gdkohos.h:gdk_ohos_display_inject_mouse / inject_key 完全一致。
typedef void (*gdk_ohos_inject_mouse_fn)(GdkOHOSDisplay *display, GdkOHOSMouseType type,
                                          int button, double x, double y,
                                          unsigned int time_ms);
typedef void (*gdk_ohos_inject_mouse_target_fn)(GdkOHOSDisplay *display,
                                                void *native_window,
                                                GdkOHOSMouseType type,
                                                int button, double x, double y,
                                                unsigned int time_ms);
typedef void (*gdk_ohos_inject_key_fn)(GdkOHOSDisplay *display, unsigned int keyval,
                                        unsigned short hardware_keycode, int press,
                                        unsigned int state, unsigned int time_ms);
/* 多 Surface 阶段 4b: 按目标 OHNativeWindow 定向注入键事件 */
typedef void (*gdk_ohos_inject_key_target_fn)(GdkOHOSDisplay *display,
                                              void *native_window,
                                              unsigned int keyval,
                                              unsigned short hardware_keycode,
                                              int press, unsigned int state,
                                              unsigned int time_ms);
// BUG-158-33: 窗口失焦时关闭所有打开的 popup (菜单), 签名与
// gdkohos.h:gdk_ohos_display_dismiss_popups 一致。
typedef void (*gdk_ohos_dismiss_popups_fn)(GdkOHOSDisplay *display);
}

// BUG-158-33: IME 执行器前向声明 — 必须在全局作用域且先于所有匿名命名
// 空间 (定义在文件下方 IME 区, 外部链接): 命名空间内的引用若解析到匿名
// 命名空间符号会链接失败 (2026-10-27 真机构建复现)。
void ime_task_cb(void *data);

// 多 Surface 阶段 4d: GDK 在次窗口 toplevel 销毁时回调（定义见子 surface 映射）
static void OnSubWindowClosedByGecko(void *native_window, void *user_data);
// 多 Surface 阶段 9: 每个窗口标题变化 → ArkTS 标题栏
static void OnWindowTitleChanged(void *widget, const char *title);
// 多 Surface 阶段 11: 浏览器全屏状态变化 → OHOS 宿主窗口
static void OnWindowFullscreenChanged(void *widget, int fullscreen);

namespace {

// ---- GDK OHOS backend dlsym 查找结果 ----
void *g_gtk4_handle = nullptr;
gdk_ohos_set_native_window_fn g_gdk_set_native_window = nullptr;
gdk_ohos_inject_touch_fn      g_gdk_inject_touch = nullptr;
gdk_ohos_inject_touch_target_fn g_gdk_inject_touch_target = nullptr;
gdk_ohos_notify_resize_fn     g_gdk_notify_resize = nullptr;
gdk_ohos_inject_mouse_fn      g_gdk_inject_mouse = nullptr;
gdk_ohos_inject_mouse_target_fn g_gdk_inject_mouse_target = nullptr;
gdk_ohos_inject_key_fn        g_gdk_inject_key = nullptr;
gdk_ohos_inject_key_target_fn g_gdk_inject_key_target = nullptr;
gdk_ohos_dismiss_popups_fn    g_gdk_dismiss_popups = nullptr;
// BUG-158-33: IME 操作必须全部跑在 GTK 主循环线程 — 见 gdkohos.h
// gdk_ohos_display_post_ime_task 的注释 (UI 线程 Detach/Attach 与 IME 系统
// 回调线程竞争 → 堆损坏 → 事件队列 SIGSEGV)。
typedef void (*gdk_ohos_set_ime_task_cb_fn)(void *display, void (*cb)(void *));
typedef void (*gdk_ohos_post_ime_task_fn)(void *display, int visible);
gdk_ohos_set_ime_task_cb_fn   g_gdk_set_ime_task_cb = nullptr;
gdk_ohos_post_ime_task_fn     g_gdk_post_ime_task = nullptr;
// BUG-158-48 diagnostics: pull the backend's touch trace into hilog
// (the backend's g_warning never reaches hilog on-device).
typedef void (*gdk_ohos_touch_trace_fn)(char *buf, int buflen);
gdk_ohos_touch_trace_fn g_gdk_touch_trace = nullptr;
// BUG-158-47 diagnostics: same channel for the key routing trace.
typedef void (*gdk_ohos_key_trace_fn)(char *buf, int buflen);
gdk_ohos_key_trace_fn g_gdk_key_trace = nullptr;
// BUG-158-34: re-bind the native window on surface (re)creation + clear the
// pending event queue on surface destruction (window-session rebuild
// robustness — mechanism in gdkohos.h / gdkdisplay-ohos.c).
typedef void (*gdk_ohos_set_native_window_async_fn)(void *display,
                                                    void *native_window);
/* 多 Surface 阶段 2：把 ArkTS 子窗口 surface 绑定到等待中的 Gecko toplevel */
typedef int (*gdk_ohos_bind_toplevel_surface_fn)(void *display,
                                                 void *native_window, int w,
                                                 int h);
/* 多 Surface 阶段 3：子窗口 surface 尺寸变化 (OSK/窗口 resize) */
typedef int (*gdk_ohos_resize_toplevel_surface_fn)(void *display,
                                                   void *native_window, int w,
                                                   int h);
/* 多 Surface 阶段 6: ArkTS 标题栏关闭按钮 → 关闭对应 Gecko toplevel */
typedef int (*gdk_ohos_close_toplevel_for_nw_fn)(void *display,
                                                 void *native_window);
/* 多 Surface 阶段 11: F11 全屏切换（bridge 拦截 → GDK idle → libxul glue） */
typedef int (*gdk_ohos_toggle_fullscreen_for_nw_fn)(void *display,
                                                   void *native_window);
typedef int (*gdk_ohos_is_fullscreen_for_nw_fn)(void *display,
                                               void *native_window);
typedef int (*gdk_ohos_reload_for_nw_fn)(void *display, void *native_window);
typedef int (*gdk_ohos_zoom_for_nw_fn)(void *display, void *native_window,
                                     float delta);
typedef int (*gdk_ohos_zoom_reset_for_nw_fn)(void *display,
                                            void *native_window);
typedef int (*gdk_ohos_do_command_for_nw_fn)(void *display,
                                           void *native_window,
                                           const char *command);
/* 阶段 22: Chrome 缩放 keyval（equal/minus/0）。 */
#define GDK_KEY_equal   0x003d
#define GDK_KEY_minus   0x002d
#define GDK_KEY_0      0x0030
/* 多 Surface 阶段 9: GtkWidget → OHNativeWindow（标题同步） */
typedef void *(*gdk_ohos_nw_for_widget_fn)(void *display, void *widget);
typedef void (*ffx_set_title_cb_fn)(void (*cb)(void *widget, const char *title));
typedef void (*ffx_set_fullscreen_cb_fn)(void (*cb)(void *widget,
                                                    int fullscreen));
/* 多 Surface 阶段 4d: Gecko 关闭次窗口时 GDK 回调 bridge */
typedef void (*gdk_ohos_set_subwindow_closed_cb_fn)(
    void *display, void (*cb)(void *native_window, void *user_data),
    void *user_data);
typedef void (*gdk_ohos_clear_events_fn)(void *display);
gdk_ohos_set_native_window_async_fn g_gdk_set_native_window_async = nullptr;
gdk_ohos_bind_toplevel_surface_fn g_gdk_bind_toplevel_surface = nullptr;
gdk_ohos_resize_toplevel_surface_fn g_gdk_resize_toplevel_surface = nullptr;
gdk_ohos_set_subwindow_closed_cb_fn g_gdk_set_subwindow_closed_cb = nullptr;
gdk_ohos_close_toplevel_for_nw_fn g_gdk_close_toplevel_for_nw = nullptr;
gdk_ohos_toggle_fullscreen_for_nw_fn g_gdk_toggle_fullscreen_for_nw = nullptr;
gdk_ohos_is_fullscreen_for_nw_fn g_gdk_is_fullscreen_for_nw = nullptr;
gdk_ohos_reload_for_nw_fn g_gdk_reload_for_nw = nullptr;
gdk_ohos_zoom_for_nw_fn g_gdk_zoom_for_nw = nullptr;
gdk_ohos_zoom_reset_for_nw_fn g_gdk_zoom_reset_for_nw = nullptr;
gdk_ohos_do_command_for_nw_fn g_gdk_do_command_for_nw = nullptr;
gdk_ohos_nw_for_widget_fn g_gdk_nw_for_widget = nullptr;
ffx_set_title_cb_fn g_ffx_set_title_cb = nullptr;
ffx_set_fullscreen_cb_fn g_ffx_set_fullscreen_cb = nullptr;
gdk_ohos_clear_events_fn            g_gdk_clear_events = nullptr;
GdkOHOSDisplay *g_ohos_display = nullptr;  // XRE_main 启动后获取
int g_initial_w = 0;  // XComponent 实际 surface 尺寸 (on_surface_created 时获取)
int g_initial_h = 0;

// ---- 单实例 bridge state ----
OH_NativeXComponent *g_component = nullptr;
void *g_native_window = nullptr;
atomic_bool g_ready = false;
atomic_bool g_loading = false;
atomic_bool g_gecko_started = false;
atomic_bool g_gecko_thread_running = false;

// ---- 页面导航状态 (ArkTS 轮询) ----
atomic_bool g_can_go_back = false;
atomic_bool g_can_go_forward = false;
char g_current_url[2048] = {0};
char g_title[1024] = {0};

// ---- 启动 URL (ArkTS 在 XComponent 创建前通过 setStartupUrl 注入) ----
// 默认 about:home (本地页面, 不依赖网络); 若 App 设置了则用设置值 (-url 打开)。
char g_startup_url[2048] = {0};
// 用户/ArkTS 主动导航后置位: 启动页重试线程必须停止, 否则会不断 LoadURI
// 启动页把用户导航 (如 about:preferences) 取消掉 (离线时启动页永远加载不完,
// 重试会持续 45 次 ≈ 67s, 表现为设置页/历史页打开极慢或空白)。
atomic_bool g_user_navigated = false;

// ---- 手机形态 UI (ArkTS 在 XComponent 创建前通过 setPhoneMode 注入) ----
atomic_bool g_phone_mode = false;
atomic_int g_phone_dpr_milli = 1000;  // DPR * 1000, 避免浮点原子操作

// ---- libxul 运行时导航 glue (dlsym 自 libxul.so) ----
// FirefoxOHOSLoadURI 真正导航; FirefoxOHOSGetNavState 读取实时导航状态。
typedef void (*ffx_load_uri_fn)(const char*);
typedef void (*ffx_open_new_tab_fn)(const char*);
typedef void (*ffx_get_nav_state_fn)(bool*, bool*, bool*, char*, size_t);
typedef void (*ffx_init_nav_fn)(void);
typedef void (*ffx_nav_action_fn)(void);
typedef void (*ffx_get_title_fn)(char*, size_t);
typedef void (*ffx_get_phone_ui_state_fn)(int*, bool*, int*);
typedef void (*ffx_set_zoom_fn)(float);
typedef void (*ffx_run_chrome_command_fn)(const char*);

// (ffx_startup_loader_thread 的全局前向声明见第 67 行下方, 与定义处同作用域)
ffx_load_uri_fn g_firefox_load_uri = nullptr;
ffx_open_new_tab_fn g_firefox_open_new_tab = nullptr;
ffx_get_nav_state_fn g_firefox_get_nav_state = nullptr;
ffx_init_nav_fn g_firefox_init_nav = nullptr;
ffx_nav_action_fn g_firefox_go_back = nullptr;
ffx_nav_action_fn g_firefox_go_forward = nullptr;
ffx_nav_action_fn g_firefox_reload = nullptr;
ffx_nav_action_fn g_firefox_stop = nullptr;
ffx_get_title_fn g_firefox_get_title = nullptr;
ffx_get_phone_ui_state_fn g_firefox_get_phone_ui_state = nullptr;
ffx_set_zoom_fn g_firefox_set_zoom = nullptr;
ffx_run_chrome_command_fn g_firefox_run_chrome_command = nullptr;

// 前向声明: 定义在文件后部(RefreshNavState 之后), 此处先于 GeckoMainThread
// 的 std::thread(StartupPageLoader) 使用。EnsureStartupPageLoaded 的签名见上方
// 第 67 行的统一前向声明(用普通 C 类型, 与 GSourceFunc ABI 兼容)。

// BUG-158-47 (2026-11-13): stderr 日志 → hilog 转发。
// Gecko 的 stderr/stdout 落在 app 沙箱文件 (freopen 可靠); 该文件在本机可
// 由 `hdc shell tail` 直接读取, 但自动化测试通常只抓 hilog, 故此处起一个
// 后台线程 tail 文件, 把关键诊断行经 hilog 转发 (前缀 [ffxlog]).
// 只转发含关键字的行 (渲染日志洪峰会冲掉菜单/输入序列)。
// 用 pthread (本文件既有模式); std::thread+lambda 在本 TU 实例化 cxxalloc.h
// → moz_xmalloc 链接错误 (ld.lld: undefined symbol, 已实测)。
static bool ffxlog_line_interesting(const char* line) {
  static const char* kNeedles[] = {
      "key_press_event",   "key_release_event", "HandleKeyPressEvent",
      "FFX-EVT",           "FFX-TREE",          "inject_touch",
      "popup overlay",     "gFocusWindow",      "OnContainerFocus",
      "SetFocus Raise",
  };
  for (const char* needle : kNeedles) {
    if (strstr(line, needle)) return true;
  }
  return false;
}

// BUG-158-52: 首次运行播种默认 UI 语言 zh-CN。
// 仅当 prefs.js 中没有 intl.locale.ohos_default_applied 标记时执行一次：
// 过滤旧的 intl.locale.requested 行，追加 zh-CN + 标记后原子重写。
// 之后用户在 about:config 选 en-US 会写入 prefs.js 并跨重启保留
// （BUG-158-49 已确保 prefs.js 不被覆盖），不会被本函数再次改写。
static void ffx_seed_default_locale(const char* aProfileDir) {
  char path[PATH_MAX];
  char tmp[PATH_MAX];
  snprintf(path, sizeof(path), "%s/prefs.js", aProfileDir);
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);

  FILE* in = fopen(path, "r");
  if (in) {
    char line[2048];
    bool applied = false;
    while (fgets(line, sizeof(line), in)) {
      if (strstr(line, "intl.locale.ohos_default_applied")) {
        applied = true;
        break;
      }
    }
    fclose(in);
    if (applied) {
      return;
    }
  }

  in = fopen(path, "r");
  FILE* out = fopen(tmp, "w");
  if (!out) {
    if (in) {
      fclose(in);
    }
    return;
  }
  if (in) {
    char line[2048];
    while (fgets(line, sizeof(line), in)) {
      if (strstr(line, "intl.locale.requested")) {
        continue;  // 丢弃旧值（v13 强制 en-US 留下的）
      }
      fputs(line, out);
    }
    fclose(in);
  }
  fprintf(out, "user_pref(\"intl.locale.requested\", \"zh-CN\");\n");
  fprintf(out, "user_pref(\"intl.locale.ohos_default_applied\", true);\n");
  fclose(out);
  rename(tmp, path);
  OH_LOG_INFO_JS("默认 UI 语言已播种: zh-CN (%{public}s)", path);
}

static void* ffx_stderr_relay_thread(void* arg) {
  const char* path = (const char*)arg;
  FILE* f = fopen(path, "r");
  // 全新安装/缓存目录重建时日志文件可能尚未创建: 重试等待, 否则转发线程直接退出。
  while (!f) {
    usleep(200000);
    f = fopen(path, "r");
  }
  long last = 0;
  char buf[2048];
  for (;;) {
    usleep(200000);  // 200ms: 缩小批次粒度, 便于事件归属
    if (fseek(f, 0, SEEK_END) != 0) {
      last = 0;
      fseek(f, 0, SEEK_SET);
      continue;
    }
    long cur = ftell(f);
    if (cur <= last) continue;
    fseek(f, last, SEEK_SET);
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    last = ftell(f);
    if (n == 0) continue;
    buf[n] = '\0';
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
      if (i == n || buf[i] == '\n') {
        size_t len = i - start;
        if (len > 0) {
          char saved = buf[start + len];
          buf[start + len] = '\0';
          if (ffxlog_line_interesting(buf + start)) {
            OH_LOG_INFO_JS("[ffxlog] %{public}s", buf + start);
          }
          buf[start + len] = saved;
        }
        start = i + 1;
      }
    }
  }
  return nullptr;
}

// ---- Gecko Bootstrap 单例 ----
mozilla::Bootstrap::UniquePtr g_bootstrap = nullptr;
void *g_libxul_handle = nullptr;

// ---- FilePicker (BUG-158-28) ----
// Gecko nsFilePicker ⇄ ArkTS DocumentViewPicker。发射器安装点在 libxul
// dlsym 批处理处 (engine ready 时); 本侧负责 napi 线程安全投递与 resolve 回传。
#include "node_api.h"

static napi_threadsafe_function g_fp_tsf = nullptr;

static void CallJsOnRequest(napi_env env, napi_value jsCb, void * /*ctx*/,
                            void *data) {
  char *json = (char *)data;
  if (!json) return;
  do {
    napi_value args[1];
    if (napi_create_string_utf8(env, json, NAPI_AUTO_LENGTH, &args[0]) !=
        napi_ok) {
      break;
    }
    napi_value global;
    if (napi_get_global(env, &global) != napi_ok) break;
    napi_call_function(env, global, jsCb, 1, args, nullptr);
  } while (0);
  free(json);
}

// Gecko 任意线程 → JS 线程 (请求/written 事件 JSON)
static void bridge_fp_emit(const char *aJSON) {
  OH_LOG_INFO(LOG_APP, "fp_emit: tsf=%{public}llx json=%{public}s",
              (unsigned long long)(uintptr_t)g_fp_tsf,
              aJSON ? aJSON : "(null)");
  if (!g_fp_tsf || !aJSON) return;
  char *copy = strdup(aJSON);
  if (!copy) return;
  napi_status rc =
      napi_call_threadsafe_function(g_fp_tsf, copy, napi_tsfn_nonblocking);
  if (rc != napi_ok) {
    OH_LOG_ERROR(LOG_APP, "fp_emit: tsf call failed rc=%{public}d", (int)rc);
    free(copy);
  }
}

// firefox_bridge_filepicker_set_handler / _resolve 定义于本文件末尾
// (匿名 namespace 之外 —— 头文件 FFX_EXPORT 声明要求外部链接)。

// ---- 预加载: 在 onCreate 阶段启动, 尽早 dlopen libxul.so ----
static pthread_t g_preload_thread = 0;
static atomic_bool g_preload_started = false;
static void *g_preload_handle = nullptr;

// ---- 沙箱 GRE 路径 (EntryAbility 在启动时通过 setGrePath 通知) ----
char g_gre_path[PATH_MAX] = {0};  // 默认空, Gecko 启动时若未设置则用 cacheDir 兜底

// ---- Gecko 启动参数 ----
// 在堆上分配 argv,避免全局变量在 .data 段中与字符串数据相邻,
// 防止 gArgv 偏移错误时读到字符串内容而非指针。
static char **g_gecko_argv = nullptr;
static int g_gecko_argc = 0;

static void InitGeckoArgs() {
  // -single-process: 单进程模式 (OpenHarmony 无法 spawn content 子进程)
  // -no-remote: 独立实例
  // 注意: 不再传 -profile. 实测 -profile 会让 XRE_main 早期崩溃 (SIGSEGV,
  // 迭代堆上字符串数组时野指针 0x00xx0000000000). 改为在 ~/.mozilla/firefox/
  // 写 profiles.ini 指向我们创建的 profile 目录, 这是 Firefox 选取 profile 的
  // 标准机制, 不会触发 -profile 那条崩溃路径.
  // -url <startupUrl>: MVP 阶段通过命令行参数在启动时打开主页, 避免运行时
  // 导航 glue (Firefox 140 未暴露 nsIWebNavigation 反射). 默认 about:home。
  const char *startup_url = g_startup_url[0] ? g_startup_url : "about:home";

  g_gecko_argc = 5;
  g_gecko_argv = (char**)calloc(g_gecko_argc + 1, sizeof(char*));
  g_gecko_argv[0] = strdup("firefox");
  g_gecko_argv[1] = strdup("-single-process");
  g_gecko_argv[2] = strdup("-no-remote");
  g_gecko_argv[3] = strdup("-url");
  g_gecko_argv[4] = strdup(startup_url);
}

}  // namespace

// 初始化锁
pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_t g_gecko_thread = 0;

// Gecko 主线程入口: 调用 Bootstrap->XRE_main 启动 Gecko
void *GeckoMainThread(void *arg);

// ============================================================
// Gecko 启动: 获取 Bootstrap + XRE_main
// ============================================================
namespace {

// StaticXREAppData: Gecko 应用元数据
// 设置 minVersion/maxVersion,否则 Gecko 报 "MinVersion not specified"
struct FfxStaticXREAppData : public mozilla::StaticXREAppData {
  FfxStaticXREAppData() {
    name = "firefox";
    // 必须与 GRE 的 platform.ini Milestone 一致, 否则 XRE_main 立即返回 1:
    // "Platform version '146.0' is not compatible with minVersion/maxVersion"
    // (真机已复现 —— appData 残留参考工程 140.13.0 导致版本检查失败早退)
    version = "158.0";
    buildID = "20261014032705";
    vendor = "Mozilla";
    ID = "{ec8030f7-c20a-464f-9b0e-13a3a9e97384}";
    minVersion = "158.0";
    maxVersion = "158.0";
    copyright = "Mozilla";
    profile = "";
    flags = 0;
  }
};

FfxStaticXREAppData g_app_data;

// 前置声明: GeckoMainThread 在 AcquireBootstrap 之前定义,需可见声明。
bool AcquireBootstrap();

// GTK init 类型声明
typedef int (*gtk_init_check_fn)(void);
typedef void *(*gdk_display_get_default_fn)(void);
typedef void *(*gdk_display_get_default_seat_fn)(void *);

// ---- 事件记录器: 用公开 API gdk_event_handler_set 截获 GTK 主循环事件 ----
// 首轮结论: 点击序列 TOUCH_BEGIN/BUTTON_PRESS/TOUCH_END/BUTTON_RELEASE 全部
// 到达 gtk_main_do_event, 但 nsWindow::OnButtonPressEvent 从未触发 → 死在
// gtk_main_do_event 内部路由。本轮升级 (事件解剖): 对每个非 MOTION 事件输出 —
//   win    = event->any.window (GdkWindow)
//   widget = gtk_get_event_widget() (NULL ⇒ 窗口 user_data 断链, GTK 静默丢弃;
//            否则为事件目标 widget 及其名称)
//   grab   = gdk_device_grab_info() (非 NULL ⇒ 存在活动设备 grab, 事件可能被
//            rewrite_event_for_grabs 改写到 grab 窗口或被 blocked 分支拦截)
static void (*g_gtk_main_do_event_orig)(void *event, void *data) = nullptr;

// 解剖函数由 InitGTKBeforeXUL 在安装记录器前 dlsym 填充
static void *(*ffx_gtk_get_event_widget)(void *event) = nullptr;
static const char *(*ffx_gtk_widget_get_name)(void *widget) = nullptr;
static void *(*ffx_gdk_event_get_device)(const void *event) = nullptr;
static int (*ffx_gdk_device_grab_info)(void *display, void *device,
                                       void **grab_window, int *owner_events) = nullptr;
static void *(*ffx_gdk_display_get_default_q)(void) = nullptr;
// 窗口树解剖 (全公开 API)
static void *(*ffx_gdk_window_get_toplevel)(void *window) = nullptr;
static void *(*ffx_gdk_window_peek_children)(void *window) = nullptr;
static void (*ffx_gdk_window_get_geometry)(void *window, int *x, int *y,
                                           int *width, int *height) = nullptr;
static int (*ffx_gdk_window_is_visible)(void *window) = nullptr;
static void (*ffx_gdk_window_get_user_data)(void *window, void **user_data) = nullptr;

// GList 最小布局: data@0, next@8 (glib 二进制稳定)
typedef struct { void *data; void *next; void *prev; } FfxGList;

static void ffx_dump_window_tree(void *win, int depth) {
  if (!win || depth > 2) return;
  int x = -1, y = -1, w = -1, h = -1;
  void *ud = nullptr;
  if (ffx_gdk_window_get_geometry)
    ffx_gdk_window_get_geometry(win, &x, &y, &w, &h);
  if (ffx_gdk_window_get_user_data)
    ffx_gdk_window_get_user_data(win, &ud);
  const char *nm =
      (ud && ffx_gtk_widget_get_name) ? ffx_gtk_widget_get_name(ud) : nullptr;
  int vis = ffx_gdk_window_is_visible ? ffx_gdk_window_is_visible(win) : -1;
  fprintf(stderr, "[FFX-TREE] %*swin=%p geo=%dx%d@%d,%d vis=%d ud=%p(%s)\n",
          depth * 2, "", win, w, h, x, y, vis, ud,
          ud ? (nm ? nm : "noname") : "(null)");
  if (ffx_gdk_window_peek_children) {
    for (FfxGList *l = (FfxGList *)ffx_gdk_window_peek_children(win); l;
         l = (FfxGList *)l->next)
      ffx_dump_window_tree(l->data, depth + 1);
  }
}

static void ffx_event_logger(void *event, void *data) {
  if (event) {
    int t = *(int *)event;
    if (t != 1) {  // MOTION 刷屏, 跳过
      void *win = *(void **)((char *)event + 8); // GdkEventAny: type@0, window@8
      void *w = ffx_gtk_get_event_widget ? ffx_gtk_get_event_widget(event) : nullptr;
      /* 阶段 14 修复: 关窗（Ctrl+W 最后一个标签）时 GTK 会派发
       * focus-out/unmap 等事件，其 window 的 user_data 可能已随 widget
       * 释放；对这些非输入事件再调 gtk_widget_get_name 会 SIGSEGV。
       * 仅输入事件（motion/button/key/crossing/touch）保证 widget 存活。 */
      const int input_evt = (t == 3 || t == 4 || t == 7 || t == 8 ||
                             t == 9 || t == 10 || t == 11 || t >= 18);
      const char *wname = (w && ffx_gtk_widget_get_name && input_evt)
                              ? ffx_gtk_widget_get_name(w)
                              : nullptr;
      void *grab_win = nullptr;
      int owner = 0, has_grab = 0;
      if (ffx_gdk_event_get_device && ffx_gdk_device_grab_info &&
          ffx_gdk_display_get_default_q) {
        void *dev = ffx_gdk_event_get_device(event);
        if (dev)
          has_grab = ffx_gdk_device_grab_info(ffx_gdk_display_get_default_q(),
                                              dev, &grab_win, &owner);
      }
      fprintf(stderr, "[FFX-EVT] type=%d win=%p widget=%p(%s) grab=%p owner=%d\n",
              t, win, w, w ? (wname ? wname : "noname") : "NULL",
              has_grab ? grab_win : nullptr, owner);
      // RESIZE-PROBE: BUTTON_PRESS/RELEASE 打印事件坐标 (GdkEventButton:
      // GdkEventAny{type@0,window@8,send_event@16} + time@20 + x@24 + y@32),
      // 对照注入坐标定位命中错位环节。
      if (t == 4 || t == 7) {
        double ex = 0, ey = 0;
        memcpy(&ex, (char *)event + 24, sizeof ex);
        memcpy(&ey, (char *)event + 32, sizeof ey);
        fprintf(stderr, "[FFX-EVT]   btn@%.0f,%.0f\n", ex, ey);
      }
      // BUTTON_PRESS 时 dump 事件窗口所属 toplevel 的子窗口树:
      // 揭示 MozContainer GdkWindow 的真实几何/可见性 —— 判定命中测试
      // 为何返回 toplevel (子窗口未覆盖/未映射/几何过期)。
      if (t == 4 && ffx_gdk_window_get_toplevel) {
        void *top = ffx_gdk_window_get_toplevel(win);
        ffx_dump_window_tree(top ? top : win, 0);
      }
    }
  }
  if (g_gtk_main_do_event_orig)
    g_gtk_main_do_event_orig(event, data);
}

// 在 dlopen libxul.so 之前初始化 GTK + 注入 OHNativeWindow。
// 关键:libxul.so 的静态初始化器需要 GDK display 已打开,否则会阻塞在
// mutex 等待 (静态初始化器尝试访问 display → display 未打开 → 死锁)。
// 先 gtk_init_check → 打开 OHOS display → 注入 native window → 再 dlopen libxul.so。
bool InitGTKBeforeXUL() {
  setenv("GDK_BACKEND", "ohos", 1);
  // GTK_DEBUG=events: gtk_main_do_event 收到每个事件都打一行 (类型/目标 widget),
  // 用于定位「GDK 收到 BUTTON_PRESS 但 nsWindow 处理器从未触发」的断点 ——
  // 若此日志有事件而 nsWindow 无, 则死在 widget 路由 (user_data/信号链);
  // 若此日志也无事件, 则死在 GDK 队列内部 (grab ownership / queue unlink)。
  setenv("GTK_DEBUG", "events", 1);
  // BUG-146-19: 旧"强制软件渲染"时代遗留的 MOZ_WEBRENDER=0 已移除 —
  // 它直接强制 SWGL 软件合成器, 压过 prefs 的硬件 WR 配置 (真机日志
  // 实证 RenderCompositorSWGL 被选)。GSK_RENDERER=cairo 保留 (GSK 仅
  // 影响 GTK client-side decorations, 不进入 Gecko 渲染路径).
  setenv("GSK_RENDERER", "cairo", 1);
  setenv("NO_AT_BRIDGE", "1", 1);
  // FIX-19 (语义对齐合入自 gtk3-ohos): 显式要求启用 GPU 呈现层硬件加速，
  // 避免环境残留的 FFX_GPU_PRESENT=0 把 GLES present 静默降级到 CPU 路径。
  setenv("FFX_GPU_PRESENT", "1", 1);
  OH_LOG_INFO_JS("环境: GDK_BACKEND=ohos FFX_GPU_PRESENT=1(GPU 呈现要求启用) "
                 "GSK_RENDERER=cairo(widget 光栅化 CPU)");

  dlerror();
  // 顺序很关键: 先 dlopen libgdk-3.so (RTLD_GLOBAL), 再 dlopen libgtk-3.so。
  // gdk_ohos_* 符号只存在于 libgdk-3, 必须从它的 handle 做 dlsym (libgtk 里是 NULL)。
  // RTLD_GLOBAL 让 libgdk 的全局符号 (含 gdk_ohos_*) 对后续 dlopen 的 libxul.so 可见,
  // 否则 WebRender/GDK 调用链里解析不到这些符号。
  //
  // 必须用“裸名”(libgdk-3.so / libgtk-3.so), 与 libxul.so / libmozgtk.so 的 DT_NEEDED
  // 名字完全一致。否则动态链接器会把 "libgtk-3.so" 和 "libgtk-3.so.0" 当作两个不同
  // 对象各加载一份, 导致 GdkDisplayManager 这个 glib 类型被注册两次, XRE_main 里
  // 的 gtk_parse_args 再次注册时 "cannot register existing type" 并 NULL 解引用崩溃。
  void *gdk_handle = dlopen("libgdk-3.so", RTLD_LAZY | RTLD_GLOBAL);
  if (!gdk_handle) {
    gdk_handle = dlopen("libgdk-3.so.0", RTLD_LAZY | RTLD_GLOBAL);
  }
  if (!gdk_handle) {
    OH_LOG_ERROR_JS("dlopen libgdk-3.so 失败: %{public}s", dlerror());
    return false;
  }

  void *gtk_handle = dlopen("libgtk-3.so", RTLD_LAZY | RTLD_GLOBAL);
  if (!gtk_handle) {
    gtk_handle = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_GLOBAL);
  }
  if (!gtk_handle) {
    OH_LOG_ERROR_JS("dlopen libgtk-3.so 失败: %{public}s", dlerror());
    return false;
  }

  // 查找 OHOS backend 符号 —— 必须从 libgdk handle (这些符号由 libgdk-3.so.0 导出)
  g_gdk_set_native_window = (gdk_ohos_set_native_window_fn)
      dlsym(gdk_handle, "gdk_ohos_display_set_native_window");
  g_gdk_inject_touch = (gdk_ohos_inject_touch_fn)
      dlsym(gdk_handle, "gdk_ohos_display_inject_touch");
  g_gdk_inject_touch_target = (gdk_ohos_inject_touch_target_fn)
      dlsym(gdk_handle, "gdk_ohos_display_inject_touch_target");
  g_gdk_notify_resize = (gdk_ohos_notify_resize_fn)
      dlsym(gdk_handle, "gdk_ohos_display_notify_resize");
  g_gdk_inject_mouse = (gdk_ohos_inject_mouse_fn)
      dlsym(gdk_handle, "gdk_ohos_display_inject_mouse");
  g_gdk_inject_mouse_target = (gdk_ohos_inject_mouse_target_fn)
      dlsym(gdk_handle, "gdk_ohos_display_inject_mouse_target");
  g_gdk_inject_key = (gdk_ohos_inject_key_fn)
      dlsym(gdk_handle, "gdk_ohos_display_inject_key");
  g_gdk_inject_key_target = (gdk_ohos_inject_key_target_fn)
      dlsym(gdk_handle, "gdk_ohos_display_inject_key_target");
  g_gdk_dismiss_popups = (gdk_ohos_dismiss_popups_fn)
      dlsym(gdk_handle, "gdk_ohos_display_dismiss_popups");
  g_gdk_set_ime_task_cb = (gdk_ohos_set_ime_task_cb_fn)
      dlsym(gdk_handle, "gdk_ohos_display_set_ime_task_cb");
  g_gdk_post_ime_task = (gdk_ohos_post_ime_task_fn)
      dlsym(gdk_handle, "gdk_ohos_display_post_ime_task");
  g_gdk_set_native_window_async = (gdk_ohos_set_native_window_async_fn)
      dlsym(gdk_handle, "gdk_ohos_display_set_native_window_async");
  g_gdk_bind_toplevel_surface = (gdk_ohos_bind_toplevel_surface_fn)
      dlsym(gdk_handle, "gdk_ohos_display_bind_toplevel_surface");
  g_gdk_resize_toplevel_surface = (gdk_ohos_resize_toplevel_surface_fn)
      dlsym(gdk_handle, "gdk_ohos_display_resize_toplevel_surface");
  g_gdk_set_subwindow_closed_cb = (gdk_ohos_set_subwindow_closed_cb_fn)
      dlsym(gdk_handle, "gdk_ohos_display_set_subwindow_closed_cb");
  g_gdk_close_toplevel_for_nw = (gdk_ohos_close_toplevel_for_nw_fn)
      dlsym(gdk_handle, "gdk_ohos_display_close_toplevel_for_nw");
  g_gdk_toggle_fullscreen_for_nw = (gdk_ohos_toggle_fullscreen_for_nw_fn)
      dlsym(gdk_handle, "gdk_ohos_display_toggle_fullscreen_for_nw");
  g_gdk_is_fullscreen_for_nw = (gdk_ohos_is_fullscreen_for_nw_fn)
      dlsym(gdk_handle, "gdk_ohos_display_is_fullscreen_for_nw");
  g_gdk_reload_for_nw = (gdk_ohos_reload_for_nw_fn)
      dlsym(gdk_handle, "gdk_ohos_display_reload_for_nw");
  g_gdk_zoom_for_nw = (gdk_ohos_zoom_for_nw_fn)
      dlsym(gdk_handle, "gdk_ohos_display_zoom_for_nw");
  g_gdk_zoom_reset_for_nw = (gdk_ohos_zoom_reset_for_nw_fn)
      dlsym(gdk_handle, "gdk_ohos_display_zoom_reset_for_nw");
  g_gdk_do_command_for_nw = (gdk_ohos_do_command_for_nw_fn)
      dlsym(gdk_handle, "gdk_ohos_display_do_command_for_nw");
  g_gdk_nw_for_widget = (gdk_ohos_nw_for_widget_fn)
      dlsym(gdk_handle, "gdk_ohos_display_nw_for_widget");
  g_gdk_clear_events = (gdk_ohos_clear_events_fn)
      dlsym(gdk_handle, "gdk_ohos_display_clear_events");
  g_gdk_touch_trace = (gdk_ohos_touch_trace_fn)
      dlsym(gdk_handle, "gdk_ohos_display_touch_trace");
  g_gdk_key_trace = (gdk_ohos_key_trace_fn)
      dlsym(gdk_handle, "gdk_ohos_display_key_trace");
  OH_LOG_INFO_JS("GDK OHOS 符号: set_native_window=%{public}s async=%{public}s clear_events=%{public}s inject_touch=%{public}s notify_resize=%{public}s inject_mouse=%{public}s inject_key=%{public}s dismiss_popups=%{public}s touch_trace=%{public}s key_trace=%{public}s",
                 g_gdk_set_native_window ? "OK" : "MISSING",
                 g_gdk_set_native_window_async ? "OK" : "MISSING",
                 g_gdk_clear_events ? "OK" : "MISSING",
                 g_gdk_inject_touch ? "OK" : "MISSING",
                 g_gdk_notify_resize ? "OK" : "MISSING",
                 g_gdk_inject_mouse ? "OK" : "MISSING",
                 g_gdk_inject_key ? "OK" : "MISSING",
                 g_gdk_dismiss_popups ? "OK" : "MISSING",
                 g_gdk_touch_trace ? "OK" : "MISSING",
                 g_gdk_key_trace ? "OK" : "MISSING");

  // gtk_init_check: 打开默认 display (GDK_BACKEND=ohos → OHOS display)
  auto gtk_init = (gtk_init_check_fn)dlsym(gtk_handle, "gtk_init_check");
  if (!gtk_init) {
    OH_LOG_ERROR_JS("dlsym gtk_init_check 失败: %{public}s", dlerror());
    return false;
  }
  int rc = gtk_init();
  OH_LOG_INFO_JS("gtk_init_check 返回 %{public}d", rc);
  if (rc == 0) {
    OH_LOG_ERROR_JS("gtk_init_check 失败 (GTK 初始化失败)");
    return false;
  }
  // 安装事件记录器 (gtk_init 之后, 主循环启动之前):
  // gdk_event_handler_set 是 GTK 公开 API, 设置 gtk_main_do_event 的上游
  // 处理器 —— 每个被 GTK 主循环接收的事件都会先经过这里。
  {
    typedef void (*gdk_event_handler_set_fn)(void (*func)(void *, void *),
                                             void *data,
                                             void (*notify)(void *));
    auto evset = (gdk_event_handler_set_fn)dlsym(gtk_handle, "gdk_event_handler_set");
    if (evset) {
      // GTK 内部用 gtk_get_current_event 转发链, 直接把原 handler 调用链保留
      g_gtk_main_do_event_orig = (void (*)(void *, void *))dlsym(gtk_handle, "gtk_main_do_event");
      // 事件解剖: widget 归属 (user_data) 与设备 grab 状态
      ffx_gtk_get_event_widget = (void *(*)(void *))dlsym(gtk_handle, "gtk_get_event_widget");
      ffx_gtk_widget_get_name = (const char *(*)(void *))dlsym(gtk_handle, "gtk_widget_get_name");
      ffx_gdk_event_get_device = (void *(*)(const void *))dlsym(gtk_handle, "gdk_event_get_device");
      ffx_gdk_device_grab_info = (int (*)(void *, void *, void **, int *))dlsym(gtk_handle, "gdk_device_grab_info");
      ffx_gdk_display_get_default_q = (void *(*)(void))dlsym(gtk_handle, "gdk_display_get_default");
      // 窗口树解剖
      ffx_gdk_window_get_toplevel = (void *(*)(void *))dlsym(gtk_handle, "gdk_window_get_toplevel");
      ffx_gdk_window_peek_children = (void *(*)(void *))dlsym(gtk_handle, "gdk_window_peek_children");
      ffx_gdk_window_get_geometry = (void (*)(void *, int *, int *, int *, int *))dlsym(gtk_handle, "gdk_window_get_geometry");
      ffx_gdk_window_is_visible = (int (*)(void *))dlsym(gtk_handle, "gdk_window_is_visible");
      ffx_gdk_window_get_user_data = (void (*)(void *, void **))dlsym(gtk_handle, "gdk_window_get_user_data");
      evset(ffx_event_logger, nullptr, nullptr);
      OH_LOG_INFO_JS("FFX-EVT 事件记录器已安装");
    } else {
      OH_LOG_WARN_JS("gdk_event_handler_set dlsym 失败: %{public}s", dlerror());
    }
  }
  // GTK 默认字体: 无 XSETTINGS 时 GTK 用编译默认 "Cantarell 11", 而
  // Cantarell 在设备上只能被 fontconfig 匹配到 HMOS Color Emoji (无拉丁
  // 字形) → chrome 文字全部空白。gtk-font-name 直接指向系统实存字体
  // (探针已证实 match('HarmonyOS Sans') 成功), pango 走 fontconfig。
  {
    // gtk_settings_get_default 在 libgtk-3.so (gtk_handle, 已 dlopen);
    // g_object_set 在 libgobject (GTK 的依赖, RTLD_GLOBAL 已可见)。
    void* (*gtk_settings_default)(void) =
        (void* (*)(void))dlsym(gtk_handle, "gtk_settings_get_default");
    void (*gset)(void*, const char*, ...) =
        (void (*)(void*, const char*, ...))dlsym(gtk_handle, "g_object_set");
    if (!gset || !gtk_settings_default)
      OH_LOG_WARN_JS("dlsym gtk_settings/g_object_set 失败: %{public}s", dlerror());
    if (gset && gtk_settings_default) {
      void *settings = gtk_settings_default();
      if (settings) {
        // g_object_set 按属性的 pspec 类型取 varargs, string 属性直接传
        // char* + NULL 结尾, 无需 G_TYPE 宏。
        gset(settings, "gtk-font-name", "HarmonyOS Sans 11", nullptr);
        OH_LOG_INFO_JS("gtk-font-name 已设为 HarmonyOS Sans 11");
      }
    } else {
      OH_LOG_WARN_JS("g_object_set/gtk_settings_get_default 缺失, 无法设 gtk-font-name");
    }
  }

  // 获取默认 display 并注入 OHNativeWindow —— gdk_display_get_default 也在 libgdk-3.so.0
  if (g_gdk_set_native_window) {
    auto gdk_display_get_default = (gdk_display_get_default_fn)
        dlsym(gdk_handle, "gdk_display_get_default");
    if (gdk_display_get_default) {
      void *display = gdk_display_get_default();
      OH_LOG_INFO_JS("gdk_display_get_default = %{public}p", display);
      if (display && g_native_window) {
        g_gdk_set_native_window((GdkOHOSDisplay *)display, g_native_window);
        g_ohos_display = (GdkOHOSDisplay *)display;
        OH_LOG_INFO_JS("OHNativeWindow 已注入 GDK display: window=%{public}p", g_native_window);
        // BUG-158-33: 注册 IME 执行器 — 所有 IME 会话操作经 post_ime_task
        // 投递到 GTK 主循环线程执行 (本初始化函数就在该线程上运行)。
        if (g_gdk_set_subwindow_closed_cb) {
          g_gdk_set_subwindow_closed_cb(g_ohos_display,
                                        OnSubWindowClosedByGecko, nullptr);
        }
        if (g_gdk_set_ime_task_cb) {
          g_gdk_set_ime_task_cb(g_ohos_display, ime_task_cb);
          OH_LOG_INFO_JS("IME task callback 已注册 (GTK 主循环线程执行)");
        } else {
          OH_LOG_WARN_JS("gdk_ohos_display_set_ime_task_cb 缺失 — IME 将走直接调用回退");
        }
      } else {
        OH_LOG_ERROR_JS("display 或 native_window 为空: display=%{public}p window=%{public}p",
                        display, g_native_window);
      }
    }
  }

  return true;
}

void *GeckoMainThread(void *arg) {
  (void)arg;
  OH_LOG_INFO_JS("GeckoMainThread: 启动 Gecko embedding via XRE_main");

  // 1. 先初始化 GTK + 注入 OHNativeWindow (必须在 dlopen libxul.so 之前!)
  //    libxul.so 静态初始化器需要 GDK display 已打开。
  if (!InitGTKBeforeXUL()) {
    OH_LOG_ERROR_JS("InitGTKBeforeXUL 失败, XRE_main 无法启动");
    atomic_store(&g_gecko_thread_running, false);
    return nullptr;
  }

  // 字体探针: gtk_init 之后 fontconfig 已可查。dlsym libfontconfig (GTK 依赖,
  // 已随 RTLD_GLOBAL 加载) 打印: (1) FcConfigGetFilename — fontconfig 实际使用的
  // 配置文件 (必须是 <GRE>/fonts.conf, 否则别名规则不生效);
  // (2) sans-serif/monospace/Cantarell 解析出的 family 列表 (为空 => chrome 文字
  // 全部渲染空白, 只剩 cairo 矢量控件框)。
  {
    void *fc = dlopen("libfontconfig.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!fc) fc = dlopen("libfontconfig.so", RTLD_LAZY | RTLD_GLOBAL);
    if (fc) {
      typedef int        (*FcInit_t)(void);
      typedef void*      (*FcConfigGetCurrent_t)(void);
      // 注意: 本项目交叉编译安装的 fontconfig 用的是双参数签名
      //   FcChar8 *FcConfigGetFilename(FcConfig *config, const FcChar8 *url)
      // (firefox/install/arm64-v8a/include/fontconfig/fontconfig.h:448)。
      // 若误用旧单参签名, 库内会解引用 x1(调用者残留垃圾值) → SIGSEGV@0x4
      // (faultlogger cppcrash-20260915085913014 即此)。url=NULL 时返回
      // 配置文件自身的解析路径 —— 正是探针想要的。
      typedef char*      (*FcConfigGetFilename_t)(void*, const char*);
      typedef void*      (*FcNameParse_t)(const char*);
      typedef void       (*FcPatternDestroy_t)(void*);
      // 必须与安装的 FcFontSet 布局一致 (fontconfig.h:320):
      //   { int nfont; int sfont; FcPattern **fonts; }
      // 漏掉 sfont 会让 fonts 依赖对齐 padding 才碰巧落在 offset 8 —— 显式补齐。
      typedef struct { int nfont; int sfont; void **fonts; } FcFontSetProbe;
      typedef FcFontSetProbe* (*FcFontList_t)(void*, void*, void*);
      typedef int        (*FcPatternGetString_t)(void*, const char*, int, unsigned char**);
      // FcConfigAppFontAddDir(config, dir): 把目录字体直接注册进 config,
      // 不依赖 <dir> 扫描/缓存机制。作为 <dir> 扫描失败的兜底修复。
      typedef int        (*FcAppFontAddDir_t)(void*, const char*);
      typedef int        (*FcAppFontAddFile_t)(void*, const char*);
      // FcConfigGetConfigDirs(config): 返回 config 实际注册的 <dir> 列表
      // (FcStrList*)。空 => fonts.conf 没被真正解析 (DOCTYPE/DTD/编码)。
      typedef void*      (*FcConfigGetConfigDirs_t)(void*);
      typedef char*      (*FcStrListNext_t)(void*);
      // FcFontMatch(config, pattern, FcResult*) 返回【新的】匹配 pattern;
      // 注意: fontconfig 内部 assert(result) —— 第三参传 NULL 会直接 abort
      // (09-15 14:08 崩溃根因)。
      typedef void*      (*FcFontMatch_t)(void*, void*, int*);
      auto fc_init = (FcInit_t)dlsym(fc, "FcInit");
      auto fc_cur  = (FcConfigGetCurrent_t)dlsym(fc, "FcConfigGetCurrent");
      auto fc_file = (FcConfigGetFilename_t)dlsym(fc, "FcConfigGetFilename");
      auto fc_parse= (FcNameParse_t)dlsym(fc, "FcNameParse");
      auto fc_pdel = (FcPatternDestroy_t)dlsym(fc, "FcPatternDestroy");
      auto fc_list = (FcFontList_t)dlsym(fc, "FcFontList");
      auto fc_gs   = (FcPatternGetString_t)dlsym(fc, "FcPatternGetString");
      auto fc_match= (FcFontMatch_t)dlsym(fc, "FcFontMatch");
      auto fc_addir= (FcAppFontAddDir_t)dlsym(fc, "FcConfigAppFontAddDir");
      auto fc_adfile=(FcAppFontAddFile_t)dlsym(fc, "FcConfigAppFontAddFile");
      auto fc_dirs  = (FcConfigGetConfigDirs_t)dlsym(fc, "FcConfigGetConfigDirs");
      auto fc_next  = (FcStrListNext_t)dlsym(fc, "FcStrListNext");
      // 版本取证: FcGetVersion 确认实际加载的是哪个 fontconfig
      // (交叉编译的 2.13 与系统库可能同名共存)。
      typedef int (*FcGetVersion_t)(void);
      auto fc_ver = (FcGetVersion_t)dlsym(fc, "FcGetVersion");
      // 全新 config 三件套: Create/AddDir/SetCurrent, 彻底绕开文件解析。
      typedef void* (*FcConfigCreate_t)(void);
      typedef int  (*FcConfigSetCurrent_t)(void*);
      auto fc_ccreate = (FcConfigCreate_t)dlsym(fc, "FcConfigCreate");
      auto fc_setcur  = (FcConfigSetCurrent_t)dlsym(fc, "FcConfigSetCurrent");
      // 显式解析: FcConfigParseAndLoad(config, file, complain) —— complain=1
      // 时解析错误会打到 stderr (设备侧 firefox-stderr.log 可抓), 不再静默。
      typedef int (*FcConfigParseAndLoad_t)(void*, const char*, int);
      auto fc_pload = (FcConfigParseAndLoad_t)dlsym(fc, "FcConfigParseAndLoad");
      // 2.18: AddDir/AddFile 后需 FcConfigBuildFonts 才真正扫描入集。
      typedef int (*FcConfigBuildFonts_t)(void*);
      auto fc_build = (FcConfigBuildFonts_t)dlsym(fc, "FcConfigBuildFonts");
      if (fc_init && fc_cur && fc_file && fc_parse && fc_list && fc_gs) {
        fc_init();
        void *cfg = fc_cur();
        // url=NULL → 返回配置文件自身解析路径 (双参 API, 见上方 typedef 注释)
        const char *fn = cfg ? fc_file(cfg, nullptr) : nullptr;
        OH_LOG_INFO_JS("FONT-PROBE: config=%{public}s (expect %{public}s/fonts.conf)",
                       fn ? fn : "(null)", g_gre_path);
        if (cfg) {
          // freetype 探针句柄提升到 cfg 块级: 目录实列与 GetFonts 沙箱
          // 判定两处共用。
          typedef int (*FT_InitO_t)(void**);          // FT_Init_FreeType
          typedef int (*FT_NewFaceO_t)(void*, const char*, long, void**);
          void *ftlib = nullptr;
          FT_NewFaceO_t ft_new_probe = nullptr;
          {
            void *fth = dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_NOLOAD);
            if (!fth) fth = dlopen("libfreetype.so", RTLD_LAZY | RTLD_GLOBAL);
            if (fth) {
              ft_new_probe = (FT_NewFaceO_t)dlsym(fth, "FT_New_Face");
              auto ft_init2 = (FT_InitO_t)dlsym(fth, "FT_Init_FreeType");
              if (ft_init2) ft_init2(&ftlib);
            }
          }
          // (0a) config 实际注册的 <dir> 列表: 空说明 fonts.conf 未被真正
          // 解析 (DOCTYPE/DTD 失败会被 2.13 静默吞掉)。
          if (fc_dirs && fc_next) {
            void *it = fc_dirs(cfg);
            int nd = 0;
            if (it) {
              for (char *p; nd < 6 && (p = fc_next(it)) != nullptr; nd++)
                OH_LOG_INFO_JS("FONT-PROBE: config-dir[%{public}d] %{public}s", nd, p);
            }
            OH_LOG_INFO_JS("FONT-PROBE: config <dir> 数量 = %{public}d", nd);
          }
          if (fc_ver)
            OH_LOG_INFO_JS("FONT-PROBE: fontconfig 版本 = %{public}d", fc_ver());
          // 关键取证: 加载的到底是哪个 .so (HAP 自带 2.13 vs 系统 2.18)。
          // 版本 21802 已证实是系统 2.18.2 —— 它对 app 字体目录有白名单
          // 限制, AppFontAddDir 一律 rc=1。GTK 链接的是 libfontconfig.so.1,
          // 必须确保 dlopen 时选我们的库。
          {
            Dl_info di = {};
            if (dladdr((void*)fc_ver, &di) && di.dli_fname)
              OH_LOG_INFO_JS("FONT-PROBE: libfontconfig 路径 = %{public}s", di.dli_fname);
          }


          // (0) 决定性取证: 实列 <GRE>/fonts 目录内容 + 用 freetype 逐个
          // 解析 TTF。目录为空 => staging 失败; 目录有文件但 FT_New_Face
          // 失败 => TTF 损坏/so 不匹配; 两者都好但 FcFontList=0 =>
          // fontconfig 配置/缓存问题。三层探测一次日志读全。
          {
            char fdir[PATH_MAX];
            snprintf(fdir, sizeof(fdir), "%s/fonts", g_gre_path);
            DIR *d = opendir(fdir);
            if (!d) {
              OH_LOG_ERROR_JS("FONT-PROBE: opendir %{public}s 失败 —— 字体目录不存在!", fdir);
            } else {
              // freetype 探针: dlopen libfreetype (fontconfig 的 NEEDED, 已加载)
              void *ft = dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_NOLOAD);
              if (!ft) ft = dlopen("libfreetype.so", RTLD_LAZY | RTLD_GLOBAL);
              typedef int (*FT_Init_t)(void**);   // FT_Init_FreeType(FT_Library*)
              typedef int (*FT_NewFace_t)(void*, const char*, long, void**);
              FT_Init_t  ft_init = nullptr;
              FT_NewFace_t ft_new = nullptr;
              void *ftlib = nullptr;
              if (ft) {
                auto ft_sym = [&](const char *n) { return dlsym(ft, n); };
                ft_init = (FT_Init_t)ft_sym("FT_Init_FreeType");
                ft_new  = (FT_NewFace_t)ft_sym("FT_New_Face");
                if (ft_init) { ftlib = nullptr; ft_init(&ftlib); }
              }
              struct dirent *e;
              int nfiles = 0;
              while ((e = readdir(d)) != nullptr) {
                if (e->d_name[0] == '.') continue;
                char fp[PATH_MAX];
                snprintf(fp, sizeof(fp), "%s/%s", fdir, e->d_name);
                struct stat st;
                if (stat(fp, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                nfiles++;
                const char *ftres = "(no-ft)";
                if (ft_new) {
                  void *face = nullptr;
                  ftres = ft_new(ftlib, fp, 0, &face) == 0 ? "FT-OK"
                                                           : "FT-FAIL";
                  (void)face;
                }
                OH_LOG_INFO_JS("FONT-PROBE: font[%{public}d] %{public}s size=%{public}ld -> %{public}s",
                               nfiles, e->d_name, (long)st.st_size, ftres);
              }
              closedir(d);
              if (nfiles == 0)
                OH_LOG_ERROR_JS("FONT-PROBE: %{public}s 为空 —— rawfile staging 未拷到字体!", fdir);
              OH_LOG_INFO_JS("FONT-PROBE: %{public}s 共 %{public}d 个文件 (freetype=%{public}s)",
                             fdir, nfiles, ft_new ? "probed" : "unavailable");
            }
          }

          // (a) 总字体数: FcFontList(cfg, NULL) = 配置注册的全部字体。
          // 0 => fontconfig 一个字体都不认识 (fonts 目录为空 / <dir> 路径错 /
          // TTF 解析失败), chrome 文字必然空白。
          FcFontSetProbe *all = fc_list(cfg, nullptr, nullptr);
          // %d 前必须 %{public}: hilog 对无 %{public} 的格式串整体脱敏,
          // 上轮日志 "total fonts in config = <private>" 即此。
          OH_LOG_INFO_JS("FONT-PROBE: total fonts in config = %{public}d",
                         all ? all->nfont : -1);
          // 2.18 patch 对 NULL pattern 可能返回空集 (match 却正常) ——
          // 用带 pattern 的 FcFontList 复核真实字体表。
          if (all && all->nfont == 0 && fc_parse) {
            void *lp = fc_parse("HarmonyOS Sans");
            if (lp) {
              FcFontSetProbe *byfam = fc_list(cfg, lp, nullptr);
              OH_LOG_INFO_JS("FONT-PROBE: FcFontList(pattern='HarmonyOS Sans') -> %{public}d",
                             byfam ? byfam->nfont : -1);
              if (fc_pdel) fc_pdel(lp);
            }
          }
          // Gecko 全量枚举的真实调用 (gfxFcPlatformFontList::ReadAllSystemFonts):
          // FcConfigGetFonts(nullptr, FcSetSystem) + FcSetApplication。
          // 这两个集合才是 Gecko 字体表的来源 —— 直接探针它们。
          {
            typedef void* (*FcConfigGetFonts_t)(void*, int);
            auto fc_gfonts = (FcConfigGetFonts_t)dlsym(fc, "FcConfigGetFonts");
            if (fc_gfonts) {
              FcFontSetProbe *sys = (FcFontSetProbe*)fc_gfonts(nullptr, 0 /*FcSetSystem*/);
              FcFontSetProbe *app = (FcFontSetProbe*)fc_gfonts(nullptr, 1 /*FcSetApplication*/);
              OH_LOG_INFO_JS("FONT-PROBE: FcConfigGetFonts(System)=%{public}d (Application)=%{public}d",
                             sys ? sys->nfont : -1, app ? app->nfont : -1);
              // (0b) 沙箱读权限判定: fontconfig 返回 786 个字体, 但若 app
              // 进程 (SELinux untrusted_app) 打不开 /system/fonts/*.ttf,
              // Gecko FT_New_Face 全失败 → 字形空 → 文字全空白。
              // 直接用 freetype 解析系统字体验证。
              // (0c) Gecko 的 AddFontSetFamilies 用 access(F_OK|R_OK) 过滤
              // 字体 (gfxFcPlatformFontList.cpp:1504)。全量统计 786 个里
              // 有多少被沙箱挡掉 + 专测 HarmonyOS_Sans.ttf (拉丁文字本体)。
              if (sys && sys->nfont > 0) {
                int n_ok = 0, n_denied = 0;
                char denied1[128] = "";
                for (int i = 0; i < sys->nfont; i++) {
                  unsigned char *fp = nullptr;
                  if (fc_gs(sys->fonts[i], "file", 0, &fp) != 0 || !fp) continue;
                  if (access((const char*)fp, R_OK) == 0) n_ok++;
                  else {
                    n_denied++;
                    if (!denied1[0])
                      snprintf(denied1, sizeof(denied1), "%s", (const char*)fp);
                  }
                }
                OH_LOG_INFO_JS("FONT-PROBE: access() 统计: 可读=%{public}d 被拒=%{public}d (首个被拒=%{public}s)",
                               n_ok, n_denied, denied1[0] ? denied1 : "-");
                // 拉丁文字本体专测 (emoji 已证可读)。
                if (ft_new_probe) {
                  void *face = nullptr;
                  int ftr = ft_new_probe(ftlib, "/system/fonts/HarmonyOS_Sans.ttf", 0, &face);
                  OH_LOG_INFO_JS("FONT-PROBE: FT_New_Face(HarmonyOS_Sans.ttf) rc=%{public}d (%{public}s)",
                                 ftr, ftr == 0 ? "READABLE" : "SANDBOX-DENIED");
                  // (0d) 字形栅格化逐环探针: Gecko 每画一个字必经
                  // SetPixelSizes → GetCharIndex → LoadGlyph(RENDER)。
                  // 任一环 rc!=0 => 字形位图为空 => 全部文字空白, 而矢量
                  // 路径(框线/图标/背景)不受影响 —— 与设备观察完全一致。
                  if (ftr == 0 && face) {
                    void *fth = dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_NOLOAD);
                    if (!fth) fth = dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_GLOBAL);
                    typedef unsigned long (*FT_CharIdx_t)(void*, unsigned long);
                    typedef int (*FT_SetPx_t)(void*, unsigned int, unsigned int);
                    typedef int (*FT_LoadG_t)(void*, unsigned int, int);
                    auto f_cidx  = (FT_CharIdx_t)dlsym(fth, "FT_Get_Char_Index");
                    auto f_setpx = (FT_SetPx_t)dlsym(fth, "FT_Set_Pixel_Sizes");
                    auto f_loadg = (FT_LoadG_t)dlsym(fth, "FT_Load_Glyph");
                    long num_glyphs = *(long *)((char *)face + 8);  // FT_FaceRec.num_glyphs (偏移稳定)
                    unsigned long gi = f_cidx ? f_cidx(face, 'A') : 0;
                    int rpx = f_setpx ? f_setpx(face, 0, 16) : -99;
                    int rlg = f_loadg ? f_loadg(face, gi, 0x4 /*FT_LOAD_RENDER*/) : -99;
                    OH_LOG_INFO_JS("FONT-PROBE: glyph链 num_glyphs=%{public}ld idx('A')=%{public}lu SetPixel rc=%{public}d LoadGlyph(RENDER) rc=%{public}d (%{public}s)",
                                   num_glyphs, gi, rpx, rlg,
                                   rlg == 0 ? "RASTER-OK" : "RASTER-BROKEN");
                    // (0e) cairo-ft 全链路像素级探针: cairo 选字 → 画 'A' →
                    // 读像素。Gecko (Basic/Skia-cairo 路径) 每个字最终都走
                    // cairo_show_text 同款链路; 矢量填充不经过它, 故矢量
                    // 正常文字全空的症状与之吻合。
                    void *cairoh = dlopen("libcairo.so", RTLD_LAZY | RTLD_GLOBAL);
                    if (cairoh) {
                      typedef void *(*CrImg_t)(int, int, int);
                      typedef void *(*CrFtSel_t)(void *, void *);
                      typedef void (*CrMov_t)(void *, double, double);
                      typedef void (*CrShow_t)(void *, const char *);
                      typedef void (*CrSetSz_t)(void *, double);
                      typedef int (*CrGet_t)(int, int);
                      typedef int (*CrSrf_t)(void **, unsigned char **, int *, int *);
                      typedef void (*CrDst_t)(void *);
                      auto cr_img   = (CrImg_t)dlsym(cairoh, "cairo_image_surface_create");      // (fmt,w,h,sl?) 实为 (fmt,w,h)
                      auto cr_ftsel = (CrFtSel_t)dlsym(cairoh, "cairo_ft_font_face_create_for_ft_face");
                      auto cr_setsz = (CrSetSz_t)dlsym(cairoh, "cairo_set_font_size");
                      auto cr_mov   = (CrMov_t)dlsym(cairoh, "cairo_move_to");
                      auto cr_show  = (CrShow_t)dlsym(cairoh, "cairo_show_text");
                      auto cr_get   = (CrGet_t)dlsym(cairoh, "cairo_format_stride_for_width");
                      void *sf = cr_img ? cr_img(1, 64, 64) : nullptr;  // ARGB32=1
                      if (sf && face && cr_ftsel) {
                        void *fface = cr_ftsel(face, nullptr);
                        void *cr2 = nullptr;
                        typedef void *(*CrCreate_t)(void *);
                        auto cr_create = (CrCreate_t)dlsym(cairoh, "cairo_create");
                        cr2 = cr_create ? cr_create(sf) : nullptr;
                        if (cr2 && fface) {
                          typedef void (*CrSetRGB_t)(void*, double, double, double);
                          auto cr_setsrc = (CrSetRGB_t)dlsym(cairoh, "cairo_set_source_rgb");
                          typedef void (*CrSetFace_t)(void*, void*);
                          auto cr_sface = (CrSetFace_t)dlsym(cairoh, "cairo_set_font_face");
                          if (cr_setsrc) cr_setsrc(cr2, 0.0, 0.0, 0.0);
                          if (cr_sface) cr_sface(cr2, fface);
                          if (cr_setsz) cr_setsz(cr2, 24.0);
                          if (cr_mov) cr_mov(cr2, 4.0, 40.0);
                          if (cr_show) cr_show(cr2, "A");
                          int stride = cr_get ? cr_get(1, 64) : 256;
                          unsigned char *data = *(unsigned char **)((char *)sf + 8);  // cairo_surface_t 用户数据不透明; 改用 flush+map 不可行, 直接读 pixman 数据区偏移
                          (void)data; (void)stride;
                          // 更稳妥: 用 cairo_surface_write_to_png 不行(无文件系统副作用), 直接统计非零像素:
                          // cairo_image_surface_get_data
                          typedef unsigned char *(*CrData_t)(void*);
                          auto cr_data = (CrData_t)dlsym(cairoh, "cairo_image_surface_get_data");
                          int nonzero = 0;
                          if (cr_data) {
                            unsigned char *px = cr_data(sf);
                            // 注意: 黑色 rgb(0,0,0) 在 ARGB32 里是 0x00000000,
                            // 必须统计 alpha 字节 (+3), 统计整像素会假阴性!
                            if (px) for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) if (px[y*stride + x*4 + 3]) nonzero++;
                          }
                          typedef int (*CrStat_t)(void*);
                          auto cr_statf = (CrStat_t)dlsym(cairoh, "cairo_status");
                          int crst = cr_statf ? cr_statf(cr2) : -99;
                          OH_LOG_INFO_JS("FONT-PROBE: cairo-ft 全链路 nonzero_px=%{public}d (%{public}s) cr_status=%{public}d sf_status见前",
                                         nonzero, nonzero > 50 ? "CAIRO-TEXT-OK" : "CAIRO-TEXT-BLANK",
                                         crst);
                          // 附加: scaled_font 状态 + toy font 对照 (不依赖 FT face)
                          typedef void *(*CrGetSF_t)(void*);
                          auto cr_gsf = (CrGetSF_t)dlsym(cairoh, "cairo_get_scaled_font");
                          typedef int (*CrSfStat_t)(void*);
                          auto cr_gsfst = (CrSfStat_t)dlsym(cairoh, "cairo_scaled_font_status");
                          int sfst = (cr_gsf && cr_gsfst) ? cr_gsfst(cr_gsf(cr2)) : -99;
                          // toy font 对照: cairo_select_font_face("sans") 走内部默认后端
                          typedef void (*CrSelFace_t)(void*, const char*, int, int);
                          auto cr_selface = (CrSelFace_t)dlsym(cairoh, "cairo_select_font_face");
                          if (cr_selface) {
                            cr_selface(cr2, "sans", 0, 0);
                            if (cr_setsz) cr_setsz(cr2, 24.0);
                            if (cr_mov) cr_mov(cr2, 4.0, 60.0);
                            if (cr_show) cr_show(cr2, "B");
                            int nz2 = 0;
                            if (cr_data) {
                              unsigned char *px = cr_data(sf);
                              // 只统计 y>52 行 (toy 'B' 画在 60 基线附近)
                              if (px) for (int y = 52; y < 64; y++) for (int x = 0; x < 64; x++) if (px[y*stride + x*4 + 3]) nz2++;
                            }
                            OH_LOG_INFO_JS("FONT-PROBE: toy-font 'B' nz=%{public}d scaled_font_status=%{public}d", nz2, sfst);
                          }
                        } else {
                          OH_LOG_INFO_JS("FONT-PROBE: cairo create %{public}p fface %{public}p 失败", cr2, fface);
                        }
                        if (cr2) { auto cr_dst=(CrDst_t)dlsym(cairoh,"cairo_destroy"); if(cr_dst) cr_dst(cr2); }
                      }
                    }
                  }
                }
              }
            }
          }
          // (a2) 兜底注入: <dir> 扫描失败但字体文件本身有效 (FT-OK) 时,
          // 用 FcConfigAppFontAddDir 直接把 <GRE>/fonts 注册进 config ——
          // 不依赖 <dir> 扫描和缓存, 修复"文件在但 fontconfig 不认"。
          if (all && all->nfont == 0 && fc_addir) {
            char fdir2[PATH_MAX];
            snprintf(fdir2, sizeof(fdir2), "%s/fonts", g_gre_path);
            int ok = fc_addir(cfg, fdir2);
            FcFontSetProbe *after = fc_list(cfg, nullptr, nullptr);
            OH_LOG_INFO_JS("FONT-PROBE: AppFontAddDir(%{public}s) rc=%{public}d -> fonts %{public}d -> %{public}d",
                           fdir2, ok, all ? all->nfont : -1,
                           after ? after->nfont : -1);
            // fresh-config 探针已移除: fontconfig 2.18 的 AddFile 失败路径
            // 会 FcConfigDestroy 损坏指针 → SIGSEGV (cppcrash-21425,
            // get_meta/__libc_free/FcConfigDestroy)。match('HarmonyOS Sans')
            // 在默认 config 上本就成功 (FcResult=0), 无需 fresh config。
            // 改为安全验证: 直接在当前 config 上 match 系统 family。
            if (fc_parse && fc_match) {
              void *p3 = fc_parse("HarmonyOS Sans");
              if (p3) {
                int r3 = 100;
                void *m3 = fc_match(cfg, p3, &r3);
                unsigned char *f3 = nullptr;
                const char *w3 = "(?)";
                if (m3 && fc_gs(m3, "family", 0, &f3) == 0 && f3) w3 = (const char*)f3;
                OH_LOG_INFO_JS("FONT-PROBE: match('HarmonyOS Sans') -> %{public}s (FcResult=%{public}d)", w3, r3);
                if (m3 && fc_pdel && m3 != p3) fc_pdel(m3);
                if (fc_pdel) fc_pdel(p3);
              }
            }
            // AddDir 失败时逐文件 AddFile: 区分"目录枚举问题" vs
            // "单文件注册也被拒" (后者说明 config/fontconfig 本身异常)。
            if (after && after->nfont == 0 && fc_adfile) {
              DIR *d2 = opendir(fdir2);
              if (d2) {
                struct dirent *e2;
                int nadd = 0, nok = 0;
                while ((e2 = readdir(d2)) != nullptr) {
                  if (e2->d_name[0] == '.') continue;
                  char fp2[PATH_MAX];
                  snprintf(fp2, sizeof(fp2), "%s/%s", fdir2, e2->d_name);
                  struct stat st2;
                  if (stat(fp2, &st2) != 0 || !S_ISREG(st2.st_mode)) continue;
                  nadd++;
                  int rc2 = fc_adfile(cfg, fp2);
                  if (rc2) nok++;
                  OH_LOG_INFO_JS("FONT-PROBE: AddFile(%{public}s) rc=%{public}d", e2->d_name, rc2);
                }
                closedir(d2);
                FcFontSetProbe *after2 = fc_list(cfg, nullptr, nullptr);
                OH_LOG_INFO_JS("FONT-PROBE: AddFile 合计 %{public}d/%{public}d 成功 -> total=%{public}d",
                               nok, nadd, after2 ? after2->nfont : -1);
              }
            }
            // (a4) Gecko 文字空白的真根因修复: Gecko 用 FcFontList 枚举字体
            // (gfxFcPlatformFontList), 列表为 0 => 字体表空 => 全部文字空白。
            // 2.18 的 AddDir/AddFile 只入 config, 需 FcConfigBuildFonts 才
            // 扫描入集。在【当前】config 上构建 (fresh config 的 Destroy
            // 路径会崩, cppcrash-21425, 已移除), 必须在 XRE_main 之前。
            if (all && all->nfont == 0 && fc_build) {
              int bok = fc_build(cfg);
              FcFontSetProbe *after3 = fc_list(cfg, nullptr, nullptr);
              OH_LOG_INFO_JS("FONT-PROBE: BuildFonts(current) rc=%{public}d -> fonts %{public}d -> %{public}d",
                             bok, all->nfont, after3 ? after3->nfont : -1);
            }
          }
          if (all && all->nfont > 0) {
            char fams[512] = {0};
            int off = 0;
            for (int i = 0; i < all->nfont && off < 480; i++) {
              unsigned char *fam = nullptr;
              // 同上: FcPatternGetString 返回 0 表示成功。
              if (fc_gs(all->fonts[i], "family", 0, &fam) == 0 && fam) {
                int n = snprintf(fams + off, sizeof(fams) - off, "%s%s",
                                 off ? "," : "", (const char*)fam);
                if (n > 0) off += n;
              }
            }
            OH_LOG_INFO_JS("FONT-PROBE: families = %s", fams);
          }
          // (b) FcFontMatch: 别名解析的真实路径 (pango/Gecko 取字也走这里)。
          // 旧探针 FcFontList(cfg, "sans-serif") 只列"字面叫 sans-serif"的
          // 字体, 永远 EMPTY, 不能作为有无字体的判据 —— hilog 三个 EMPTY
          // 不能下结论, 补这条决定性探针。
          const char *queries[] = {"sans-serif", "monospace", "Cantarell"};
          int fc_result = 100;  // FcResultMatch; 必须非 NULL
          for (int q = 0; q < 3; q++) {
            void *pat = fc_parse(queries[q]);
            if (!pat) continue;
            const char *matched = "(notfound)";
            char filebuf[256] = "";
            if (fc_match) {
              // FcFontMatch 返回【新的】匹配结果 pattern (不写回原 pattern)。
              // 旧探针从原 pattern 读 family 永远读不到 —— 必须读返回值。
              fc_result = 100;
              void *mpat = fc_match(cfg, pat, &fc_result);
              unsigned char *fam = nullptr;
              // FcPatternGetString 返回 FcResult (0=FcResultMatch 成功)!
              // 旧代码 `fc_gs(...) && fam` 在成功时(返回0)反而判假。
              if (mpat && fc_gs(mpat, "family", 0, &fam) == 0 && fam)
                matched = (const char*)fam;
              // 决定性: 读 file 属性 —— 匹配到的真实 TTF 路径。
              unsigned char *fpath = nullptr;
              if (mpat && fc_gs(mpat, "file", 0, &fpath) == 0 && fpath) {
                snprintf(filebuf, sizeof(filebuf), "%s", (const char*)fpath);
              }
              // mpat 由调用者释放 (FcPatternDestroy); 原 pattern 也释放。
              if (mpat && fc_pdel && mpat != pat) fc_pdel(mpat);
            }
            // %{public} 补齐: family 名含 ASCII 也会被脱敏规则吞掉。
            OH_LOG_INFO_JS("FONT-PROBE: match('%{public}s') -> %{public}s file=%{public}s (FcResult=%{public}d)",
                           queries[q], matched,
                           filebuf[0] ? filebuf : "(no-file)", fc_result);
            if (fc_pdel) fc_pdel(pat);
          }
        }
      } else {
        OH_LOG_WARN_JS("FONT-PROBE: fontconfig symbols missing");
      }
    } else {
      OH_LOG_WARN_JS("FONT-PROBE: libfontconfig.so 未加载");
    }
  }

  // 2. dlopen libxul.so + 获取 Bootstrap (GTK 已就绪,静态初始化器不会死锁)
  if (!g_bootstrap) {
    if (!AcquireBootstrap()) {
      OH_LOG_ERROR_JS("AcquireBootstrap 失败, XRE_main 无法启动");
      atomic_store(&g_gecko_thread_running, false);
      return nullptr;
    }
  }

  // 2.5 把 XComponent 真实尺寸推送给 GDK,使 native window 的 buffer geometry
  //     与真实 surface 一致 (screen/monitor 已在 screen init 时从
  //     FFX_OHOS_INITIAL_SIZE 取得启动窗口尺寸, 这里再做一次幂等对齐)。
  if (g_gdk_notify_resize && g_ohos_display && g_initial_w > 0 && g_initial_h > 0) {
    g_gdk_notify_resize(g_ohos_display, g_initial_w, g_initial_h);
    OH_LOG_INFO_JS("初始尺寸已推送 GDK: %{public}dx%{public}d", g_initial_w, g_initial_h);
  }

  // 初始化 Gecko 参数 (堆分配)
  InitGeckoArgs();

  // 设置 Gecko 诊断环境变量
  // 扩展日志模块: 暴露 compositor / GPU / WebRender / Widget / 子进程启动,
  // 以定位黑屏根因 (compositor 是否初始化、是否在父进程内软件渲染、哪些子进程 127).
  setenv("MOZ_LOG",
         "nsAppRunner:5,Toolkit:5,gfx:5,wr:5,Compositor:5,GPU:5,Widget:5,"
         "KeyboardHandler:5,"
         "gfxConfig:5,gl:5,gfxPlatform:5,"
         "IPCLaunch:5,Process:5,GPUProcess:5,TaskController:5,RenderThread:5,"
         "fontlist:5,gfxfcfontlist:5,nsDocShell:5,nsWebNav:5,URILoader:5,"
         "DocLoader:5,CommandHandler:5,StartupCache:5,ConsoleAPI:5,"
         "mozJSModuleLoader:5,"
         "MediaDecoder:5,MediaFormatReader:5,PDMFactory:5,MediaSource:5,"
         "MediaDemuxer:5,DecoderDoctor:5,VideoSink:5,AudioSink:5",
         1);
  setenv("DISPLAY", ":0", 1);
  setenv("XDG_RUNTIME_DIR", "/data/storage/el2/base/haps/entry/cache", 1);
  setenv("XDG_SESSION_TYPE", "wayland", 1);

  // e10s (多进程) 通过环境变量 MOZ_FORCE_DISABLE_E10S=1 关闭 (见下方 env 块).
  // 早期误以为 "e10s 关闭会令 XRE_main 崩溃", 实为 -profile 参数所致 (已移除).
  // 这里走 profiles.ini 标准机制选取 profile: 默认固定目录 ffx-profile 跨启动
  // 持久化 (热启动提速; NO_PROFILE_PERSIST 标记可回退每次全新目录行为),
  // 同时保证我们写入的 prefs.js 被加载.
  // e10s 关闭 + 全部子进程禁用后, 内容在父进程内加载, compositor 父进程软件渲染
  // (swgl) 出帧 -> WindowSurfaceOHOS::Commit 执行 -> impl->surface 被创建 -> 黑屏可解.

  // HOME 目录 — 此移植版 Gecko 的 profile 根是 $HOME 本身 (设备实证: 它在
  // cache 根自建 9tlivtam.default 并读写 $HOME/profiles.ini), 而
  // .mozilla/firefox/profiles.ini 从未被读取 — 之前全部 prefs 因此失效。
  setenv("HOME", "/data/storage/el2/base/haps/entry/cache", 1);
  const char *ff_root = "/data/storage/el2/base/haps/entry/cache";

  // profile 持久化 (响应速率优化): 默认使用固定目录 ffx-profile 跨启动复用 ——
  // cache2/ (HTTP 磁盘缓存)、startup cache、places/cookies/站点权限等随 profile
  // 保留, 二次及以后启动的页面加载显著变快。user.js 由本函数每次启动重写
  // (移植强制项, 见下方); prefs.js 交由 Gecko 维护, 用户 about:config 修改
  // 因此可以跨重启持久 (BUG-158-49)。
  // cache 根放 NO_PROFILE_PERSIST 标记文件可回退旧"每次启动全新目录"行为
  // (与 FORCE_SWGL 同款开关, 用于真机回归对比 / 排障)。
  char profile_dir[PATH_MAX];
  {
    char no_persist_flag[PATH_MAX];
    snprintf(no_persist_flag, sizeof(no_persist_flag),
             "%s/NO_PROFILE_PERSIST", ff_root);
    if (access(no_persist_flag, F_OK) == 0) {
      snprintf(profile_dir, sizeof(profile_dir), "%s/ffx-%ld", ff_root,
               (long)time(nullptr));
      fprintf(stderr, "[ffx_bridge] NO_PROFILE_PERSIST flag present -> fresh "
                      "profile dir per launch\n");
    } else {
      snprintf(profile_dir, sizeof(profile_dir), "%s/ffx-profile", ff_root);
    }
  }
  mkdir(profile_dir, 0755);

  // 写 profiles.ini 到 $HOME 根 (Gecko 实际读取位置)。dedicated-profiles
  // (FF67+) 优先按 [Install<哈希>] 节选 profile, 哈希由 GRE 路径决定;
  // 先从设备上已存在的 ini 提取该哈希复用, 提不到再用本机观察值。
  char ini_path[PATH_MAX];
  snprintf(ini_path, sizeof(ini_path), "%s/profiles.ini", ff_root);
  char inst_hash[64] = "39555FB231D3859C";  // 本机观察值 (GRE 路径固定)
  FILE *old_ini = fopen(ini_path, "r");
  if (old_ini) {
    char line[256];
    while (fgets(line, sizeof(line), old_ini)) {
      if (strncmp(line, "[Install", 8) == 0) {
        char *e = strchr(line + 8, ']');
        if (e && (size_t)(e - line - 8) < sizeof(inst_hash)) {
          memcpy(inst_hash, line + 8, (size_t)(e - line - 8));
          inst_hash[e - line - 8] = '\0';
        }
        break;
      }
    }
    fclose(old_ini);
  }
  FILE *ini = fopen(ini_path, "w");
  if (ini) {
    fprintf(ini, "[General]\n");
    fprintf(ini, "Version=2\n");
    // StartWithLastProfile=1 必须为真: 为 0 时 Gecko 忽略 Profile0 自建
    // 随机 profile, 我们写入该 profile 的全部 prefs 从未生效。
    fprintf(ini, "StartWithLastProfile=1\n\n");
    fprintf(ini, "[Install%s]\n", inst_hash);
    fprintf(ini, "Default=%s\n", profile_dir + strlen(ff_root) + 1);
    fprintf(ini, "Locked=1\n\n");
    fprintf(ini, "[Profile0]\n");
    fprintf(ini, "Name=ffx\n");
    fprintf(ini, "IsRelative=1\n");
    fprintf(ini, "Path=%s\n", profile_dir + strlen(ff_root) + 1);
    fprintf(ini, "Default=1\n");
    fclose(ini);
    OH_LOG_INFO_JS("profiles.ini 已创建: %{public}s (Install%{public}s -> %{public}s)",
                   ini_path, inst_hash, profile_dir + strlen(ff_root) + 1);
  }

  // BUG-158-49: 移植强制 prefs 写入 user.js, 不再全量重写 prefs.js。
  // Gecko 在每次启动时读取 user.js 并把其中的值应用到 user 分支, 且从不
  // 写回 user.js; prefs.js 则完全由 Gecko 维护。此前用 fopen("w") 重写
  // prefs.js, 每次启动都会抹掉用户 about:config 修改 (warnOnClose 等重启
  // 即回默认, 2026-12-07 真机实证), 违背“修改-重启-生效”闭环。
  // 注意: user.js 中的键会在每次启动覆盖同名用户值 —— 这些是移植运行
  // 约束项 (子进程/渲染/隐私通知旁路), 属预期行为; 其余用户 prefs 持久。
  char prefs_path[PATH_MAX];
  snprintf(prefs_path, sizeof(prefs_path), "%s/user.js", profile_dir);
  FILE *prefs = fopen(prefs_path, "w");
  if (prefs) {
    fprintf(prefs, "// OpenHarmony prefs (port-forced; loaded every start)\n");
    fprintf(prefs, "user_pref(\"browser.tabs.remote.autostart\", false);\n");
    fprintf(prefs, "user_pref(\"browser.tabs.remote.autostart.2\", false);\n");
    fprintf(prefs, "user_pref(\"dom.ipc.processCount\", 0);\n");
    fprintf(prefs, "user_pref(\"layers.gpu-process.enabled\", false);\n");
    fprintf(prefs, "user_pref(\"layers.gpu-process.max_restarts\", 0);\n");
    // BUG-146-19 (纯 GPU 阶段 1): 切换到硬件 WebRender (EGL/GLES, 设备 Mali-G610).
    // 原"强制软件"是 GL 不可用时期修黑屏的配套; 现 gfx 层启用 EGL provider
    // (ohos-gfx-egl.patch), compositor surface = 应用 XComponent (OHNativeWindow),
    // RenderCompositorEGL 逐帧 eglSwapBuffers 直提. 若 EGL 在真机初始化失败,
    // 握手 (FFX_OHOS_GL_ACTIVE) 不会置位, 自动回退 CPU 路径 (GDK blit) — 双保险.
    // OpenHarmony 无法 spawn 子进程, GPU 进程仍必须关闭, 渲染在父进程内进行.
    fprintf(prefs, "user_pref(\"gfx.webrender.software\", false);\n");
    fprintf(prefs, "user_pref(\"gfx.webrender.all\", true);\n");
    fprintf(prefs, "user_pref(\"gfx.webrender.enabled\", true);\n");
    fprintf(prefs, "user_pref(\"gfx.egl.prefer-gles\", true);\n");
    // BUG-146-19 回归开关: 在 <cache>/FORCE_SWGL 放一个标记文件即可强制
    // 软件 WebRender (SWGL + GDK CPU blit 呈现), 用于验证 GL 初始化失败时
    // 的自动回退路径不回归 (双保险的人工触发入口)。
    {
      char swgl_flag[PATH_MAX];
      snprintf(swgl_flag, sizeof(swgl_flag), "%s/FORCE_SWGL", ff_root);
      if (access(swgl_flag, F_OK) == 0) {
        fprintf(stderr, "[ffx_bridge] FORCE_SWGL flag present -> software WebRender\n");
        fprintf(prefs, "user_pref(\"gfx.webrender.software\", true);\n");
        fprintf(prefs, "user_pref(\"gfx.webrender.compositor\", false);\n");
      }
    }
    // 关闭 socket 进程 (FF140 默认开启, OHOS 无法 exec 子进程 -> status 127).
    fprintf(prefs, "user_pref(\"network.process.enabled\", false);\n");
    // 禁用 FF140 自动翻译弹窗: 每次加载外文页面都弹出, 干扰触屏交互验证。
    fprintf(prefs, "user_pref(\"browser.translations.automaticallyPopup\", false);\n");
    // BUG-158-51: 下载必须落系统目录。OHOS 应用沙箱的挂载命名空间里没有
    // /storage/media (实测 /proc/<pid>/root/storage/media 不存在), 系统
    // 目录只能经 picker URI 授权写入。关闭“直接使用下载目录”后, Gecko
    // 走 nsIFilePicker(modeSave) → ArkTS DocumentViewPicker
    // (DocumentPickerMode.DOWNLOAD, 默认系统 Download) → 暂存文件拷出。
    fprintf(prefs, "user_pref(\"browser.download.useDownloadDir\", false);\n");
    // WebExtensions 默认也跑在独立子进程 ("type extension"), OHOS 无法 exec ->
    // 疯狂 127 重试风暴 (childID 一直涨到上百), 卡死主线程导致 compositor 永不绘制.
    // 强制扩展在父进程内运行.
    fprintf(prefs, "user_pref(\"extensions.webextensions.remote\", false);\n");
    fprintf(prefs, "user_pref(\"dom.ipc.processCount.web\", 0);\n");
    // BUG-146-19: 启用 WebRender compositor (EGL 路径: RenderCompositorEGL
    // 对 XComponent 的 EGL surface 逐帧 eglSwapBuffers 直提).
    // WebGL 在 v1 仍保持关闭 (独立代码路径, OOP 依赖未引入).
    fprintf(prefs, "user_pref(\"gfx.webrender.compositor\", true);\n");
    fprintf(prefs, "user_pref(\"webgl.disabled\", true);\n");
    fprintf(prefs, "user_pref(\"media.rdd-process.enabled\", false);\n");
    fprintf(prefs, "user_pref(\"media.rdd-process.max_restarts\", 0);\n");
    fprintf(prefs, "user_pref(\"toolkit.telemetry.enabled\", false);\n");
    fprintf(prefs, "user_pref(\"datareporting.healthreport.uploadEnabled\", false);\n");
    // BUG-046: 每次启动都弹 "Firefox Privacy Notice" 标签页。根因: 本模板
    // 每次启动全量重写 prefs.js, Gecko 持久化的政策接受状态
    // (dataSubmissionPolicyNotifiedTime/AcceptedVersion) 被抹掉, 下次启动
    // TelemetryReportingPolicy 又视为未通知 → 打开 firstRunURL 隐私页。
    // bypassNotification 是嵌入方的正式开关, 跳过通知 UI (含隐私页)。
    fprintf(prefs, "user_pref(\"datareporting.policy.dataSubmissionEnabled\", false);\n");
    fprintf(prefs, "user_pref(\"datareporting.policy.dataSubmissionPolicyBypassNotification\", true);\n");
    // 内容沙箱在 OHOS 应用域无法开启: 沙箱对象是 e10s 内容子进程, 而 OHOS
    // 应用域无法 spawn 子进程 (e10s/GPU/socket 进程均强关, 见上方 prefs),
    // 且启动探测 hasUserNamespaces=false (无特权 user namespace)。Firefox
    // 因此在首窗就绪时挂 "安全特性保护降级" 警告条 (SandboxUtils
    // .maybeWarnAboutMissingUserNamespaces)。此 pref 即警告条
    // "Don't show again" 按钮的正式开关, 默认关闭该提示 (OHOS 系统层
    // per-app 沙箱已提供等效隔离, 见 README 已知缺陷与取舍)。
    fprintf(prefs, "user_pref(\"security.sandbox.warn_unprivileged_namespaces\", false);\n");
    fprintf(prefs, "user_pref(\"app.update.enabled\", false);\n");
    fprintf(prefs, "user_pref(\"browser.shell.checkDefaultBrowser\", false);\n");
    fprintf(prefs, "user_pref(\"browser.rights.3.shown\", true);\n");
    fprintf(prefs, "user_pref(\"browser.startup.page\", 1);\n");  // 1=启动加载 homepage (3=恢复会话, 0=空白页)
    // BUG-158-52: 默认 UI 语言改为 zh-CN（内置 AMO 签名 zh-CN 语言包）。
    // requested 不写入强制 user.js，否则用户切 en-US 每次启动都会被覆盖；
    // 改为首次运行播种到 prefs.js（ffx_seed_default_locale），之后用户
    // 在 about:config 的修改随 prefs.js 持久化（BUG-158-49）。
    // matchOS=false 保留：确保 requested 生效，不随系统协商漂移。
    fprintf(prefs, "user_pref(\"intl.locale.matchOS\", false);\n");
    // homepage 初始不写 (about:blank 会与补写行重复), 由 GeckoMainThread
    // 在 XRE_main 前统一补写 startup.page=3 + g_startup_url。
    fprintf(prefs, "user_pref(\"browser.uitour.enabled\", false);\n");
    // chrome JS 诊断: browser.js 早期异常会让 homepage 导航与界面文字
    // (Fluent 本地化) 同时失效 —— 把 JS 错误刷到 stderr 抓现场。
    fprintf(prefs, "user_pref(\"javascript.options.showInConsole\", true);\n");
    fprintf(prefs, "user_pref(\"browser.dom.window.dump.enabled\", true);\n");
    // 默认字体: fontconfig alias 在 OHOS 2.18 上不生效 (<dir>/<alias> 解析
    // 被静默跳过), 但直接 match('HarmonyOS Sans') 可识别 (探针已证实)。
    // Gecko 从 prefs 拿字体族名再交 fontconfig match —— 绕过 alias 层。
    fprintf(prefs, "user_pref(\"font.name.sans-serif.zh-CN\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.sans-serif.x-unicode\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.sans-serif.x-western\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.serif.zh-CN\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.serif.x-unicode\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.serif.x-western\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.monospace.zh-CN\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.monospace.x-unicode\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name.monospace.x-western\", \"HarmonyOS Sans\");\n");
    fprintf(prefs, "user_pref(\"font.name-list.sans-serif\", \"HarmonyOS Sans, HMOS Color Emoji\");\n");
    fprintf(prefs, "user_pref(\"font.name-list.serif\", \"HarmonyOS Sans, HMOS Color Emoji\");\n");
    fprintf(prefs, "user_pref(\"font.size.system.font-scale\", 100);\n");
    // -url 命令行参数在本环境会被丢弃 (URILoader 只见 chrome:// 与
    // about:blank)。homepage 在 GeckoMainThread 启动前补写 (见下),
    // 此处不写: g_startup_url 此刻可能尚未由 ArkTS 传入。
    // BUG-146-19: 这两条原是软件渲染配套 (禁硬件加速), 与上方的硬件 WR
    // 配置矛盾 (prefs.js 后写覆盖先写, 原有效值 = 禁用). 现统一为启用.
    fprintf(prefs, "user_pref(\"gfx.webrender.all\", true);\n");
    fprintf(prefs, "user_pref(\"layers.acceleration.disabled\", false);\n");
    if (atomic_load(&g_phone_mode)) {
      float dpr = atomic_load(&g_phone_dpr_milli) / 1000.0f;
      fprintf(prefs, "user_pref(\"toolkit.legacyUserProfileCustomizations.stylesheets\", true);\n");
      fprintf(prefs, "user_pref(\"general.useragent.override\", \"Mozilla/5.0 (Android 14; Mobile; rv:158.0) Gecko/158.0 Firefox/158.0\");\n");
      fprintf(prefs, "user_pref(\"dom.meta-viewport.enabled\", true);\n");
      fprintf(prefs, "user_pref(\"layout.css.devPixelsPerPx\", \"%.2f\");\n", dpr);
      fprintf(prefs, "user_pref(\"browser.uidensity\", 2);\n");
      fprintf(prefs, "user_pref(\"browser.touchmode.auto\", true);\n");
    } else {
      fprintf(prefs, "user_pref(\"toolkit.legacyUserProfileCustomizations.stylesheets\", false);\n");
    }
    fclose(prefs);
    OH_LOG_INFO_JS("user.js 已创建: %{public}s (phone=%{public}d)",
                   prefs_path, atomic_load(&g_phone_mode) ? 1 : 0);
  }

  // 手机形态: 写入 userChrome.css 隐藏桌面 Firefox 自带的标签栏/地址栏/菜单栏,
  // 由 ArkTS 绘制 Android 风格移动端工具栏; 桌面形态写空文件避免残留隐藏。
  if (profile_dir[0]) {
    char chrome_dir[PATH_MAX];
    snprintf(chrome_dir, sizeof(chrome_dir), "%s/chrome", profile_dir);
    mkdir(chrome_dir, 0755);
    char css_path[PATH_MAX];
    snprintf(css_path, sizeof(css_path), "%s/userChrome.css", chrome_dir);
    FILE *css = fopen(css_path, "w");
    if (css) {
      if (atomic_load(&g_phone_mode)) {
        fprintf(css,
                "/* OpenHarmony phone mode: hide desktop Firefox chrome */\n"
                "#navigator-toolbox, #titlebar, #TabsToolbar, #nav-bar, "
                "#PersonalToolbar, #toolbar-menubar, #browser-bottombox, "
                "#sidebar-box, #sidebar-splitter, #statuspanel, "
                "#statuspanel-label { display: none !important; "
                "visibility: collapse !important; }\n"
                "#browser { margin: 0 !important; padding: 0 !important; }\n");
      } else {
        fprintf(css, "/* OpenHarmony desktop mode: no chrome overrides */\n");
      }
      fclose(css);
      OH_LOG_INFO_JS("userChrome.css 已写: %{public}s (phone=%{public}d)",
                     css_path, atomic_load(&g_phone_mode) ? 1 : 0);
    }
  }

  // BUG-158-52: 默认 UI 语言 zh-CN（一次性播种，可被用户改为 en-US 并持久化）
  if (profile_dir[0]) {
    ffx_seed_default_locale(profile_dir);
  }

  // 窗口尺寸对齐 (菜单/触摸整体左偏修复): Firefox 首启无 xulstore.json 时按
  // 可用屏 90% 算默认窗口 (1024x533 x 0.9 => 921x479) 并持久化; 之后 GDK OHOS
  // 后端把 toplevel clamp 成 surface 全尺寸, blit 又把 921 布局拉伸到 1024
  // 显示 —— Gecko 布局空间与显示空间差 1.112 倍, 触摸命中与弹窗锚点全部偏移
  // (点 ≡ 要点 (896,98) 才中, 菜单弹在屏幕左上角)。每次启动前用真实 surface
  // 尺寸重写 xulstore.json, 让布局空间 1:1 对齐显示空间。
  if (g_initial_w > 0 && g_initial_h > 0 && profile_dir[0]) {
    char xulstore_path[PATH_MAX];
    snprintf(xulstore_path, sizeof(xulstore_path), "%s/xulstore.json",
             profile_dir);
    FILE *xs = fopen(xulstore_path, "w");
    if (xs) {
      fprintf(xs,
              "{\"chrome://browser/content/browser.xhtml\":{\"main-window\":"
              "{\"screenX\":\"0\",\"screenY\":\"0\",\"width\":\"%d\","
              "\"height\":\"%d\",\"sizemode\":\"normal\"}}}",
              g_initial_w, g_initial_h);
      fclose(xs);
      OH_LOG_INFO_JS("xulstore.json 已写: %{public}dx%{public}d", g_initial_w,
                     g_initial_h);
    }
  }

  // Gecko 的 SetupLibxul 检查 GRE 目录下是否存在 libxul.so 等库文件,
  // 不存在则报 "installation seems incomplete" 并 crash。
  // 创建从 GRE 目录到 libs 目录的符号链接,让 Gecko 能找到这些文件。
  if (g_gre_path[0]) {
    // 解析 libxul.so 在设备上的真实目录 (HAP 安装路径因设备而异, 直接猜测
    // /data/storage/el1/bundle/libs/arm64-v8a 会得到悬空符号链接 ->
    // buildid_reader "No such file" 且组件注册可能失败). 通过 dladdr 取已 dlopen
    // 的 libxul.so 真实路径, 其所在目录即全部 .so 所在目录.
    char libs_dir[PATH_MAX] = {0};
    {
      Dl_info info;
      void *sym = dlsym(g_libxul_handle, "XRE_GetBootstrap");
      // 运行时导航 glue (libxul 内的 FFXBridgeGlue.cpp)
      g_firefox_load_uri =
          (ffx_load_uri_fn)dlsym(g_libxul_handle, "FirefoxOHOSLoadURI");
      g_firefox_open_new_tab =
          (ffx_open_new_tab_fn)dlsym(g_libxul_handle,
                                     "FirefoxOHOSOpenURIInNewTab");
      g_firefox_get_nav_state =
          (ffx_get_nav_state_fn)dlsym(g_libxul_handle, "FirefoxOHOSGetNavState");
      g_firefox_init_nav =
          (ffx_init_nav_fn)dlsym(g_libxul_handle, "FirefoxOHOSInitNav");
      g_firefox_go_back =
          (ffx_nav_action_fn)dlsym(g_libxul_handle, "FirefoxOHOSGoBack");
      g_firefox_go_forward =
          (ffx_nav_action_fn)dlsym(g_libxul_handle, "FirefoxOHOSGoForward");
      g_firefox_reload =
          (ffx_nav_action_fn)dlsym(g_libxul_handle, "FirefoxOHOSReload");
      g_firefox_stop =
          (ffx_nav_action_fn)dlsym(g_libxul_handle, "FirefoxOHOSStop");
      g_firefox_get_title =
          (ffx_get_title_fn)dlsym(g_libxul_handle, "FirefoxOHOSGetTitle");
      g_firefox_get_phone_ui_state = (ffx_get_phone_ui_state_fn)dlsym(
          g_libxul_handle, "FirefoxOHOSGetPhoneUiState");
      g_firefox_set_zoom =
          (ffx_set_zoom_fn)dlsym(g_libxul_handle, "FirefoxOHOSSetZoom");
      g_firefox_run_chrome_command = (ffx_run_chrome_command_fn)dlsym(
          g_libxul_handle, "FirefoxOHOSRunChromeCommand");
      /* 多 Surface 阶段 9: per-window 标题回调（libxul glue, 须在 dlopen
       * libxul 之后解析；InitGTKBeforeXUL 阶段 libxul 尚未加载）。 */
      g_ffx_set_title_cb = (ffx_set_title_cb_fn)
          dlsym(g_libxul_handle, "FirefoxOHOSSetTitleCallback");
      if (g_ffx_set_title_cb) {
        g_ffx_set_title_cb(OnWindowTitleChanged);
      } else {
        OH_LOG_WARN_JS("FirefoxOHOSSetTitleCallback 未找到 — 标题栏保持默认");
      }
      /* 多 Surface 阶段 11: 浏览器全屏回调（libxul glue）。 */
      g_ffx_set_fullscreen_cb = (ffx_set_fullscreen_cb_fn)
          dlsym(g_libxul_handle, "FirefoxOHOSSetFullscreenCallback");
      if (g_ffx_set_fullscreen_cb) {
        g_ffx_set_fullscreen_cb(OnWindowFullscreenChanged);
      } else {
        OH_LOG_WARN_JS("FirefoxOHOSSetFullscreenCallback 未找到 — F11 不改变窗口");
      }
      // BUG-158-28: FilePicker 发射器注入 (TSF 由 setFilePickerHandler 建立)
      {
        typedef void (*ffx_fp_set_emitter_fn)(void (*)(const char *));
        void *fpSym =
            dlsym(g_libxul_handle, "FirefoxOHOSFilePickerSetEmitter");
        if (fpSym) {
          ((ffx_fp_set_emitter_fn)fpSym)(bridge_fp_emit);
        }
      }
      if (sym && dladdr(sym, &info) && info.dli_fname && info.dli_fname[0]) {
        strncpy(libs_dir, info.dli_fname, sizeof(libs_dir) - 1);
        char *slash = strrchr(libs_dir, '/');
        if (slash) *slash = '\0';
      }
    }
    if (libs_dir[0] == '\0') {
      // 兜底: 沿用之前的猜测路径（按目标架构区分 ABI 目录）
#if defined(__aarch64__)
      snprintf(libs_dir, sizeof(libs_dir),
               "/data/storage/el1/bundle/libs/arm64-v8a");
#elif defined(__x86_64__)
      snprintf(libs_dir, sizeof(libs_dir),
               "/data/storage/el1/bundle/libs/x86_64");
#else
      snprintf(libs_dir, sizeof(libs_dir),
               "/data/storage/el1/bundle/libs/arm64-v8a");
#endif
    }
    OH_LOG_INFO_JS("GRE 符号链接源目录: %{public}s", libs_dir);

    const char *libs[] = {
      "libxul.so", "libnspr4.so", "libplc4.so", "libplds4.so",
      "libmozsandbox.so", "libgkcodecs.so", "liblgpllibs.so",
      "libnssutil3.so", "libnss3.so", "libsmime3.so", "libmozsqlite3.so",
      "libssl3.so", "libmozgtk.so", "libfreebl3.so", "libsoftokn3.so",
      "libmozavcodec.so", "libmozavutil.so", nullptr
    };
    for (int i = 0; libs[i]; i++) {
      char src[PATH_MAX], dst[PATH_MAX];
      snprintf(src, sizeof(src), "%s/%s", libs_dir, libs[i]);
      snprintf(dst, sizeof(dst), "%s/%s", g_gre_path, libs[i]);
      // 仅当目标文件确实存在时才建链, 避免悬空符号链接.
      if (access(src, F_OK) == 0)
        symlink(src, dst);  // 创建符号链接 (如果已存在则忽略)
      else
        OH_LOG_WARN_JS("GRE 符号链接源缺失 (跳过): %{public}s", src);
    }
    OH_LOG_INFO_JS("GRE 目录符号链接已创建 (libxul.so 等)");
  }

  // fontconfig 配置 (FONTCONFIG_FILE) 已在 set_gre_path (EntryAbility.onCreate)
  // 阶段设置 — 必须早于 gtk_init, pango 初始化时才读得到, 此处不再重复。
  // 禁用所有子进程沙箱 (OpenHarmony 无法 spawn firefox 二进制)
  //
  // 关键修复 (黑屏根因): 必须强制关闭 e10s (多进程). OpenHarmony 无法 fork/exec
  // firefox 二进制, 任何子进程 (ContentParent / 扩展 / GPU / RDD / socket) 都会
  // 以 status 127 退出. 而现代 Firefox 连同 about:home 起始页在内的所有 Web 内容
  // 都在 content 子进程中加载 —— 子进程全灭 -> compositor 永远无内容可绘制 ->
  // WindowSurfaceOHOS::Commit 从不执行 -> impl->surface 恒为 NULL -> 黑屏.
  // 关闭 e10s 后, 内容在父进程内加载, compositor 父进程渲染出帧 -> 黑屏解决.
  //
  // 实现方式: 用环境变量 MOZ_FORCE_DISABLE_E10S=1 (而非 -profile 参数!).
  // 早期 "e10s 关闭就崩" 的误判其实是由 -profile 参数引起的 (XRE_main 解析 argv
  // 时迭代堆上字符串数组踩野指针 SIGSEGV @ libxul 0x6049ebc). 干净对比:
  //   带 -profile -> 必崩; 不带 -profile -> 不崩 (与 e10s 开关无关).
  // 因此这里只用环境变量关 e10s, 绝不传 -profile (profile 走 profiles.ini 机制).
  setenv("MOZ_FORCE_DISABLE_E10S", "1", 1);
  setenv("MOZ_DISABLE_CONTENT_SANDBOX", "1", 1);
  setenv("MOZ_DISABLE_GPU_SANDBOX", "1", 1);
  setenv("MOZ_DISABLE_NPAPI_SANDBOX", "1", 1);
  setenv("MOZ_DISABLE_RDD_SANDBOX", "1", 1);
  setenv("MOZ_DISABLE_UTILITY_SANDBOX", "1", 1);
  setenv("MOZ_GPU_PROCESS_DISABLE", "1", 1);
  setenv("MOZ_RDD_PROCESS_DISABLE", "1", 1);
  setenv("MOZ_UTILITY_PROCESS_DISABLE", "1", 1);
  // BUG-146-19: 旧"强制软件渲染"时代遗留的 MOZ_ACCELERATED=0 /
  // MOZ_WEBRENDER=1 已移除 — 前者直接压掉硬件加速 (与 prefs 的
  // layers.acceleration.disabled=false 冲突, env 优先), 后者冗余。
  // 硬件 WR (EGL/GLES) 现由 gfx 补丁 + prefs 正常路径启用。
  // 重定向 Gecko stderr 到文件 (Gecko 的错误信息走 stderr)
  // BUG-158-47 (2026-11-13): 日志抓取通道 —
  //   1) app 私有沙箱 (hmdfs 每应用卷): freopen 可靠; 本机 `hdc shell cat`
  //      可直接读取该文件 (实测), hdc file recv 不可用;
  //   2) /data/local/tmp: 权限框架拦截 app 写入 (目录 777 也无效,
  //      freopen 静默失败, fd2 仍指向 pipe)。
  //   → 文件留在沙箱, 另起后台线程 tail 文件, 把新增关键行经 hilog 转发
  //     (前缀 [ffxlog]); hdc shell "hilog -x" | grep ffxlog 即可抓取。
  const char *stderr_path = "/data/storage/el2/base/haps/entry/cache/firefox-stderr.log";
  freopen(stderr_path, "w", stderr);
  // stdout 同样落盘: GDK_NOTE (GDK_DEBUG=events) 的调试输出走 g_print → stdout,
  // 不重定向则事件入队/分派的真值日志无处可寻, 无法定位点击断点。
  freopen(stderr_path, "a", stdout);
  setvbuf(stdout, nullptr, _IONBF, 0);
  setbuf(stderr, NULL);  // 无缓冲,立即写入
  // dump() (browser.dom.window.dump.enabled=true) 写 stdout 而非 stderr ——
  // 之前 browser.js 插桩探针 (BROWSER-JS-ALIVE) 因此从未出现在日志里。
  freopen(stderr_path, "a", stdout);
  setbuf(stdout, NULL);

  // stderr 日志 → hilog 转发线程 (BUG-158-47): 实现见 ffx_stderr_relay_thread
  // (文件前部, pthread 模式, 与 ffx_startup_loader_thread 等一致)。
  pthread_t ffxlog_tid;
  if (pthread_create(&ffxlog_tid, nullptr, ffx_stderr_relay_thread,
                     (void*)stderr_path) == 0) {
    pthread_detach(ffxlog_tid);
  }

  // homepage 兜底补写: 此刻 (Gecko 线程内, XRE_main 之前) ArkTS 的
  // setStartupUrl 必已完成, 且 profile/prefs.js 已由初始化建好。
  // -url 命令行参数会被丢弃 (URILoader 只见 chrome://+about:blank),
  // 启动导航只能靠 prefs 的 browser.startup.homepage。
  if (g_startup_url[0] && g_gre_path[0]) {
    char prefs_append[PATH_MAX];
    snprintf(prefs_append, sizeof(prefs_append),
             "%s/.mozilla/firefox/profiles.ini", getenv("HOME") ? getenv("HOME") : g_gre_path);
    (void)prefs_append;  // 路径仅调试用; 实际从 ff_root 定位 prefs.js:
    // 找最新 profile 的 prefs.js (初始化写在 $HOME 根, 与 Gecko 读取位置一致)
    char ff_root[PATH_MAX];
    snprintf(ff_root, sizeof(ff_root), "%s", getenv("HOME") ? getenv("HOME") : g_gre_path);
    DIR *pdir = opendir(ff_root);
    if (pdir) {
      char newest[PATH_MAX] = {0};
      long newest_t = 0;
      struct dirent *pe;
      while ((pe = readdir(pdir))) {
        if (strncmp(pe->d_name, "ffx-", 4) != 0) continue;
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s", ff_root, pe->d_name);
        struct stat st;
        if (stat(cand, &st) == 0 && st.st_mtime > newest_t) {
          newest_t = st.st_mtime;
          strncpy(newest, cand, sizeof(newest) - 1);
        }
      }
      closedir(pdir);
      if (newest[0]) {
        // BUG-158-49: user.js 同时承载移植强制 prefs (见 profile 初始化)。
        // 这里不能 fopen("w") 整体覆盖, 否则强制项 (子进程关闭/渲染/隐私
        // 通知旁路) 每次启动都会丢; 改为过滤旧 startup.page/homepage 行
        // 后合并重写, 其余行原样保留。
        // 注意: 本 TU 不用 std::string (会实例化 cxxalloc.h → moz_xmalloc
        // 链接失败, 已真机编译实测), 全部用栈缓冲。
        char userjs[PATH_MAX];
        char tmp[PATH_MAX];
        snprintf(userjs, sizeof(userjs), "%s/user.js", newest);
        snprintf(tmp, sizeof(tmp), "%s.tmp", userjs);
        /* 阶段 19: 尊重用户在 about:config / 设置里改过的启动项。
         * prefs.js 只包含用户修改过的 pref；若其中已有
         * browser.startup.page/homepage，就不再写默认值（user.js 优先
         * 级高于 prefs.js，继续写会把用户选择覆盖回默认）。 */
        char prefs_path[PATH_MAX];
        snprintf(prefs_path, sizeof(prefs_path), "%s/prefs.js", newest);
        bool prefs_has_page = false;
        bool prefs_has_homepage = false;
        FILE *pref_in = fopen(prefs_path, "r");
        if (pref_in) {
          char pline[2048];
          while (fgets(pline, sizeof(pline), pref_in)) {
            if (strncmp(pline, "user_pref(\"browser.startup.page\"", 32) == 0)
              prefs_has_page = true;
            if (strncmp(pline, "user_pref(\"browser.startup.homepage\"", 36) == 0)
              prefs_has_homepage = true;
          }
          fclose(pref_in);
        }
        FILE *in = fopen(userjs, "r");
        FILE *pf = fopen(tmp, "w");
        if (pf) {
          if (in) {
            char line[2048];
            while (fgets(line, sizeof(line), in)) {
              if (strncmp(line, "user_pref(\"browser.startup.page\"", 32) == 0 ||
                  strncmp(line, "user_pref(\"browser.startup.homepage\"", 36) == 0) {
                continue;
              }
              fputs(line, pf);
            }
            fclose(in);
          }
          // data: URL 可能含双引号, prefs 语法是 JS, 必须转义
          char esc[2048];
          size_t j = 0;
          for (const char *p = g_startup_url; *p && j + 2 < sizeof(esc); ++p) {
            if (*p == '"' || *p == '\\') esc[j++] = '\\';
            esc[j++] = *p;
          }
          esc[j] = '\0';
          if (!prefs_has_page) {
            fprintf(pf, "user_pref(\"browser.startup.page\", 1);\n");
          }
          if (!prefs_has_homepage) {
            fprintf(pf, "user_pref(\"browser.startup.homepage\", \"%s\");\n", esc);
          }
          fclose(pf);
          rename(tmp, userjs);
          OH_LOG_INFO_JS("user.js 已合并写入: %{public}s (homepage=%{public}s, "
                         "respect page=%{public}d homepage=%{public}d)",
                         userjs, esc, prefs_has_page ? 1 : 0,
                         prefs_has_homepage ? 1 : 0);
        }
      }
    }
  }

  // 检查 GRE 路径是否存在
  if (g_gre_path[0]) {
    OH_LOG_INFO_JS("GRE 路径: %{public}s", g_gre_path);
    DIR *dir = opendir(g_gre_path);
    if (dir) {
      struct dirent *ent;
      while ((ent = readdir(dir)) != nullptr) {
        OH_LOG_INFO_JS("  GRE 文件: %{public}s", ent->d_name);
      }
      closedir(dir);
    } else {
      OH_LOG_ERROR_JS("GRE 路径不存在或无法访问: %{public}s", g_gre_path);
    }
  } else {
    OH_LOG_ERROR_JS("GRE 路径未设置!");
  }

  // 构造 BootstrapConfig
  // appData=非NULL: 用静态 appData (含 minVersion 等)
  // appDataPath="browser": Gecko 期望 APP 目录为 <GRE>/browser (相对 GRE 目录)。
  //   这决定 resource://app/ 映射到 <GRE>/browser/omni.ja (浏览器 UI chrome 资源)。
  //   注意: 传绝对路径(如 g_gre_path)会被 nsLocalFile::AppendNative 拒绝
  //   (NS_ERROR_FILE_UNRECOGNIZED_PATH, 因为含 '/'), 该错误在 nsAppRunner 被忽略,
  //   directory 退回为 xreDirectory (=GRE 根), 导致 resource://app 与 resource://gre
  //   合并(unified), 浏览器 chrome 资源缺失 → 黑屏。传相对 "browser" 才正确。
  // MOZ_APP_LAUNCHER: 关键! BinaryPath::Get() (经 BinaryPath.h 的 OpenHarmony 补丁)
  //   优先读此变量, 否则用 /proc/self/exe (指向 appspawn 而非 firefox),
  //   导致 greDir = parent(/proc/self/exe) = /system/bin/ (错误!),
  //   Omnijar::Init 在错误目录找不到 omni.ja → crash
  mozilla::BootstrapConfig config = {};
  config.appData = &g_app_data;
  config.appDataPath = "browser";

  // 设置 MOZ_APP_LAUNCHER 指向 GRE 目录下的 firefox (符号链接到 /system/bin/sh)
  if (g_gre_path[0]) {
    char launcher[PATH_MAX];
    snprintf(launcher, sizeof(launcher), "%s/firefox", g_gre_path);
    // 创建 firefox 符号链接到 /system/bin/sh (XRE_GetBinaryPath 只需文件存在)
    symlink("/system/bin/sh", launcher);
    setenv("MOZ_APP_LAUNCHER", launcher, 1);
    OH_LOG_INFO_JS("MOZ_APP_LAUNCHER=%{public}s", launcher);
  }

  // 诊断: 打印 argc/argv/config 值,验证参数传递正确性
  OH_LOG_INFO_JS("XRE_main 调用前: argc=%{public}d argv=%{public}p config=%{public}p",
                 g_gecko_argc, (void*)g_gecko_argv, (void*)&config);
  OH_LOG_INFO_JS("  argv[0]=%{public}p=\"%{public}s\" argv[1]=%{public}p=\"%{public}s\" argv[2]=%{public}p=\"%{public}s\"",
                 (void*)g_gecko_argv[0], g_gecko_argv[0] ? g_gecko_argv[0] : "(null)",
                 (void*)g_gecko_argv[1], g_gecko_argv[1] ? g_gecko_argv[1] : "(null)",
                 (void*)g_gecko_argv[2], g_gecko_argv[2] ? g_gecko_argv[2] : "(null)");
  OH_LOG_INFO_JS("  config.appData=%{public}p config.appDataPath=%{public}p",
                 (void*)config.appData, (void*)config.appDataPath);
  OH_LOG_INFO_JS("  bootstrap=%{public}p", (void*)g_bootstrap.get());

  // XRE_main 会阻塞直到 Gecko 退出 (跑 GTK 主循环)
  // 启动页保障: 另起后台 pthread 轮询, 浏览器窗口就绪后若标签空白则显式加载启动 URL。
  pthread_t startup_tid;
  pthread_create(&startup_tid, nullptr, ffx_startup_loader_thread, nullptr);
  pthread_detach(startup_tid);

  int exit_code = g_bootstrap->XRE_main(g_gecko_argc, g_gecko_argv, config);

  OH_LOG_INFO_JS("XRE_main 退出, exit_code=%{public}d", exit_code);
  atomic_store(&g_gecko_started, false);
  atomic_store(&g_gecko_thread_running, false);
  return nullptr;
}

// BUG-038: 软键盘自动弹出钩子 (Gecko nsWindow::SetInputContext 触发)。
// enabled= 可编辑框聚焦 (地址栏/文本框) → 懒 attach + ShowKeyboard;
// disabled= 失焦 → Hide + Detach。复用 set_ime_visible 全套逻辑。
// BUG-158-33: set_ime_visible 内部经 post_ime_task 保证只在 GTK 主循环
// 线程执行 IME 操作 — 钩子本身就在该线程 (内联执行), 失焦后会话失效
// 的情况由 show 失败自动 re-attach 重试兜底, 无需 UI 线程延迟重断言。
static void BridgeImeFocusHook(bool enabled) {
  OH_LOG_INFO_JS("IME focus hook: %{public}s", enabled ? "ENABLED" : "DISABLED");
  firefox_bridge_set_ime_visible(enabled);
}

// 通过 XRE_GetBootstrap 获取 mozilla::Bootstrap 单例
bool AcquireBootstrap() {
  // 清除之前可能残留的 dlerror
  dlerror();

  OH_LOG_INFO_JS("AcquireBootstrap: 开始 (libxul.so 137MB)");

  // GTK 已在 InitGTKBeforeXUL() 中初始化,直接 dlopen libxul.so。
  // ---- 1. dlopen libxul.so ----
  // 如果预加载线程已完成, 直接复用 handle; 否则在此 dlopen。
  if (g_preload_handle) {
    g_libxul_handle = g_preload_handle;
    OH_LOG_INFO_JS("libxul.so 已由预加载线程加载 handle=%{public}p", g_libxul_handle);
  } else {
    OH_LOG_INFO_JS("预加载未完成, 同步 dlopen libxul.so...");
    // 等待预加载完成 (预加载线程正在 dlopen, 我们不能再 dlopen 一次)
    // 直接用 RTLD_NOLOAD 检查是否已加载
    dlerror();
    g_libxul_handle = dlopen("libxul.so", RTLD_LAZY | RTLD_GLOBAL | RTLD_NOLOAD);
    if (!g_libxul_handle) {
      // 预加载线程仍在 dlopen 中, 等待它完成
      OH_LOG_INFO_JS("等待预加载线程完成 dlopen...");
      for (int i = 0; i < 120 && !g_preload_handle; i++) {
        usleep(500000); // 0.5s
        if (i % 10 == 0) {
          OH_LOG_INFO_JS("等待预加载... (%{public}ds)", (i+1)/2);
        }
      }
      g_libxul_handle = g_preload_handle;
    }
    if (!g_libxul_handle) {
      OH_LOG_ERROR_JS("libxul.so 加载超时");
      return false;
    }
  }
  if (!g_libxul_handle) {
    const char *err = dlerror();
    OH_LOG_ERROR_JS("dlopen libxul.so 失败: %{public}s", err ? err : "(unknown)");
    return false;
  }
  OH_LOG_INFO_JS("dlopen libxul.so 成功 handle=%{public}p", g_libxul_handle);

  // ---- 1.5 注册软键盘自动弹出钩子 (BUG-038) ----
  // libxul 里 nsWindow::SetInputContext 会在可编辑框焦点切换时调用
  // gdk_ohos_notify_ime_focus (导出的函数指针变量), 这里把回调写入。
  dlerror();
  void (**ime_hook)(bool) = reinterpret_cast<void (**)(bool)>(
      dlsym(g_libxul_handle, "gdk_ohos_notify_ime_focus"));
  if (ime_hook) {
    if (*ime_hook == nullptr) {
      *ime_hook = &BridgeImeFocusHook;
      OH_LOG_INFO_JS("软键盘自动弹出钩子已注册 (gdk_ohos_notify_ime_focus)");
    }
  } else {
    const char *hook_err = dlerror();
    OH_LOG_WARN_JS("dlsym gdk_ohos_notify_ime_focus 失败: %{public}s",
                   hook_err ? hook_err : "(unknown)");
  }

  // ---- 2. dlsym XRE_GetBootstrap ----
  dlerror();
  typedef void (*XRE_GetBootstrap_t)(mozilla::Bootstrap::UniquePtr&);
  XRE_GetBootstrap_t get_bootstrap =
      reinterpret_cast<XRE_GetBootstrap_t>(dlsym(g_libxul_handle, "XRE_GetBootstrap"));
  if (!get_bootstrap) {
    const char *err = dlerror();
    OH_LOG_ERROR_JS("dlsym XRE_GetBootstrap 失败: %{public}s", err ? err : "(unknown)");
    return false;
  }
  OH_LOG_INFO_JS("dlsym XRE_GetBootstrap 成功 fn=%{public}p", (void *)get_bootstrap);

  // ---- 3. 获取 Bootstrap 单例 ----
  get_bootstrap(g_bootstrap);
  if (!g_bootstrap) {
    OH_LOG_ERROR_JS("XRE_GetBootstrap 返回 null bootstrap");
    return false;
  }

  OH_LOG_INFO_JS("Bootstrap 获取成功, g_bootstrap=%{public}p", g_bootstrap.get());
  return true;
}

// 在 Gecko 启动后派发导航 - MVP 用命令行参数
// (完整版通过 Gecko JS context 反射 nsIWebNavigation)
void DispatchNavToGecko(const char *url) {
  if (!url) return;
  strncpy(g_current_url, url, sizeof(g_current_url) - 1);
  g_current_url[sizeof(g_current_url) - 1] = '\0';
  OH_LOG_INFO_JS("DispatchNavToGecko: %{public}s (MVP: 运行时导航未实现, 仅记录 URL)", url);
  // MVP: 运行时导航 (地址栏提交/Home/回退) 尚未实现, 不应谎报 loading 状态,
  // 否则 App 状态栏会一直显示 "Loading…"。启动页由 -url 命令行参数负责加载。
  atomic_store(&g_loading, false);
  // TODO(完整版): Gecko 启动后通过 nsIJSRuntimeService 反射
  //   gBrowser.selectedBrowser.loadURI(url)
}

// 启动 Gecko embedding 子线程
bool StartGeckoEmbedding() {
  pthread_mutex_lock(&g_init_lock);
  if (atomic_load(&g_gecko_thread_running)) {
    pthread_mutex_unlock(&g_init_lock);
    OH_LOG_WARN_JS("Gecko 线程已在运行");
    return true;
  }

  // 不在此处 dlopen libxul.so — 移到 GeckoMainThread 子线程,避免阻塞主线程。
  // (libffxbridge.so 不再 link-time 依赖 libxul.so, dlopen 延后到子线程,
  //  否则 OnSurfaceCreated 回调 (主线程) 会因 dlopen 137MB libxul.so 阻塞,
  //  触发 LIFECYCLE_TIMEOUT。见 firefox_bridge.cpp::GeckoMainThread::AcquireBootstrap。)

  // 启动 Gecko 主线程 (dlopen + XRE_main 全在子线程)
  atomic_store(&g_gecko_thread_running, true);
  int rc = pthread_create(&g_gecko_thread, nullptr, GeckoMainThread, nullptr);
  if (rc != 0) {
    OH_LOG_ERROR_JS("pthread_create 失败 rc=%{public}d", rc);
    atomic_store(&g_gecko_thread_running, false);
    pthread_mutex_unlock(&g_init_lock);
    return false;
  }
  pthread_detach(g_gecko_thread);

  // 注意: g_gecko_started 标记仅表示子线程已派发,不代表 Gecko 已就绪。
  // 实际就绪需 GeckoMainThread 内 AcquireBootstrap + XRE_main 完成初始化后
  // 通过 callback 更新 (TODO: 完整版加 ready callback)。
  atomic_store(&g_gecko_started, true);
  pthread_mutex_unlock(&g_init_lock);
  OH_LOG_INFO_JS("Gecko embedding 子线程已启动 (dlopen + XRE_main 异步进行中)");
  return true;
}

}  // namespace

// ---- 预加载线程函数 (在 anonymous namespace 外, 由 set_gre_path 调用) ----

// 看门狗: 每 5s 日志报告 dlopen 仍在进行
static void *preload_watchdog(void *arg) {
  (void)arg;
  for (int i = 5; i <= 120; i += 5) {
    sleep(5);
    if (g_preload_handle != nullptr) {
      // dlopen 已完成
      OH_LOG_INFO_JS("预加载: dlopen libxul.so 在 %{public}ds 内完成", i);
      return nullptr;
    }
    OH_LOG_INFO_JS("预加载: dlopen libxul.so 仍在进行 (%{public}ds)...", i);
  }
  OH_LOG_ERROR_JS("预加载: dlopen libxul.so 超过 120s, 可能死锁");
  return nullptr;
}

static void *PreloadXUL(void *arg) {
  (void)arg;
  OH_LOG_INFO_JS("PreloadXUL: 开始预加载 libxul.so (onCreate 阶段)");

  // moz_xmalloc 等已通过 -Wl,-u 编入 libxul.so 内部,不再需要外部 shim。
  // 注意:不能 dlopen mozalloc_shim (RTLD_GLOBAL),否则 shim 的 system malloc
  // 会覆盖 libxul.so 内部的 jemalloc malloc,导致 alloc/free 不匹配 → heap corruption。
  // 预加载关键依赖
  const char *deps[] = {
    "libnspr4.so", "libplc4.so", "libplds4.so",
    "libnss3.so", "libnssutil3.so", "libsmime3.so", "libssl3.so",
    "libsoftokn3.so", "libfreebl3.so",
    "libmozgtk.so", "libmozsandbox.so",
    "libmozavcodec.so", "libmozavutil.so",
    "liblgpllibs.so", "libgkcodecs.so", "libmozsqlite3.so",
    nullptr
  };
  for (int i = 0; deps[i]; i++) {
    dlerror();
    void *h = dlopen(deps[i], RTLD_LAZY | RTLD_GLOBAL);
    if (h) {
      OH_LOG_INFO_JS("预加载 %{public}s OK", deps[i]);
    } else {
      OH_LOG_WARN_JS("预加载 %{public}s 失败: %{public}s", deps[i],
                     dlerror() ? dlerror() : "(null)");
    }
  }

  // 启动看门狗
  pthread_t watchdog;
  pthread_create(&watchdog, nullptr, preload_watchdog, nullptr);
  pthread_detach(watchdog);

  // dlopen libxul.so — 用 RTLD_NOW 解析所有符号 (避免 PLT lazy 解析时
  // 遇到未导出的内部符号如 moz_xmalloc 导致 NULL 跳转崩溃)
  dlerror();
  OH_LOG_INFO_JS("预加载: dlopen libxul.so (RTLD_NOW|RTLD_GLOBAL)...");
  g_preload_handle = dlopen("libxul.so", RTLD_NOW | RTLD_GLOBAL);
  if (g_preload_handle) {
    OH_LOG_INFO_JS("预加载: dlopen libxul.so 成功 handle=%{public}p", g_preload_handle);
  } else {
    const char *err = dlerror();
    OH_LOG_ERROR_JS("预加载: dlopen libxul.so 失败: %{public}s", err ? err : "(unknown)");
  }
  return nullptr;
}

// ============================================================
// GRE 路径对接 - 沙箱访问 (EntryAbility 在 onCreate 时通过 setGrePath 通知)
// ============================================================
void firefox_bridge_set_gre_path(const char *path) {
  if (path == nullptr) {
    g_gre_path[0] = '\0';
    return;
  }
  strncpy(g_gre_path, path, sizeof(g_gre_path) - 1);
  g_gre_path[sizeof(g_gre_path) - 1] = '\0';
  OH_LOG_INFO_JS("set_gre_path: %{public}s", g_gre_path);

  // fontconfig 配置必须在此处 (EntryAbility.onCreate, 远早于 gtk_init /
  // dlopen libxul) 设置。pango 在 gtk_init 时即初始化 fontconfig 并锁死配置;
  // 若在 GeckoMainThread 里再设 FONTCONFIG_FILE 已晚 — 默认配置里没有字体目录
  // (沙箱 /system/fonts 为空), 所有 chrome 文字 (地址栏/标签/按钮文本) 全部
  // 渲染为空白, 只剩 cairo 矢量控件框。字体来自 <GRE>/fonts (rawfile staging),
  // fonts.conf 里 <dir prefix="relative">fonts</dir> 相对本文件解析。
  {
    char fc_path[PATH_MAX];
    snprintf(fc_path, sizeof(fc_path), "%s/fonts.conf", g_gre_path);
    setenv("FONTCONFIG_FILE", fc_path, 1);
    setenv("FONTCONFIG_PATH", g_gre_path, 1);
    // fontconfig 缓存目录 (沙箱可写), 预先建好避免 FcInit 缓存写入告警。
    // 同时必须清空: 上一轮构建/运行可能在交叉编译期把陈旧缓存带进
    // fontconfig-cache (缓存里记录的字体集为空), FcInit 直接信任缓存
    // 便不再扫 fonts 目录 → match 全部 notfound。每次 staging 都重建。
    char fc_cache[PATH_MAX];
    snprintf(fc_cache, sizeof(fc_cache), "%s/fontconfig-cache", g_gre_path);
    // FC_DEBUG: fontconfig 解析/扫描诊断输出到 stderr (设备侧
    // <cacheDir>/firefox-stderr.log 可抓)。1040 = parse|scan|match 关键位。
    setenv("FC_DEBUG", "1040", 1);
    {
      DIR *cd = opendir(fc_cache);
      if (cd) {
        struct dirent *ce;
        while ((ce = readdir(cd)) != nullptr) {
          if (ce->d_name[0] == '.') continue;
          char cfp[PATH_MAX];
          snprintf(cfp, sizeof(cfp), "%s/%s", fc_cache, ce->d_name);
          remove(cfp);
        }
        closedir(cd);
      }
    }
    mkdir(fc_cache, 0755);
    OH_LOG_INFO_JS("FONTCONFIG_FILE=%{public}s", fc_path);

    // fontconfig 2.13 (install/arm64-v8a 里实际链接的版本) 不支持
    // <dir prefix="relative"> / <cachedir prefix="relative"> —— 该属性是
    // fontconfig 2.14 才引入的。rawfile 里那份 fonts.conf 用了 prefix="relative",
    // 在 2.13 下会被静默忽略, 于是 "fonts"/"fontconfig-cache" 相对 CWD(=沙箱
    // 进程工作目录 "/")解析 → 日志 "Fontconfig error: No writable cache
    // directories /fontconfig-cache" 即铁证 → 捆绑的 DejaVu 字体一个都扫不到,
    // 全部 chrome 文字 (标签/地址栏/按钮文本) 渲染成空白, DOM 布局塌缩。
    // 这里用 g_gre_path 生成一份绝对路径的 fonts.conf 覆盖之, 任何版本
    // fontconfig 都能找到 <GRE>/fonts。必须在 gtk_init 之前 (本函数在
    // EntryAbility.onCreate 阶段运行, 早于 GeckoMainThread 里的 gtk_init)。
    FILE *ff = fopen(fc_path, "w");
    if (ff) {
      // 注意: 不能带 <!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
      // —— fontconfig 2.13 的 FcConfigParseAndLoad 解析 DOCTYPE 引用失败会
      // 静默中止整个配置加载 → config 变成空配置 (<dir>=0, 字体全 notfound,
      // 连 FcConfigAppFontAddFile 都 rc=1)。2.13 不校验 DTD, 省略 DOCTYPE
      // 完全合法。
      fprintf(ff,
        "<?xml version=\"1.0\"?>\n"
        "<fontconfig>\n"
        "  <description>OpenHarmony fontconfig (Firefox GTK port, absolute)</description>\n"
        "  <dir>/system/fonts</dir>\n"
        "  <dir>%s/fonts</dir>\n"
        "  <cachedir>%s/fontconfig-cache</cachedir>\n"
        "  <config><rescan><int>30</int></rescan></config>\n"
        "  <alias><family>sans-serif</family><prefer><family>HarmonyOS Sans</family><family>HMOS Color Emoji</family><family>DejaVu Sans</family><family>Twemoji Mozilla</family></prefer></alias>\n"
        "  <alias><family>serif</family><prefer><family>HarmonyOS Sans</family><family>DejaVu Sans</family></prefer></alias>\n"
        "  <alias><family>monospace</family><prefer><family>HarmonyOS Sans Mono</family><family>DejaVu Sans Mono</family></prefer></alias>\n"
        "  <alias><family>Cantarell</family><prefer><family>HarmonyOS Sans</family><family>DejaVu Sans</family></prefer></alias>\n"
        "  <alias><family>Roboto</family><prefer><family>HarmonyOS Sans</family><family>DejaVu Sans</family></prefer></alias>\n"
        "</fontconfig>\n",
        g_gre_path, g_gre_path);
      fclose(ff);
      OH_LOG_INFO_JS("fonts.conf (absolute paths) regenerated at %{public}s", fc_path);
    } else {
      OH_LOG_ERROR_JS("failed to open %{public}s to write fonts.conf", fc_path);
    }
  }

  // 在 onCreate 阶段立即启动预加载线程 (dlopen libxul.so 耗时 30-60s)
  if (!atomic_exchange(&g_preload_started, true)) {
    int rc = pthread_create(&g_preload_thread, nullptr, PreloadXUL, nullptr);
    if (rc == 0) {
      pthread_detach(g_preload_thread);
      OH_LOG_INFO_JS("预加载线程已启动 (dlopen libxul.so 后台进行)");
    } else {
      OH_LOG_ERROR_JS("预加载线程创建失败 rc=%{public}d", rc);
    }
  }
}

// ============================================================
// FIX-20 冷启动纯 CPU 占位帧 (语义对齐合入自 gtk3-ohos)
// ============================================================
// 背景: XComponent SURFACE 不透明, Logo 消失后到 Gecko 首帧 ~3s 期间客户区
// 纯黑。本树既有 gdk_ohos_early_frame() 走 GPU 路径(依赖 libgdk dlopen +
// EGL 初始化), 若 dlopen/dlsym 失败就没有占位帧。这里补一个纯
// OH_NativeWindow 的前置兜底: UI 线程、在把 window 交给 GDK / GPU early
// frame 之前同步刷一帧浅灰, 不碰 EGL / g_gpu / SET_BUFFER_GEOMETRY,
// fail-open 不阻断首帧。与后续 GPU early frame 同为浅灰, 串行无冲突。

static inline void ffx_early_dma_sync(int fd, uint64_t flags) {
  if (fd < 0) return;
  struct dma_buf_sync s;
  memset(&s, 0, sizeof(s));
  s.flags = flags;
  ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

static inline void ffx_early_clean_dcache(const void *start, const void *end) {
#if defined(__aarch64__)
  unsigned long s = (unsigned long)start & ~(unsigned long)63;
  for (unsigned long p = s; p < (unsigned long)end; p += 64)
    asm volatile("dc cvac, %0" :: "r"(p) : "memory");
  asm volatile("dsb sy" ::: "memory");
#elif defined(__x86_64__)
  // x86_64 缓存一致，无需显式 flush
  (void)start;
  (void)end;
#else
  __builtin___clear_cache((char *)start, (char *)end);
#endif
}

// 按 OHNativeWindow* 幂等; on_surface_destroyed 复位, 允许 surface 重建后重刷。
static atomic_uintptr_t g_ffx_early_frame_nw = 0;

static void firefox_bridge_early_frame(void *native_window, int width, int height) {
  if (native_window == nullptr || width <= 0 || height <= 0) return;
  uintptr_t cur = (uintptr_t)native_window;
  if (atomic_load(&g_ffx_early_frame_nw) == cur) return;
  OHNativeWindow *nw = (OHNativeWindow *)native_window;

  // SET_USAGE / SET_FORMAT 与 GDK 首帧 blit 同参(提前设置等价 no-op)。
  // 绝不 SET_BUFFER_GEOMETRY —— 几何唯一权威是 XComponent surface。
  // NATIVEBUFFER_USAGE_* 是 1ULL<<n, 变参必须按 64 位传。
  int ur = OH_NativeWindow_NativeWindowHandleOpt(nw, SET_USAGE,
      (uint64_t)(NATIVEBUFFER_USAGE_CPU_READ |
                 NATIVEBUFFER_USAGE_CPU_WRITE |
                 NATIVEBUFFER_USAGE_MEM_DMA |
                 NATIVEBUFFER_USAGE_HW_RENDER |
                 NATIVEBUFFER_USAGE_HW_TEXTURE));
  int fr = OH_NativeWindow_NativeWindowHandleOpt(nw, SET_FORMAT,
      NATIVEBUFFER_PIXEL_FMT_RGBA_8888);
  OH_LOG_INFO_JS("early-frame-cpu: SET_USAGE ret=%{public}d SET_FORMAT ret=%{public}d "
                 "(UI %{public}dx%{public}d)", ur, fr, width, height);

  OHNativeWindowBuffer *buffer = nullptr;
  int fence_fd = -1;
  int ret = OH_NativeWindow_NativeWindowRequestBuffer(nw, &buffer, &fence_fd);
  if (ret != 0 || buffer == nullptr) {
    OH_LOG_ERROR_JS("early-frame-cpu: RequestBuffer failed ret=%d buffer=%p (skip)",
                    ret, buffer);
    if (fence_fd >= 0) close(fence_fd);
    return;   // fail-open: 最多退化为现状, 绝不阻断首帧
  }
  if (fence_fd >= 0) {
    struct pollfd pfd = {fence_fd, POLLIN, 0};
    while (poll(&pfd, 1, 1000) == -1 && errno == EINTR) { }
    close(fence_fd);
  }

  BufferHandle *handle = OH_NativeWindow_GetBufferHandleFromNative(buffer);
  if (handle == nullptr) {
    OH_LOG_ERROR_JS("early-frame-cpu: GetBufferHandleFromNative NULL (skip)");
    OH_NativeWindow_NativeWindowAbortBuffer(nw, buffer);
    return;
  }
  // 填充用 buffer 自身的 width/height/stride, 不用传入的 UI w/h。
  const int bw = handle->width, bh = handle->height, stride = handle->stride;
  if (bw <= 0 || bh <= 0 || bw > 8192 || bh > 8192 || stride < bw * 4) {
    OH_LOG_ERROR_JS("early-frame-cpu: bad buf geometry %dx%d stride=%d (skip)",
                    bw, bh, stride);
    OH_NativeWindow_NativeWindowAbortBuffer(nw, buffer);
    return;
  }
  unsigned char *base = (unsigned char *)handle->virAddr;
  void *mapped = nullptr;
  if (base == nullptr && handle->fd >= 0 && handle->size > 0) {
    mapped = mmap(nullptr, (size_t)handle->size, PROT_READ | PROT_WRITE,
                  MAP_SHARED, handle->fd, 0);
    if (mapped != MAP_FAILED) base = (unsigned char *)mapped;
    else                     mapped = nullptr;
  }
  if (base == nullptr) {
    OH_LOG_ERROR_JS("early-frame-cpu: no virAddr/mmap (skip)");
    OH_NativeWindow_NativeWindowAbortBuffer(nw, buffer);
    return;
  }
  const size_t need = (size_t)(bh - 1) * (size_t)stride + (size_t)bw * 4;
  if (handle->size > 0 && need > (size_t)handle->size) {
    OH_LOG_ERROR_JS("early-frame-cpu: buffer too small need=%zu size=%d (skip)",
                    need, handle->size);
    if (mapped) munmap(mapped, (size_t)handle->size);
    OH_NativeWindow_NativeWindowAbortBuffer(nw, buffer);
    return;
  }

  ffx_early_dma_sync(handle->fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
  // 0xFFF0F0F0: little-endian 内存 F0 F0 F0 FF, BGRA/RGBA 两种解读都是
  // 不透明浅灰(R=G=B=0xF0, A=0xFF); 与 ArkTS #F0F0F0 / cairo 0.94 占位色一致。
  const uint32_t GRAY = 0xFFF0F0F0u;
  for (int y = 0; y < bh; y++) {
    uint32_t *row = (uint32_t *)(base + (size_t)y * (size_t)stride);
    for (int x = 0; x < bw; x++) row[x] = GRAY;
  }
  ffx_early_dma_sync(handle->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
  {
    size_t clean_bytes = handle->size > 0
        ? (size_t)handle->size : (size_t)bh * (size_t)stride;
    ffx_early_clean_dcache(base, base + clean_bytes);
  }
  if (mapped) munmap(mapped, (size_t)handle->size);

  Region region;
  memset(&region, 0, sizeof(region));
  Region::Rect rect;
  memset(&rect, 0, sizeof(rect));
  rect.x = 0; rect.y = 0;
  rect.w = (uint32_t)bw; rect.h = (uint32_t)bh;
  region.rects = &rect;
  region.rectNumber = 1;
  int flush_ret = OH_NativeWindow_NativeWindowFlushBuffer(nw, buffer, -1, region);
  OH_LOG_INFO_JS("early-frame-cpu: placeholder UI=%{public}dx%{public}d "
                 "buf=%{public}dx%{public}d stride=%{public}d FlushBuffer ret=%{public}d",
                 width, height, bw, bh, stride, flush_ret);
  /* 走到这里即登记, 防止同一 surface 重复刷帧。前面各失败分支已提前
   * return 未登记(surface 重建时 reset 后可重试); FlushBuffer 的返回值仅
   * 记日志、不阻断启动(占位帧失败最多退化为短暂黑屏), 故此处不判 ret。 */
  atomic_store(&g_ffx_early_frame_nw, cur);
}

// ============================================================
// XComponent lifecycle - 对接 Gecko
// ============================================================

void firefox_bridge_on_surface_created(OH_NativeXComponent *component,
                                       void *window) {
  g_component = component;
  g_native_window = window;
  OH_LOG_INFO_JS("on_surface_created: component=%{public}p window=%{public}p",
                 component, window);

  // 记录 XComponent 实际 surface 尺寸,稍后在 Gecko 线程 (GTK 初始化后) 推送
  // 给 GDK,使 native window 的 buffer geometry 与真实 surface 一致。
  uint64_t sw = 0, sh = 0;
  OH_NativeXComponent_GetXComponentSize(component, window, &sw, &sh);
  g_initial_w = (int)sw;
  g_initial_h = (int)sh;
  OH_LOG_INFO_JS("on_surface_created: surface size %{public}dx%{public}d",
                 g_initial_w, g_initial_h);

  // GDK 的 screen/monitor 在 _gdk_ohos_display_open (gtk_init_check 内) 就已
  // 构造, 早于 native window 绑定 —— 后端原来用硬编码分辨率占位 (1080x1920
  // 竖屏手机假设, 在 1920x1080 横屏上方向都是错的, popup 钳位/菜单锚点在
  // 首次 notify_resize 之前全部基于错误几何)。这里把应用启动窗口 (XComponent
  // surface) 的真实尺寸以环境变量发布给 GDK, _gdk_ohos_query_initial_size()
  // 在 screen init 时读取, 保证任何屏幕查询从第一个字节起就是真值。
  if (g_initial_w > 0 && g_initial_h > 0) {
    char sz[32];
    snprintf(sz, sizeof(sz), "%dx%d", g_initial_w, g_initial_h);
    setenv("FFX_OHOS_INITIAL_SIZE", sz, 1);
    OH_LOG_INFO_JS("FFX_OHOS_INITIAL_SIZE=%{public}s (启动窗口尺寸发布给 GDK)", sz);
  }

  atomic_store(&g_ready, true);

  // FIX-20: 纯 CPU 冷启动占位帧 —— 必须在把 window 交给 GDK / GPU early
  // frame 之前同步刷一帧浅灰, 覆盖 surface 就绪到 Gecko 首帧的黑屏窗口。
  // 不依赖 EGL/libgdk, 与后续 GPU early frame (同为浅灰) 串行无冲突。
  firefox_bridge_early_frame(window, (int)g_initial_w, (int)g_initial_h);

  // BUG-158-34: 把 display 重新绑定到 (重)创建的 native window。幂等: 首次
  // 创建时此处 g_ohos_display 尚为 null (启动期由 Gecko 线程直接调用兜底);
  // 窗口会话重建后, 投递的 idle 会在 GTK 主循环上用新 surface 重放
  // set_native_window (更新 native window/surface 几何/monitor 状态)。
  if (g_gdk_set_native_window_async && g_ohos_display)
    g_gdk_set_native_window_async(g_ohos_display, window);

  // BUG-042 冷启动黑屏优化: Logo 消失后 XRE_main 初始化 (~3s) 期间
  // XComponent 是黑屏。surface 一就绪立即用 GPU 路径 present 一帧浅灰
  // 占位, Gecko 首帧到达后自然覆盖。libgdk 可能尚未被 AcquireGDK 加载,
  // 这里独立 dlopen (同名库返回同一 handle, 与后续加载不冲突)。
  {
    void *gdk_h = dlopen("libgdk-3.so", RTLD_LAZY | RTLD_GLOBAL);
    if (!gdk_h) gdk_h = dlopen("libgdk-3.so.0", RTLD_LAZY | RTLD_GLOBAL);
    if (gdk_h) {
      void (*early_frame)(void *, int, int) =
          (void (*)(void *, int, int))dlsym(gdk_h, "gdk_ohos_early_frame");
      if (early_frame) {
        early_frame(window, (int)g_initial_w, (int)g_initial_h);
        OH_LOG_INFO_JS("early frame presented %{public}dx%{public}d",
                       g_initial_w, g_initial_h);
      } else {
        OH_LOG_WARN_JS("gdk_ohos_early_frame missing (old libgdk?)");
      }
    }
  }

  // 启动 Gecko embedding (在子线程跑 XRE_main)
  StartGeckoEmbedding();
}

void firefox_bridge_on_surface_changed(OH_NativeXComponent *component,
                                       void *window) {
  OH_LOG_INFO_JS("on_surface_changed");

  // 通过 GDK OHOS backend 通知尺寸变化 (如果后端已加载)
  if (g_gdk_notify_resize && g_ohos_display) {
    // 从 XComponent 获取 surface 尺寸
    uint64_t w = 0, h = 0;
    int32_t rc = OH_NativeXComponent_GetXComponentSize(component, window, &w, &h);
    if (rc == 0 && w > 0 && h > 0) {
      OH_LOG_INFO_JS("notify_resize: %{public}llu x %{public}llu",
                     (unsigned long long)w, (unsigned long long)h);
      g_gdk_notify_resize(g_ohos_display, (int)w, (int)h);
    }
  }
}

void firefox_bridge_on_surface_destroyed(OH_NativeXComponent *component,
                                         void *window) {
  OH_LOG_INFO_JS("on_surface_destroyed");
  atomic_store(&g_ready, false);
  atomic_store(&g_gecko_started, false);
  atomic_store(&g_ffx_early_frame_nw, 0);   // FIX-20: surface 重建后允许重刷占位帧
  // BUG-158-34: 清掉排在对 dying surface 上的事件 (线程安全 idle) — 否则
  // 会话重建后它们会被派发到已销毁的 window。
  if (g_gdk_clear_events && g_ohos_display)
    g_gdk_clear_events(g_ohos_display);
  g_component = nullptr;
  g_native_window = nullptr;
  // TODO: 销毁 Gecko (g_bootstrap->Dispose() + dlclose)
  // MVP 阶段保留 Gecko 线程, 由 XRE_main 自然退出
}

// ---- 多 Surface 阶段 2：子窗口 surface ----

// 多 Surface 阶段 2: ArkTS 子窗口的 XComponent surfaceId → OHNativeWindow，
// 再交给 GDK 绑定到等待中的 Gecko toplevel。XComponent 的 native 模块
// (libraryname) 每进程只对一个组件生效，所以子窗口走 surfaceId 路径。
/* 多 Surface 阶段 4c: 允许多个 ArkTS 子窗口。每个 surfaceId 对应自己的
 * OHNativeWindow 与触摸 sequence id（主窗口 native touch 用小 id，子窗口
 * 从 2 开始），点击/尺寸变化都按 surfaceId 查表，避免第二个子窗口复用
 * 第一个的 native window。 */
#define FFX_MAX_SUB_SURFACES 8
typedef struct {
  char id[64];
  OHNativeWindow *nw;
  uint32_t seq;
} FfxSubSurfaceEntry;
static FfxSubSurfaceEntry g_sub_surfaces[FFX_MAX_SUB_SURFACES];
static int g_sub_surface_count = 0;
static uint32_t g_next_sub_seq = 2;

static FfxSubSurfaceEntry *find_sub_surface(const char *aId) {
  if (aId == nullptr || *aId == '\0') return nullptr;
  for (int i = 0; i < g_sub_surface_count; ++i) {
    if (strcmp(g_sub_surfaces[i].id, aId) == 0) return &g_sub_surfaces[i];
  }
  return nullptr;
}

static FfxSubSurfaceEntry *add_sub_surface(const char *aId, OHNativeWindow *aNw) {
  FfxSubSurfaceEntry *e = find_sub_surface(aId);
  if (e != nullptr) {
    e->nw = aNw;
    return e;
  }
  if (g_sub_surface_count >= FFX_MAX_SUB_SURFACES) {
    /* 淘汰最旧一项：对应窗口多半已关闭且 onDestroy 未到达。 */
    memmove(&g_sub_surfaces[0], &g_sub_surfaces[1],
            sizeof(FfxSubSurfaceEntry) * (FFX_MAX_SUB_SURFACES - 1));
    g_sub_surface_count = FFX_MAX_SUB_SURFACES - 1;
  }
  e = &g_sub_surfaces[g_sub_surface_count++];
  memset(e, 0, sizeof(*e));
  strncpy(e->id, aId, sizeof(e->id) - 1);
  e->nw = aNw;
  e->seq = g_next_sub_seq++;
  return e;
}

static void remove_sub_surface(const char *aId) {
  if (aId == nullptr || *aId == '\0') return;
  for (int i = 0; i < g_sub_surface_count; ++i) {
    if (strcmp(g_sub_surfaces[i].id, aId) == 0) {
      memmove(&g_sub_surfaces[i], &g_sub_surfaces[i + 1],
              sizeof(FfxSubSurfaceEntry) * (g_sub_surface_count - i - 1));
      g_sub_surface_count--;
      return;
    }
  }
}

/* 多 Surface 阶段 9: nsWindow::SetTitle → widget → nw → surfaceId，
 * 以 {"event":"title","id":...,"title":...} 发给 ArkTS 更新标题栏。 */
static void OnWindowTitleChanged(void *aWidget, const char *aTitle) {
  char id[64] = {0};
  char esc[384];
  char json[512];
  size_t j = 0;
  void *nw = nullptr;

  if (g_gdk_nw_for_widget == nullptr || g_ohos_display == nullptr ||
      aWidget == nullptr || aTitle == nullptr) {
    return;
  }
  nw = g_gdk_nw_for_widget(g_ohos_display, aWidget);
  if (nw == nullptr) {
    return;
  }
  for (int i = 0; i < g_sub_surface_count; ++i) {
    if (g_sub_surfaces[i].nw == nw) {
      strncpy(id, g_sub_surfaces[i].id, sizeof(id) - 1);
      break;
    }
  }
  /* 多 Surface 阶段 10: 主窗口没有 ArkTS 标题栏，但系统装饰的标题同样
   * 可以跟随页面标题（Windows/Linux 桌面习惯）。主 XComponent 不在
   * g_sub_surfaces 中，按全局 native window 识别。 */
  if (id[0] == '\0' && nw == g_native_window) {
    strncpy(id, "main", sizeof(id) - 1);
    /* 手机形态工具栏标题: 直接取窗口标题并去掉 " — Mozilla Firefox" 后缀,
     * 比 web-progress 的 docshell 标题更新更及时 (about:preferences 等页面
     * 切换时 docshell 标题可能滞后)。 */
    if (aTitle && aTitle[0]) {
      const char *suffix = " — Mozilla Firefox";
      size_t len = strlen(aTitle);
      size_t slen = strlen(suffix);
      if (len > slen && strcmp(aTitle + len - slen, suffix) == 0) {
        len -= slen;
      }
      if (len >= sizeof(g_title)) len = sizeof(g_title) - 1;
      memcpy(g_title, aTitle, len);
      g_title[len] = '\0';
    }
  }
  if (id[0] == '\0') {
    return;
  }
  /* 轻量 JSON 转义：引号/反斜杠/控制字符；UTF-8 原样通过。 */
  for (const unsigned char *p = (const unsigned char *)aTitle;
       *p != '\0' && j < sizeof(esc) - 8; ++p) {
    if (*p == '"' || *p == '\\') {
      esc[j++] = '\\';
      esc[j++] = (char)*p;
    } else if (*p < 0x20) {
      esc[j++] = ' ';
    } else {
      esc[j++] = (char)*p;
    }
  }
  esc[j] = '\0';
  snprintf(json, sizeof(json),
           "{\"event\":\"title\",\"id\":\"%s\",\"title\":\"%s\"}",
           id, esc);
  bridge_fp_emit(json);
}

/* 多 Surface 阶段 14: Alt+F10 → ArkTS 切换该窗口最大化/还原。 */
static void EmitToggleMaximizeForNw(void *nw) {
  char id[64] = {0};
  char json[160];

  if (nw == nullptr) {
    return;
  }
  for (int i = 0; i < g_sub_surface_count; ++i) {
    if (g_sub_surfaces[i].nw == nw) {
      strncpy(id, g_sub_surfaces[i].id, sizeof(id) - 1);
      break;
    }
  }
  if (id[0] == '\0' && nw == g_native_window) {
    strncpy(id, "main", sizeof(id) - 1);
  }
  if (id[0] == '\0') {
    return;
  }
  snprintf(json, sizeof(json), "{\"event\":\"togglemax\",\"id\":\"%s\"}", id);
  bridge_fp_emit(json);
}

/* 多 Surface 阶段 21: Alt+F9 → ArkTS 最小化目标窗口。 */
static void EmitMinimizeForNw(void *nw) {
  char id[64] = {0};
  char json[160];
  void *target = nw;

  if (target == nullptr) {
    return;
  }
  for (int i = 0; i < g_sub_surface_count; ++i) {
    if (g_sub_surfaces[i].nw == target) {
      strncpy(id, g_sub_surfaces[i].id, sizeof(id) - 1);
      break;
    }
  }
  if (id[0] == '\0' && target == g_native_window) {
    strncpy(id, "main", sizeof(id) - 1);
  }
  if (id[0] == '\0') {
    return;
  }
  snprintf(json, sizeof(json), "{\"event\":\"minimize\",\"id\":\"%s\"}", id);
  bridge_fp_emit(json);
}

/* 多 Surface 阶段 17: Ctrl+Q → ArkTS 退出应用。 */
static void EmitQuitEvent(void) {
  bridge_fp_emit("{\"event\":\"quit\"}");
}

/* 多 Surface 阶段 11: nsWindow::MakeFullScreen → widget → nw → surfaceId，
 * 以 {"event":"fullscreen","id":...,"full":0|1} 通知 ArkTS 调整 OHOS 窗口
 * （主窗口 layoutFullScreen+装饰/状态栏，子窗口 resize+自绘标题栏）。 */
static void OnWindowFullscreenChanged(void *aWidget, int aFullscreen) {
  char id[64] = {0};
  char json[160];
  void *nw = nullptr;

  if (g_gdk_nw_for_widget == nullptr || g_ohos_display == nullptr ||
      aWidget == nullptr) {
    return;
  }
  nw = g_gdk_nw_for_widget(g_ohos_display, aWidget);
  if (nw == nullptr) {
    return;
  }
  for (int i = 0; i < g_sub_surface_count; ++i) {
    if (g_sub_surfaces[i].nw == nw) {
      strncpy(id, g_sub_surfaces[i].id, sizeof(id) - 1);
      break;
    }
  }
  if (id[0] == '\0' && nw == g_native_window) {
    strncpy(id, "main", sizeof(id) - 1);
  }
  if (id[0] == '\0') {
    return;
  }
  snprintf(json, sizeof(json),
           "{\"event\":\"fullscreen\",\"id\":\"%s\",\"full\":%d}",
           id, aFullscreen ? 1 : 0);
  bridge_fp_emit(json);
}

/* 多 Surface 阶段 6: ArkTS 子窗口标题栏关闭 → 按 surfaceId 找到 nw，
 * 交给 GDK 走 Gecko 的正常关窗流程。 */
void firefox_bridge_close_sub_surface(const char *aSurfaceId) {
  if (g_ohos_display == nullptr) {
    return;
  }
  FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
  if (e == nullptr && g_sub_surface_count == 1) {
    e = &g_sub_surfaces[0];
  }
  if (e == nullptr || e->nw == nullptr) {
    OH_LOG_WARN_JS("close_sub_surface: no surface for id=%{public}s",
                   aSurfaceId ? aSurfaceId : "?");
    return;
  }
  if (g_gdk_close_toplevel_for_nw) {
    int ok = g_gdk_close_toplevel_for_nw(g_ohos_display, e->nw);
    OH_LOG_INFO_JS("close_sub_surface: id=%{public}s result=%{public}d",
                   aSurfaceId ? aSurfaceId : "?", ok);
  }
}

/* 多 Surface 阶段 4d: Gecko 关闭次窗口 toplevel → 找到 surfaceId，发
 * closesub 事件给 ArkTS（FilePickerUtil 事件通道），并清理映射。 */
static void OnSubWindowClosedByGecko(void *aNativeWindow, void *aUserData) {
  char id[64] = {0};
  (void)aUserData;
  for (int i = 0; i < g_sub_surface_count; ++i) {
    if (g_sub_surfaces[i].nw == aNativeWindow) {
      strncpy(id, g_sub_surfaces[i].id, sizeof(id) - 1);
      break;
    }
  }
  OH_LOG_INFO_JS("subwindow closed by gecko: nw=%{public}p id=%{public}s",
                 aNativeWindow, id[0] ? id : "?");
  if (id[0] != '\0') {
    char json[128];
    snprintf(json, sizeof(json), "{\"event\":\"closesub\",\"id\":\"%s\"}",
             id);
    bridge_fp_emit(json);
    remove_sub_surface(id);
  }
}

void firefox_bridge_bind_sub_surface(const char *aSurfaceId, int aW, int aH) {
  OHNativeWindow *nw = nullptr;
  uint64_t sid = 0;
  int32_t rc;

  if (aSurfaceId == nullptr || *aSurfaceId == '\0') {
    OH_LOG_ERROR_JS("bind_sub_surface: empty surface id");
    return;
  }
  sid = (uint64_t)strtoull(aSurfaceId, nullptr, 10);
  rc = OH_NativeWindow_CreateNativeWindowFromSurfaceId(sid, &nw);
  OH_LOG_INFO_JS("bind_sub_surface: id=%{public}s (%{public}llu) rc=%{public}d nw=%{public}p",
                 aSurfaceId, (unsigned long long)sid, rc, (void *)nw);
  if (rc != 0 || nw == nullptr) {
    return;
  }
  if (g_gdk_bind_toplevel_surface && g_ohos_display) {
    int ok = g_gdk_bind_toplevel_surface(g_ohos_display, nw, aW, aH);
    if (ok) {
      FfxSubSurfaceEntry *e = add_sub_surface(aSurfaceId, nw);
      OH_LOG_INFO_JS("bind_sub_surface: tracked id=%{public}s nw=%{public}p seq=%{public}u "
                     "(total=%{public}d)",
                     aSurfaceId, (void *)nw, e ? e->seq : 0, g_sub_surface_count);
    }
    OH_LOG_INFO_JS("bind_sub_surface: bind result=%{public}d", ok);
  } else {
    OH_LOG_WARN_JS("bind_sub_surface: GDK bind unavailable (fn=%{public}p display=%{public}p)",
                   (void *)g_gdk_bind_toplevel_surface, (void *)g_ohos_display);
  }
}

void firefox_bridge_on_sub_surface_created(const char *aId, void *aWindow,
                                           int aW, int aH) {
  OH_LOG_INFO_JS("sub_surface_created: id=%{public}s window=%{public}p %dx%d",
                 aId ? aId : "?", aWindow, aW, aH);
  if (g_gdk_bind_toplevel_surface && g_ohos_display) {
    int ok = g_gdk_bind_toplevel_surface(g_ohos_display, aWindow, aW, aH);
    OH_LOG_INFO_JS("sub_surface_created: bind result=%{public}d", ok);
  } else {
    OH_LOG_WARN_JS("sub_surface_created: GDK bind fn unavailable (fn=%{public}p display=%{public}p)",
                   (void *)g_gdk_bind_toplevel_surface, (void *)g_ohos_display);
  }
}

void firefox_bridge_on_sub_surface_changed(const char *aId, void *aWindow,
                                           int aW, int aH) {
  OH_LOG_INFO_JS("sub_surface_changed: id=%{public}s %dx%d", aId ? aId : "?",
                 aW, aH);
  /* 阶段 2 固定子窗口尺寸；尺寸变化由 Gecko 的 move_resize 适配。 */
}

void firefox_bridge_on_sub_surface_destroyed(const char *aId, void *aWindow) {
  OH_LOG_INFO_JS("sub_surface_destroyed: id=%{public}s", aId ? aId : "?");
}

// ============================================================
// Input forwarding - 转发到 GDK OHOS backend
// ============================================================

// GDK OHOS 后端 monitor scale 已改为 1 (密度无关设备: XComponent surface
// 尺寸 == 逻辑尺寸), 且注入坐标直接用设备像素 —— 坐标系天然一致,
// 不再做任何换算。(早期 monitor 硬编码 scale=3 时曾在此 ÷3, 已随
// gdkmonitor-ohos.c 改为 scale=1 一并移除, 否则 1024x600 设备上
// 命中测试坐标偏 3 倍, 点击无响应。)

// ---- 触摸/鼠标去重状态 ----
// XComponent 对一次 tap 会同时派发 touch 回调 (DOWN/UP) 和合成 mouse 回调
// (LEFT PRESS/RELEASE, 同坐标)。触摸路径 (gdk_ohos_display_inject_touch)
// 在 GDK 内部已经自动做了 pointer emulation (gdkdisplay-ohos.c
// ohos_inject_touch_idle: TOUCH_BEGIN → BUTTON_PRESS, TOUCH_END →
// BUTTON_RELEASE)。若合成的 mouse 回调再注入一次, DOM 每次 tap 收到
// mousedown×2/mouseup×2; 一旦两份坐标有偏差, press/release 落在不同
// 元素上, click 根本不会触发 —— 这正是"控件点了没反应"的根因。
// 去重规则: 鼠标按钮事件若距最近一次触摸 ≤250ms 且落在触摸坐标 ±20px
// 内 → 判定为触摸的合成副本, 丢弃。真实硬件鼠标 (键鼠模式) 不产生
// 触摸事件, 时间窗口永远不成立, 完全不受影响。
// 用 steady_clock (进程内单调) 而非回调系统时间戳: touch/mouse 回调
// timestamp 单位不可靠 (touch 注释为纳秒; 若 mouse 为毫秒, 直接相减
// 得到巨大 delta, 窗口判定永不成立 —— 09-15 日志去重 0 次拦截的嫌疑)。
// 两回调同线程串行派发, 状态机足够, 且彻底绕开单位问题。
static std::atomic<int64_t> g_last_touch_mono_ns{0};
static std::atomic<int32_t> g_last_touch_x{0};
static std::atomic<int32_t> g_last_touch_y{0};

void firefox_bridge_dispatch_touch_event(OH_NativeXComponent *component,
                                         void *window) {
  // 通过 GDK OHOS backend 注入触摸事件 (如果后端已加载)。
  // BUG-158-34: surface 销毁/重建过渡期拒绝注入 — 排入针对 dying surface
  // 的事件正是后续在主循环里对已销毁 window 派发致崩的来源。
  if (!atomic_load(&g_ready) || !g_gdk_inject_touch || !g_ohos_display) return;

  OH_NativeXComponent_TouchEvent touch_event;
  int32_t rc = OH_NativeXComponent_GetTouchEvent(component, window, &touch_event);
  if (rc != 0) return;

  for (uint32_t i = 0; i < touch_event.numPoints; i++) {
    OH_NativeXComponent_TouchPoint *tp = &touch_event.touchPoints[i];
    // tp->x/y 是相对 XComponent 元素的像素坐标, GDK toplevel 与
    // XComponent 同尺寸同坐标系 (monitor scale=1), 直接透传。
    // timeStamp 是纳秒, GDK 期望毫秒 (guint32), 转换并截断到 uint32 范围。
    unsigned int time_ms = (unsigned int)(tp->timeStamp / 1000000);

    // RESIZE-PROBE: DOWN 时打印两套坐标 + 组件偏移, 定位 resize 后错位环节
    if (tp->type == OH_NATIVEXCOMPONENT_DOWN) {
      double offx = 0, offy = 0;
      OH_NativeXComponent_GetXComponentOffset(component, window, &offx, &offy);
      OH_LOG_INFO_JS(
          "TOUCH-DOWN: x=%{public}.1f y=%{public}.1f screenX=%{public}.1f "
          "screenY=%{public}.1f xcompOffset=%{public}.0f,%{public}.0f",
          tp->x, tp->y, tp->screenX, tp->screenY, offx, offy);
    }

    GdkOHOSTouchType type;
    switch (tp->type) {
      case OH_NATIVEXCOMPONENT_DOWN:  type = GDK_OHOS_TOUCH_DOWN; break;
      case OH_NATIVEXCOMPONENT_UP:    type = GDK_OHOS_TOUCH_UP; break;
      case OH_NATIVEXCOMPONENT_MOVE:  type = GDK_OHOS_TOUCH_MOVE; break;
      case OH_NATIVEXCOMPONENT_CANCEL: type = GDK_OHOS_TOUCH_CANCEL; break;
      default: continue;
    }

    // 记录最近触摸活动 (steady_clock + 坐标, 供鼠标去重状态机)
    g_last_touch_mono_ns.store(
        (int64_t)std::chrono::steady_clock::now().time_since_epoch().count(),
        std::memory_order_relaxed);
    g_last_touch_x.store((int32_t)tp->x, std::memory_order_relaxed);
    g_last_touch_y.store((int32_t)tp->y, std::memory_order_relaxed);

    if (g_gdk_inject_touch_target && g_native_window) {
      g_gdk_inject_touch_target(g_ohos_display, g_native_window, type, tp->id,
                                (double)tp->x, (double)tp->y, time_ms);
    } else {
      g_gdk_inject_touch(g_ohos_display, type, tp->id,
                         (double)tp->x, (double)tp->y, time_ms);
    }

    // BUG-158-48: pull the backend's hit-test/routing trace into hilog.
    if (g_gdk_touch_trace) {
      char trace_buf[256] = {0};
      g_gdk_touch_trace(trace_buf, sizeof(trace_buf));
      if (trace_buf[0]) {
        OH_LOG_INFO_JS("touch_trace: %{public}s", trace_buf);
      }
    }
  }
}

/* 多 Surface 阶段 3/4c: 子窗口 (ArkTS onTouch) 的触摸注入。子 XComponent
 * 没有 native 回调，坐标是其组件局部坐标（与子窗口 GDK 坐标系一致），
 * 按 surfaceId 查到自己的 native window 定向注入；不同子窗口使用不同的
 * sequence id，避免交错序列被当成同一根手指。phase 为 GDK 枚举值
 * (DOWN=0/MOVE=1/UP=2/CANCEL=3)。 */
void firefox_bridge_inject_sub_touch(const char *aSurfaceId, int aPhase,
                                     double aX, double aY, uint32_t aTimeMs) {
  if (g_ohos_display == nullptr) {
    return;
  }
  if (aPhase < 0 || aPhase > 3) {
    return;
  }
  FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
  if (e == nullptr && g_sub_surface_count == 1) {
    /* 兼容旧调用/绑定竞态：只有一个子 surface 时直接用它。 */
    e = &g_sub_surfaces[0];
  }
  if (e == nullptr || e->nw == nullptr) {
    OH_LOG_WARN_JS("inject_sub_touch: no surface for id=%{public}s",
                   aSurfaceId ? aSurfaceId : "?");
    return;
  }
  g_last_touch_mono_ns.store(
      (int64_t)std::chrono::steady_clock::now().time_since_epoch().count(),
      std::memory_order_relaxed);
  g_last_touch_x.store((int32_t)aX, std::memory_order_relaxed);
  g_last_touch_y.store((int32_t)aY, std::memory_order_relaxed);

  if (g_gdk_inject_touch_target) {
    g_gdk_inject_touch_target(g_ohos_display, e->nw,
                              (GdkOHOSTouchType)aPhase, (int)e->seq, aX, aY,
                              aTimeMs);
  } else if (g_gdk_inject_touch) {
    g_gdk_inject_touch(g_ohos_display, (GdkOHOSTouchType)aPhase, (int)e->seq,
                       aX, aY, aTimeMs);
  }
}

/* 子窗口鼠标事件（ArkTS onMouse → 定向注入子窗口 toplevel）。
 * 子 XComponent 没有 native 鼠标回调（未绑定 libraryname），右键菜单、
 * 中键、侧键与 hover 运动只能经 ArkTS onMouse 转发。坐标是 XComponent
 * 组件局部 px，与子窗口 GDK toplevel 坐标系一致。 */
void firefox_bridge_inject_sub_mouse(const char *aSurfaceId, int aAction,
                                     int aButton, double aX, double aY,
                                     uint32_t aTimeMs) {
  if (!atomic_load(&g_ready) || g_ohos_display == nullptr) return;
  if (g_gdk_inject_mouse_target == nullptr) return;

  FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
  if (e == nullptr && g_sub_surface_count == 1) {
    e = &g_sub_surfaces[0];
  }
  if (e == nullptr || e->nw == nullptr) {
    OH_LOG_WARN_JS("inject_sub_mouse: no surface for id=%{public}s",
                   aSurfaceId ? aSurfaceId : "?");
    return;
  }

  GdkOHOSMouseType type;
  switch (aAction) {
    case 0: type = GDK_OHOS_MOUSE_BUTTON_PRESS; break;
    case 1: type = GDK_OHOS_MOUSE_BUTTON_RELEASE; break;
    case 2:
    case 3: type = GDK_OHOS_MOUSE_MOTION; break;
    default: return;
  }
  int button;
  switch (aButton) {
    case 0: button = 1; break;   // left
    case 1: button = 3; break;   // right
    case 2: button = 2; break;   // middle
    case 3: button = 8; break;   // back
    case 4: button = 9; break;   // forward
    default:
      button = (aAction == 0 || aAction == 1) ? 1 : 0;
      break;
  }

  // 与主窗口一致：触摸 tap 可能合成左键鼠标事件，250ms 内同位置去重。
  if ((type == GDK_OHOS_MOUSE_BUTTON_PRESS || type == GDK_OHOS_MOUSE_BUTTON_RELEASE) &&
      button == 1) {
    int64_t mono_now =
        (int64_t)std::chrono::steady_clock::now().time_since_epoch().count();
    int64_t dt_ns = mono_now - g_last_touch_mono_ns.load(std::memory_order_relaxed);
    double dx = aX - (double)g_last_touch_x.load(std::memory_order_relaxed);
    double dy = aY - (double)g_last_touch_y.load(std::memory_order_relaxed);
    double dist2 = dx * dx + dy * dy;
    bool is_dup = (dt_ns >= 0) && (dt_ns <= 250000000LL) && (dist2 <= 400.0);
    if (is_dup) return;
  }

  g_gdk_inject_mouse_target(g_ohos_display, e->nw, type, button, aX, aY,
                            aTimeMs);
}

/* 多 Surface 阶段 3: 子窗口 surface 尺寸变化 (窗口 resize)。ArkTS
 * onAreaChange 给出的是组件 px 尺寸，原样交给 GDK 同步 buffer 几何、
 * 钳制尺寸并触发 CONFIGURE 重新布局。 */
void firefox_bridge_resize_sub_surface(const char *aSurfaceId, int aW, int aH) {
  if (g_ohos_display == nullptr || aW <= 0 || aH <= 0) {
    return;
  }
  FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
  if (e == nullptr && g_sub_surface_count == 1) {
    e = &g_sub_surfaces[0];
  }
  if (e == nullptr || e->nw == nullptr) {
    return;
  }
  if (g_gdk_resize_toplevel_surface) {
    int ok = g_gdk_resize_toplevel_surface(g_ohos_display, e->nw, aW, aH);
    OH_LOG_INFO_JS("resize_sub_surface: id=%{public}s %dx%d result=%{public}d",
                   aSurfaceId ? aSurfaceId : "?", aW, aH, ok);
  }
}

/* 子窗口 XComponent 销毁时移除映射，避免 surfaceId/指针悬垂。 */
void firefox_bridge_unbind_sub_surface(const char *aSurfaceId) {
  FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
  if (e == nullptr) {
    return;
  }
  OH_LOG_INFO_JS("unbind_sub_surface: id=%{public}s nw=%{public}p",
                 aSurfaceId, (void *)e->nw);
  remove_sub_surface(aSurfaceId);
}

void firefox_bridge_dispatch_mouse_event(OH_NativeXComponent *component,
                                         void *window) {
  // 通过 GDK OHOS backend 注入鼠标事件 (XComponent 鼠标回调 → inject_mouse)。
  // BUG-158-34: surface 销毁/重建过渡期拒绝注入 (同 dispatch_touch_event)。
  if (!atomic_load(&g_ready) || !g_gdk_inject_mouse || !g_ohos_display) return;

  OH_NativeXComponent_MouseEvent mouse_event;
  int32_t rc = OH_NativeXComponent_GetMouseEvent(component, window, &mouse_event);
  if (rc != 0) return;

  unsigned int time_ms = (unsigned int)(mouse_event.timestamp / 1000000);
  // 使用 GDK 标准按钮编号: 1=左 2=中 3=右 8=后退 9=前进 (侧键供 Gecko 导航)
  int button;
  switch (mouse_event.button) {
    case OH_NATIVEXCOMPONENT_RIGHT_BUTTON:   button = 3; break;
    case OH_NATIVEXCOMPONENT_MIDDLE_BUTTON:  button = 2; break;
    case OH_NATIVEXCOMPONENT_BACK_BUTTON:    button = 8; break;
    case OH_NATIVEXCOMPONENT_FORWARD_BUTTON: button = 9; break;
    case OH_NATIVEXCOMPONENT_LEFT_BUTTON:    button = 1; break;
    default: button = mouse_event.action == OH_NATIVEXCOMPONENT_MOUSE_PRESS ||
                      mouse_event.action == OH_NATIVEXCOMPONENT_MOUSE_RELEASE ? 1 : 0; break;
  }

  GdkOHOSMouseType type;
  switch (mouse_event.action) {
    case OH_NATIVEXCOMPONENT_MOUSE_PRESS:   type = GDK_OHOS_MOUSE_BUTTON_PRESS; break;
    case OH_NATIVEXCOMPONENT_MOUSE_RELEASE: type = GDK_OHOS_MOUSE_BUTTON_RELEASE; break;
    case OH_NATIVEXCOMPONENT_MOUSE_MOVE:
    case OH_NATIVEXCOMPONENT_MOUSE_NONE:    type = GDK_OHOS_MOUSE_MOTION; break;
    case OH_NATIVEXCOMPONENT_MOUSE_CANCEL:  return; // 无对应 GDK 语义, 丢弃
    default: return;
  }

  // 去重 (状态机, steady_clock): 触摸 tap 的合成 mouse 左键回调。
  // 只去重 button 1 (左键) —— 触摸只可能合成左键; 中/右/侧键来自硬件
  // 鼠标, 不可能是触摸副本, 必须放行。真实硬件鼠标不产生触摸事件,
  // dt 永远 >250ms, 必然放行。每个左键事件打一行完整诊断, 下次日志
  // 可直接读出每次 press 的判定依据 (dt/dist/DROP|PASS)。
  if ((type == GDK_OHOS_MOUSE_BUTTON_PRESS || type == GDK_OHOS_MOUSE_BUTTON_RELEASE) &&
      button == 1) {
    int64_t mono_now =
        (int64_t)std::chrono::steady_clock::now().time_since_epoch().count();
    int64_t dt_ns = mono_now - g_last_touch_mono_ns.load(std::memory_order_relaxed);
    double dx = (double)mouse_event.x - (double)g_last_touch_x.load(std::memory_order_relaxed);
    double dy = (double)mouse_event.y - (double)g_last_touch_y.load(std::memory_order_relaxed);
    double dist2 = dx * dx + dy * dy;
    bool is_dup = (dt_ns >= 0) && (dt_ns <= 250000000LL) && (dist2 <= 400.0);
    OH_LOG_INFO_JS("mouse btn1 %{public}s x=%{public}d y=%{public}d dt_touch=%{public}lldms dist2=%{public}d -> %{public}s",
                   type == GDK_OHOS_MOUSE_BUTTON_PRESS ? "press" : "release",
                   (int)mouse_event.x, (int)mouse_event.y,
                   (long long)(dt_ns / 1000000), (int)(dist2 + 0.5),
                   is_dup ? "DROP(dup of touch)" : "PASS");
    if (is_dup) return;
  }

  // monitor scale=1: XComponent 与 GDK toplevel 同坐标系, 直接透传。
  // 必须按主窗口 native_window 定向: 无 target 时 GDK 取 newest mapped
  // toplevel, 子窗口打开期间主窗口的鼠标/侧键会被误路由到子窗口。
  if (g_gdk_inject_mouse_target && g_native_window) {
    g_gdk_inject_mouse_target(g_ohos_display, g_native_window, type, button,
                              (double)mouse_event.x, (double)mouse_event.y,
                              time_ms);
  } else {
    g_gdk_inject_mouse(g_ohos_display, type, button,
                       (double)mouse_event.x, (double)mouse_event.y, time_ms);
  }
}

/* 鼠标滚轮转发: XComponent 原生鼠标回调没有滚轮事件, 由 ArkTS
 * onAxisEvent 取 getVerticalAxisValue/getHorizontalAxisValue 后经此注入。
 * 按 surfaceId 定向到对应窗口 (主窗口传空串 → g_native_window)。 */
void firefox_bridge_inject_scroll(const char *aSurfaceId, double x, double y,
                                  double vertical, double horizontal) {
  if (!atomic_load(&g_ready) || g_ohos_display == nullptr) return;
  if (g_gdk_inject_mouse_target == nullptr) return;

  void *target_nw = g_native_window;
  if (aSurfaceId != nullptr && aSurfaceId[0] != '\0') {
    FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
    if (e == nullptr && g_sub_surface_count == 1) {
      e = &g_sub_surfaces[0];
    }
    if (e != nullptr && e->nw != nullptr) {
      target_nw = e->nw;
    }
  }
  if (target_nw == nullptr) return;

  unsigned int time_ms = (unsigned int)(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  OH_LOG_INFO_JS("inject_scroll: id=%{public}s x=%{public}.1f y=%{public}.1f v=%{public}.2f h=%{public}.2f",
                 aSurfaceId != nullptr ? aSurfaceId : "", x, y, vertical, horizontal);

  /* ArkUI 轴值: 正值 = 滚轮向上/向左 (与 uinput 正值为向后滚动一致)。 */
  if (vertical != 0.0) {
    GdkOHOSMouseType vt = vertical > 0.0 ? GDK_OHOS_MOUSE_SCROLL_UP
                                         : GDK_OHOS_MOUSE_SCROLL_DOWN;
    g_gdk_inject_mouse_target(g_ohos_display, target_nw, vt, 0, x, y, time_ms);
  }
  if (horizontal != 0.0) {
    GdkOHOSMouseType ht = horizontal > 0.0 ? GDK_OHOS_MOUSE_SCROLL_LEFT
                                           : GDK_OHOS_MOUSE_SCROLL_RIGHT;
    g_gdk_inject_mouse_target(g_ohos_display, target_nw, ht, 0, x, y, time_ms);
  }
}

// ---- 软键盘 (native IME) 通道 ----
//
// OHOS 屏幕键盘不走 XComponent onKeyEvent (那只收物理键), 走系统 IME
// 服务: 注册 TextEditorProxy 回调 + OH_InputMethodController_Attach,
// 之后软键盘敲出的字经 InsertText 回调回来。文本转成 Unicode keyval
// (0x01000000 + codepoint) 注入 GDK, 复用现有 inject_key 通路 —— Gecko
// 侧 nsGtkKeyUtils 的 !MOZ_X11 分支已补丁: Unicode keyval 直接解码为
// 码点 (ASCII keyval 也直映), 因此软键盘/硬件键盘都能产出字符。
//
// libohinputmethod.so 系统库, dlopen 加载 (不 link-time 依赖, 与
// libxul 同样的 LIFECYCLE_TIMEOUT 防护)。attach 需在主线程 (NAPI 层
// setImeConfig 由 EntryAbility 主线程调用), 回调也在主线程触发。

namespace {

struct ImeApi {
  // TextEditorProxy
  void* (*CreateProxy)(void);
  void (*DestroyProxy)(void*);
  void (*SetGetTextConfig)(void* proxy, void (*cb)(void*, void*));
  void (*SetInsertText)(void* proxy, void (*cb)(void*, const unsigned short*, size_t));
  void (*SetDeleteBackward)(void* proxy, void (*cb)(void*, int32_t));
  void (*SetDeleteForward)(void* proxy, void (*cb)(void*, int32_t));
  void (*SetSendEnterKey)(void* proxy, void (*cb)(void*, int32_t));
  void (*SetSendKeyboardStatus)(void* proxy, void (*cb)(void*, int32_t));
  // BUG-037: attach 要求 TextEditorProxy 注册全部回调, 缺任一个 ImsaKit
  // 都报 invalid parameter (rc=12802000)。
  void (*SetMoveCursor)(void* proxy, void (*cb)(void*, int32_t));
  void (*SetHandleSetSelection)(void* proxy, void (*cb)(void*, int32_t, int32_t));
  void (*SetHandleExtendAction)(void* proxy, void (*cb)(void*, int32_t));
  void (*SetGetLeftTextOfCursor)(void* proxy, void (*cb)(void*, int32_t, unsigned short*, size_t*));
  void (*SetGetRightTextOfCursor)(void* proxy, void (*cb)(void*, int32_t, unsigned short*, size_t*));
  int32_t (*SetGetTextIndexAtCursor)(void* proxy, int32_t (*cb)(void*));
  int32_t (*SetReceivePrivateCommand)(void* proxy, int32_t (*cb)(void*, void**, size_t));
  int32_t (*SetSetPreviewText)(void* proxy, int32_t (*cb)(void*, const unsigned short*, size_t, int32_t, int32_t));
  int32_t (*SetFinishTextPreview)(void* proxy, int32_t (*cb)(void*));
  // AttachOptions / TextConfig
  void* (*CreateOptions)(bool show_keyboard);
  void (*DestroyOptions)(void*);
  int32_t (*SetConfigInputType)(void* config, int32_t type);
  int32_t (*SetConfigEnterKey)(void* config, int32_t type);
  int32_t (*SetConfigWindowId)(void* config, int32_t window_id);
  // Controller / InputMethodProxy
  int32_t (*Attach)(void* proxy, void* options, void** out_ime_proxy);
  int32_t (*Detach)(void* ime_proxy);
  int32_t (*ShowKeyboard)(void* ime_proxy);
  int32_t (*HideKeyboard)(void* ime_proxy);
};

ImeApi g_ime_api;
void*  g_ime_lib = nullptr;
void*  g_ime_proxy = nullptr;        // TextEditorProxy (attach 后由 controller 持有)
void*  g_ime_client = nullptr;       // InputMethodProxy
std::atomic<int32_t> g_ime_window_id{0};
std::atomic<bool>    g_ime_attached{false};
std::atomic<bool>    g_ime_visible{false};

// 注入单个 keyval (press/release 对由调用方控制)。IME/Back 键专用,
// 不走 dispatch_key_event 的 OHOS KeyCode 映射。
static void ime_inject_keyval(unsigned int keyval, unsigned int state, bool press) {
  if (!g_gdk_inject_key || !g_ohos_display) return;
  unsigned int time_ms = (unsigned int)(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  g_gdk_inject_key(g_ohos_display, keyval, (unsigned short)(keyval & 0xffff),
                   press, state, time_ms);
}

static void ime_inject_char(uint32_t codepoint) {
  if (codepoint < 0x20 || codepoint > 0x10FFFF) return;
  unsigned int kv = 0x01000000u + codepoint;  // Unicode keysym
  ime_inject_keyval(kv, 0, true);
  ime_inject_keyval(kv, 0, false);
}

// IME 回调: 软键盘敲出的字 (UTF-16, 含 surrogate pair) → 逐码点注入
static void ImeOnInsertText(void* /*proxy*/, const unsigned short* text, size_t len) {
  if (!text || len == 0) return;
  size_t i = 0;
  while (i < len) {
    uint32_t cp = text[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len &&
        text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
      cp = 0x10000u + ((cp - 0xD800) << 10) + (text[i + 1] - 0xDC00);
      i += 2;
    } else {
      i += 1;
      if (cp >= 0xD800 && cp <= 0xDFFF) continue;  // 孤立 surrogate
    }
    ime_inject_char(cp);
  }
}

static void ImeOnDeleteBackward(void* /*proxy*/, int32_t length) {
  for (int32_t k = 0; k < length; k++) {
    ime_inject_keyval(0xff08 /* BackSpace */, 0, true);
    ime_inject_keyval(0xff08, 0, false);
  }
}

static void ImeOnDeleteForward(void* /*proxy*/, int32_t length) {
  for (int32_t k = 0; k < length; k++) {
    ime_inject_keyval(0xffff /* Delete */, 0, true);
    ime_inject_keyval(0xffff, 0, false);
  }
}

static void ImeOnSendEnterKey(void* /*proxy*/, int32_t /*enter_key_type*/) {
  ime_inject_keyval(0xff0d /* Return */, 0, true);
  ime_inject_keyval(0xff0d, 0, false);
}

static void ImeOnGetTextConfig(void* /*proxy*/, void* config) {
  // 地址栏语义: URL 输入, 回车键 = GO (触发加载)
  if (g_ime_api.SetConfigInputType) g_ime_api.SetConfigInputType(config, 6 /*IME_URL*/);
  if (g_ime_api.SetConfigEnterKey)  g_ime_api.SetConfigEnterKey(config, 2 /*IME_GO*/);
  // 必须带 windowId: 系统 IME 靠它定位弹出的窗口, 缺省 (0) 时部分系统版本
  // 会拒绝显示键盘 (键盘不弹出/ShowKeyboard 报错), 且 attach 表面成功。
  if (g_ime_api.SetConfigWindowId)
    g_ime_api.SetConfigWindowId(config, g_ime_window_id.load(std::memory_order_relaxed));
}

static void ImeOnKeyboardStatus(void* /*proxy*/, int32_t status) {
  g_ime_visible.store(status != 0, std::memory_order_relaxed);
  OH_LOG_INFO_JS("IME keyboard status=%{public}d", status);
}

// BUG-037: attach 要求全部回调就位, 这些 MVP 空实现仅满足系统校验。
static void ImeOnMoveCursor(void* /*proxy*/, int32_t /*direction*/) {}
static void ImeOnHandleSetSelection(void* /*proxy*/, int32_t /*start*/, int32_t /*end*/) {}
static void ImeOnHandleExtendAction(void* /*proxy*/, int32_t /*action*/) {}
static void ImeOnGetLeftTextOfCursor(void* /*proxy*/, int32_t /*number*/,
                                     unsigned short* /*text*/, size_t* length) {
  if (length) *length = 0;
}
static void ImeOnGetRightTextOfCursor(void* /*proxy*/, int32_t /*number*/,
                                      unsigned short* /*text*/, size_t* length) {
  if (length) *length = 0;
}
static int32_t ImeOnGetTextIndexAtCursor(void* /*proxy*/) { return 0; }
static int32_t ImeOnReceivePrivateCommand(void* /*proxy*/, void** /*cmd*/, size_t /*size*/) { return 0; }
static int32_t ImeOnSetPreviewText(void* /*proxy*/, const unsigned short* /*text*/,
                                   size_t /*length*/, int32_t /*start*/, int32_t /*end*/) { return 0; }
static int32_t ImeOnFinishTextPreview(void* /*proxy*/) { return 0; }

}  // namespace

bool firefox_bridge_set_ime_config(int32_t window_id) {
  g_ime_window_id.store(window_id, std::memory_order_relaxed);
  // BUG-037 物理键: 常驻 IME 会话会把窗口按键优先路由进 IME 管线 —— 焦点
  // 已确认落在 XComponent (AceFocus onFocus) 而 onKeyEvent 仍收不到。改为
  // 懒 attach: 启动只记录 windowId, 开软键盘才 attach, 关闭即 Detach。
  OH_LOG_INFO_JS("IME: 懒 attach 模式, window_id=%{public}d (启动不 attach)",
                 window_id);
  return true;
}

// BUG-037: attach (含 dlopen/回调注册), 由 set_ime_visible(true) 按需调用。
static bool ImeEnsureAttached(void) {
  if (g_ime_attached.load(std::memory_order_relaxed) && g_ime_client) {
    return true;
  }

  if (!g_ime_lib) {
    g_ime_lib = dlopen("libohinputmethod.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_ime_lib) {
      OH_LOG_ERROR_JS("IME: dlopen libohinputmethod.so 失败: %{public}s", dlerror());
      return false;
    }
    auto S = [](const char* n) { return dlsym(g_ime_lib, n); };
    g_ime_api.CreateProxy            = (decltype(g_ime_api.CreateProxy))S("OH_TextEditorProxy_Create");
    g_ime_api.DestroyProxy           = (decltype(g_ime_api.DestroyProxy))S("OH_TextEditorProxy_Destroy");
    g_ime_api.SetGetTextConfig       = (decltype(g_ime_api.SetGetTextConfig))S("OH_TextEditorProxy_SetGetTextConfigFunc");
    g_ime_api.SetInsertText          = (decltype(g_ime_api.SetInsertText))S("OH_TextEditorProxy_SetInsertTextFunc");
    g_ime_api.SetDeleteBackward      = (decltype(g_ime_api.SetDeleteBackward))S("OH_TextEditorProxy_SetDeleteBackwardFunc");
    g_ime_api.SetDeleteForward       = (decltype(g_ime_api.SetDeleteForward))S("OH_TextEditorProxy_SetDeleteForwardFunc");
    g_ime_api.SetSendEnterKey        = (decltype(g_ime_api.SetSendEnterKey))S("OH_TextEditorProxy_SetSendEnterKeyFunc");
    g_ime_api.SetSendKeyboardStatus  = (decltype(g_ime_api.SetSendKeyboardStatus))S("OH_TextEditorProxy_SetSendKeyboardStatusFunc");
    // BUG-037: attach 前必须注册全部回调, 否则 ImsaKit 报 invalid parameter。
    g_ime_api.SetMoveCursor          = (decltype(g_ime_api.SetMoveCursor))S("OH_TextEditorProxy_SetMoveCursorFunc");
    g_ime_api.SetHandleSetSelection  = (decltype(g_ime_api.SetHandleSetSelection))S("OH_TextEditorProxy_SetHandleSetSelectionFunc");
    g_ime_api.SetHandleExtendAction  = (decltype(g_ime_api.SetHandleExtendAction))S("OH_TextEditorProxy_SetHandleExtendActionFunc");
    g_ime_api.SetGetLeftTextOfCursor = (decltype(g_ime_api.SetGetLeftTextOfCursor))S("OH_TextEditorProxy_SetGetLeftTextOfCursorFunc");
    g_ime_api.SetGetRightTextOfCursor= (decltype(g_ime_api.SetGetRightTextOfCursor))S("OH_TextEditorProxy_SetGetRightTextOfCursorFunc");
    g_ime_api.SetGetTextIndexAtCursor= (decltype(g_ime_api.SetGetTextIndexAtCursor))S("OH_TextEditorProxy_SetGetTextIndexAtCursorFunc");
    g_ime_api.SetReceivePrivateCommand=(decltype(g_ime_api.SetReceivePrivateCommand))S("OH_TextEditorProxy_SetReceivePrivateCommandFunc");
    g_ime_api.SetSetPreviewText      = (decltype(g_ime_api.SetSetPreviewText))S("OH_TextEditorProxy_SetSetPreviewTextFunc");
    g_ime_api.SetFinishTextPreview   = (decltype(g_ime_api.SetFinishTextPreview))S("OH_TextEditorProxy_SetFinishTextPreviewFunc");
    g_ime_api.CreateOptions          = (decltype(g_ime_api.CreateOptions))S("OH_AttachOptions_Create");
    g_ime_api.DestroyOptions         = (decltype(g_ime_api.DestroyOptions))S("OH_AttachOptions_Destroy");
    g_ime_api.SetConfigInputType     = (decltype(g_ime_api.SetConfigInputType))S("OH_TextConfig_SetInputType");
    g_ime_api.SetConfigEnterKey      = (decltype(g_ime_api.SetConfigEnterKey))S("OH_TextConfig_SetEnterKeyType");
    g_ime_api.SetConfigWindowId      = (decltype(g_ime_api.SetConfigWindowId))S("OH_TextConfig_SetWindowId");
    g_ime_api.Attach                 = (decltype(g_ime_api.Attach))S("OH_InputMethodController_Attach");
    g_ime_api.Detach                 = (decltype(g_ime_api.Detach))S("OH_InputMethodController_Detach");
    g_ime_api.ShowKeyboard           = (decltype(g_ime_api.ShowKeyboard))S("OH_InputMethodProxy_ShowKeyboard");
    g_ime_api.HideKeyboard           = (decltype(g_ime_api.HideKeyboard))S("OH_InputMethodProxy_HideKeyboard");
    if (!g_ime_api.Attach || !g_ime_api.CreateProxy || !g_ime_api.SetInsertText) {
      OH_LOG_ERROR_JS("IME: libohinputmethod.so 符号缺失 (Attach=%{public}p)",
                      (void*)g_ime_api.Attach);
      return false;
    }
  }

  if (!g_ime_proxy) {
    g_ime_proxy = g_ime_api.CreateProxy();
    if (!g_ime_proxy) return false;
    g_ime_api.SetGetTextConfig(g_ime_proxy, ImeOnGetTextConfig);
    g_ime_api.SetInsertText(g_ime_proxy, ImeOnInsertText);
    g_ime_api.SetDeleteBackward(g_ime_proxy, ImeOnDeleteBackward);
    g_ime_api.SetDeleteForward(g_ime_proxy, ImeOnDeleteForward);
    g_ime_api.SetSendEnterKey(g_ime_proxy, ImeOnSendEnterKey);
    g_ime_api.SetSendKeyboardStatus(g_ime_proxy, ImeOnKeyboardStatus);
    if (g_ime_api.SetMoveCursor)           g_ime_api.SetMoveCursor(g_ime_proxy, ImeOnMoveCursor);
    if (g_ime_api.SetHandleSetSelection)   g_ime_api.SetHandleSetSelection(g_ime_proxy, ImeOnHandleSetSelection);
    if (g_ime_api.SetHandleExtendAction)   g_ime_api.SetHandleExtendAction(g_ime_proxy, ImeOnHandleExtendAction);
    if (g_ime_api.SetGetLeftTextOfCursor)  g_ime_api.SetGetLeftTextOfCursor(g_ime_proxy, ImeOnGetLeftTextOfCursor);
    if (g_ime_api.SetGetRightTextOfCursor) g_ime_api.SetGetRightTextOfCursor(g_ime_proxy, ImeOnGetRightTextOfCursor);
    if (g_ime_api.SetGetTextIndexAtCursor) g_ime_api.SetGetTextIndexAtCursor(g_ime_proxy, ImeOnGetTextIndexAtCursor);
    if (g_ime_api.SetReceivePrivateCommand) g_ime_api.SetReceivePrivateCommand(g_ime_proxy, ImeOnReceivePrivateCommand);
    if (g_ime_api.SetSetPreviewText)       g_ime_api.SetSetPreviewText(g_ime_proxy, ImeOnSetPreviewText);
    if (g_ime_api.SetFinishTextPreview)    g_ime_api.SetFinishTextPreview(g_ime_proxy, ImeOnFinishTextPreview);
  }

  void* options = g_ime_api.CreateOptions(false /*show_keyboard*/);
  int32_t rc = g_ime_api.Attach(g_ime_proxy, options, &g_ime_client);
  // rc=12802000 (IME_ERR_NULL_POINTER) 时需知道哪个参数为空: 逐个打印。
  OH_LOG_INFO_JS("IME attach 参数: proxy=%{public}p options=%{public}p out=%{public}p",
                 g_ime_proxy, options, &g_ime_client);
  if (g_ime_api.DestroyOptions) g_ime_api.DestroyOptions(options);
  g_ime_attached.store(rc == 0, std::memory_order_relaxed);
  OH_LOG_INFO_JS("IME attach: window_id=%{public}d rc=%{public}d client=%{public}p",
                 g_ime_window_id.load(std::memory_order_relaxed), rc, g_ime_client);
  return rc == 0;
}

// BUG-158-33: IME 会话操作必须全部在 GTK 主循环线程执行 (hook 路径本来
// 就在那里; back 键/napi 路径从 UI 线程来, 经 post_ime_task 投递过去)。
// 在 UI 线程直接 Detach/Attach 会与 IME 系统回调线程竞争 → 堆损坏 →
// GDK 事件队列 SIGSEGV (cppcrash 20261027122229961/123757565)。
static void ime_set_visible_impl(bool visible) {
  if (visible) {
    // 懒 attach: 第一次开软键盘才建立 IME 会话。
    if (!ImeEnsureAttached()) {
      OH_LOG_ERROR_JS("IME: attach 失败, 无法显示键盘");
      return;
    }
    int32_t rc = g_ime_api.ShowKeyboard(g_ime_client);
    if (rc != 0) {
      // BUG-158-33 (症状2): 窗口失焦期间系统使 IME 会话失效, 而
      // g_ime_attached 是乐观标志 → 死客户端上 ShowKeyboard 返回
      // rc=12800016, 键盘不弹 (真机 11:59:25.501 实测)。全量重置会话
      // 后重试 — 本函数只跑在 GTK 主循环线程 (见 post_ime_task), 与
      // 首次 attach 同线程, 无跨线程竞争。
      OH_LOG_INFO_JS("IME: show rc=%{public}d → 会话已失效, re-attach 重试", rc);
      g_ime_api.HideKeyboard(g_ime_client);  // 尽力而为
      g_ime_api.Detach(g_ime_client);
      g_ime_client = nullptr;
      g_ime_attached.store(false, std::memory_order_relaxed);
      if (!ImeEnsureAttached()) {
        OH_LOG_ERROR_JS("IME: re-attach 失败, 无法显示键盘");
        return;
      }
      rc = g_ime_api.ShowKeyboard(g_ime_client);
      OH_LOG_INFO_JS("IME: show keyboard retry rc=%{public}d", rc);
    }
    g_ime_visible.store(rc == 0, std::memory_order_relaxed);
    OH_LOG_INFO_JS("IME: show keyboard rc=%{public}d", rc);
  } else {
    // 关闭即 Detach: 释放 IME 会话, 恢复物理键直通 ArkUI 的通路。
    if (g_ime_attached.load(std::memory_order_relaxed) && g_ime_client) {
      g_ime_api.HideKeyboard(g_ime_client);  // 尽力而为
      int32_t rc = g_ime_api.Detach(g_ime_client);
      OH_LOG_INFO_JS("IME: detach rc=%{public}d (恢复物理键通路)", rc);
    }
    g_ime_client = nullptr;
    g_ime_attached.store(false, std::memory_order_relaxed);
    g_ime_visible.store(false, std::memory_order_relaxed);
  }
}

// BUG-158-33: IME 执行器 — 由 GDK 主循环 idle 回调 (data = &pending 状态)。
// 外部链接 (匹配文件顶部前向声明), 不能加 static。
void ime_task_cb(void *data) {
  ime_set_visible_impl(*static_cast<int *>(data) != 0);
}

static void ime_post_visible(bool visible) {
  if (g_gdk_post_ime_task && g_ohos_display) {
    // BUG-158-33: 无堆分配 — 待处理状态由 GDK C 侧持有, 主循环 idle 执行。
    // (不能用 new/lambda: Mozilla C++ 分配器符号未链接进 libffxbridge。)
    g_gdk_post_ime_task(g_ohos_display, visible ? 1 : 0);
  } else {
    // 符号缺失回退 (不应发生): 直接调用。
    ime_set_visible_impl(visible);
  }
}

void firefox_bridge_set_ime_visible(bool visible) {
  ime_post_visible(visible);
}

bool firefox_bridge_is_ime_visible(void) {
  return g_ime_visible.load(std::memory_order_relaxed);
}

// OHOS 系统返回键 (KeyCode 2) 处理: 由 dispatch_key_event 调用。
// 系统 onBackPress 已拦截 (Index.ets), 这里决定语义:
//   - 软键盘显示中 → 先关键盘 (与 Android 浏览器一致)
//   - 否则 → 注入 Alt+Left (Firefox 浏览器返回导航快捷键)
// Alt+Left 走 chrome XUL 的 webNavigation 快捷键, 不依赖 Gecko JS glue
// (FirefoxOHOSLoadURI 那条路目前不可用)。
static void ImeHandleBackKey() {
  if (g_ime_visible.load(std::memory_order_relaxed)) {
    firefox_bridge_set_ime_visible(false);
    return;
  }
  const unsigned int kAltMask = 0x08 /* GDK_MOD1_MASK */;
  OH_LOG_INFO_JS("back key → Alt+Left (Gecko back nav)");
  ime_inject_keyval(0xffe9 /* Alt_L  */, kAltMask, true);
  ime_inject_keyval(0xff51 /* Left   */, kAltMask, true);
  ime_inject_keyval(0xff51, kAltMask, false);
  ime_inject_keyval(0xffe9, kAltMask, false);
}

// ---- 键盘事件转发 (ArkTS onKeyEvent → NAPI sendKey → inject_key) ----
//
// XComponent 原生回调没有键盘通道, 键盘经 ArkTS 层转发:
// ArkTS KeyCode (OHOS 多模输入) → GDK keysym → inject_key。
// OHOS KeyCode 值取自 @ohos.multimodalInput.keyCode (API 版本已核对)。

// GDK keysyms (gdkkeysyms.h 值, 与 GTK3 一致)
#define GDK_KEY_BackSpace 0xff08
#define GDK_KEY_Tab       0xff09
#define GDK_KEY_Return    0xff0d
#define GDK_KEY_Escape    0xff1b
#define GDK_KEY_Home      0xff50
#define GDK_KEY_Left      0xff51
#define GDK_KEY_Up        0xff52
#define GDK_KEY_Right     0xff53
#define GDK_KEY_Down      0xff54
#define GDK_KEY_Page_Up   0xff55
#define GDK_KEY_Page_Down 0xff56
#define GDK_KEY_End       0xff57
#define GDK_KEY_space     0x0020
#define GDK_KEY_Shift_L   0xffe1
#define GDK_KEY_Shift_R   0xffe2
#define GDK_KEY_Control_L 0xffe3
#define GDK_KEY_Control_R 0xffe4
#define GDK_KEY_Alt_L     0xffe9
#define GDK_KEY_Alt_R     0xffea
#define GDK_KEY_plus      0x002b
#define GDK_KEY_minus     0x002d
#define GDK_KEY_comma     0x002c
#define GDK_KEY_period    0x002e
#define GDK_KEY_slash     0x002f
#define GDK_KEY_semicolon 0x003b
#define GDK_KEY_colon     0x003a
#define GDK_KEY_quoteright 0x0027
#define GDK_KEY_bracketleft 0x005b
#define GDK_KEY_bracketright 0x005d
#define GDK_KEY_backslash 0x005c
#define GDK_KEY_grave     0x0060
#define GDK_KEY_Insert    0xff63
#define GDK_KEY_Delete    0xffff
#define GDK_KEY_F1        0xffbe
#define GDK_KEY_F2        0xffbf
#define GDK_KEY_F3        0xffc0
#define GDK_KEY_F4        0xffc1
#define GDK_KEY_F5        0xffc2
#define GDK_KEY_F6        0xffc3
#define GDK_KEY_F7        0xffc4
#define GDK_KEY_F8        0xffc5
#define GDK_KEY_F9        0xffc6
#define GDK_KEY_F10       0xffc7
#define GDK_KEY_F11       0xffc8
#define GDK_KEY_F12       0xffc9
#define GDK_KEY_Caps_Lock 0xffe5
#define GDK_KEY_Meta_L    0xffe7
#define GDK_KEY_Meta_R    0xffe8
#define GDK_KEY_Menu      0xff67
#define GDK_KEY_Scroll_Lock 0xff14
#define GDK_KEY_Print     0xff61
#define GDK_KEY_Break     0xff6b
#define GDK_KEY_Num_Lock  0xff7f
#define GDK_KEY_KP_0      0xffb0
#define GDK_KEY_KP_1      0xffb1
#define GDK_KEY_KP_2      0xffb2
#define GDK_KEY_KP_3      0xffb3
#define GDK_KEY_KP_4      0xffb4
#define GDK_KEY_KP_5      0xffb5
#define GDK_KEY_KP_6      0xffb6
#define GDK_KEY_KP_7      0xffb7
#define GDK_KEY_KP_8      0xffb8
#define GDK_KEY_KP_9      0xffb9
#define GDK_KEY_KP_Divide 0xffaf
#define GDK_KEY_KP_Multiply 0xffaa
#define GDK_KEY_KP_Subtract 0xffad
#define GDK_KEY_KP_Add    0xffab
#define GDK_KEY_KP_Decimal 0xffae
#define GDK_KEY_KP_Separator 0xffac
#define GDK_KEY_KP_Enter  0xff8d
#define GDK_KEY_KP_Equal  0xffbd
#define GDK_KEY_apostrophe 0x0027
#define GDK_KEY_at        0x0040
#define GDK_KEY_equal     0x003d
#define GDK_KEY_Forward   0xff66
#define GDK_KEY_AudioPlay 0x1008ff14
#define GDK_KEY_AudioPause 0x1008ff31
#define GDK_KEY_AudioStop 0x1008ff15
#define GDK_KEY_Eject     0x1008ff2c

#define GDK_SHIFT_MASK 0x01
#define GDK_LOCK_MASK 0x02
#define GDK_CONTROL_MASK 0x04
#define GDK_MOD1_MASK 0x08

// BUG-158-47: 第三列 hw 是 X11 硬件键码 (firefox/widget/NativeKeyToDOMCodeName.inc
// 的 CODE_MAP_X11 值). 此前 hardware_keycode 被填成 keyval, 导致 Gecko 的
// ComputeDOMCodeNameIndex 按 X11 表查不到, event.code 变 "Unknown", PanelMultiView
// 的 switch(event.code) 全部落空, 方向键无法驱动菜单键盘导航. 现填真正的 X11 物理键码.
// BUG-158-95: 标点/小键盘/功能键的 OHOS KeyCode 必须与 SDK oh_key_code.h 一致
// (旧表整体错位: 2064 '/' 未映射、2044 '.' 变 '`'、Shift+字母/数字无法输入大写与
// 符号、PageUp/PageDown 未映射、字母/数字 DOM code 变 IntlRo 等).
struct KeyCodeSym { int code; unsigned int sym; unsigned short hw; };
static const KeyCodeSym kKeyMap[] = {
  /* 编辑/导航键 */
  {2054, GDK_KEY_Return, 0x24},    {2055, GDK_KEY_BackSpace, 0x16},
  {2049, GDK_KEY_Tab, 0x17},       {2050, GDK_KEY_space, 0x41},
  {2070, GDK_KEY_Escape, 0x09},
  {211, GDK_KEY_Escape, 0x09},     // KEYCODE_ESC（uitest keyEvent 211 / 部分面板派发）
  {2012, GDK_KEY_Up, 0x6F},        {2013, GDK_KEY_Down, 0x74},
  {2014, GDK_KEY_Left, 0x71},      {2015, GDK_KEY_Right, 0x72},
  {2081, GDK_KEY_Home, 0x6E},      // KEYCODE_MOVE_HOME
  {2082, GDK_KEY_End, 0x73},       // KEYCODE_MOVE_END
  {2083, GDK_KEY_Insert, 0x76},    // KEYCODE_INSERT
  {2071, GDK_KEY_Delete, 0x77},    // KEYCODE_FORWARD_DEL
  {2068, GDK_KEY_Page_Up, 0x70},   {2069, GDK_KEY_Page_Down, 0x75},
  /* 功能键: F11 = 浏览器全屏 (Linux 桌面习惯). OHOS 2090..2101. */
  {2090, GDK_KEY_F1, 0x43},  {2091, GDK_KEY_F2, 0x44},
  {2092, GDK_KEY_F3, 0x45},  {2093, GDK_KEY_F4, 0x46},
  {2094, GDK_KEY_F5, 0x47},  {2095, GDK_KEY_F6, 0x48},
  {2096, GDK_KEY_F7, 0x49},  {2097, GDK_KEY_F8, 0x4A},
  {2098, GDK_KEY_F9, 0x4B},  {2099, GDK_KEY_F10, 0x4C},
  {2100, GDK_KEY_F11, 0x5F}, {2101, GDK_KEY_F12, 0x60},
  /* 修饰键 */
  {2047, GDK_KEY_Shift_L, 0x32},   {2048, GDK_KEY_Shift_R, 0x3E},
  {2072, GDK_KEY_Control_L, 0x25}, {2073, GDK_KEY_Control_R, 0x69},
  {2045, GDK_KEY_Alt_L, 0x40},     {2046, GDK_KEY_Alt_R, 0x6C},
  {2074, GDK_KEY_Caps_Lock, 0x42}, {2075, GDK_KEY_Scroll_Lock, 0x4E},
  {2076, GDK_KEY_Meta_L, 0x85},    {2077, GDK_KEY_Meta_R, 0x86},
  {2067, GDK_KEY_Menu, 0x87},
  /* 标点符号 (SDK oh_key_code.h) */
  {2043, GDK_KEY_comma, 0x3B},     {2044, GDK_KEY_period, 0x3C},
  {2056, GDK_KEY_grave, 0x31},     {2057, GDK_KEY_minus, 0x14},
  {2058, GDK_KEY_equal, 0x15},     {2059, GDK_KEY_bracketleft, 0x22},
  {2060, GDK_KEY_bracketright, 0x23}, {2061, GDK_KEY_backslash, 0x33},
  {2062, GDK_KEY_semicolon, 0x2F}, {2063, GDK_KEY_apostrophe, 0x30},
  {2064, GDK_KEY_slash, 0x3D},     {2065, GDK_KEY_at, 0x0B},
  {2066, GDK_KEY_plus, 0x15},
  /* 小键盘 */
  {2102, GDK_KEY_Num_Lock, 0x4D},
  {2103, GDK_KEY_KP_0, 0x5A}, {2104, GDK_KEY_KP_1, 0x57},
  {2105, GDK_KEY_KP_2, 0x58}, {2106, GDK_KEY_KP_3, 0x59},
  {2107, GDK_KEY_KP_4, 0x53}, {2108, GDK_KEY_KP_5, 0x54},
  {2109, GDK_KEY_KP_6, 0x55}, {2110, GDK_KEY_KP_7, 0x4F},
  {2111, GDK_KEY_KP_8, 0x50}, {2112, GDK_KEY_KP_9, 0x51},
  {2113, GDK_KEY_KP_Divide, 0x6A}, {2114, GDK_KEY_KP_Multiply, 0x3F},
  {2115, GDK_KEY_KP_Subtract, 0x52}, {2116, GDK_KEY_KP_Add, 0x56},
  {2117, GDK_KEY_KP_Decimal, 0x5B}, {2118, GDK_KEY_KP_Separator, 0x81},
  {2119, GDK_KEY_KP_Enter, 0x68}, {2120, GDK_KEY_KP_Equal, 0x7D},
  /* 系统/媒体键 */
  {2079, GDK_KEY_Print, 0x6B}, {2080, GDK_KEY_Break, 0x7F},
  {2084, GDK_KEY_Forward, 0xA7}, {2085, GDK_KEY_AudioPlay, 0xAC},
  {2086, GDK_KEY_AudioPause, 0xAC}, {2087, GDK_KEY_AudioStop, 0xAE},
  {2088, GDK_KEY_Eject, 0xA9},
  {0, 0, 0}
};

static unsigned int KeyCodeToKeyval(int code) {
  for (int i = 0; kKeyMap[i].code; i++) {
    if (kKeyMap[i].code == code) return kKeyMap[i].sym;
  }
  // 字母 A(2017)~Z(2042) → GDK a..z; 数字 0(2000)~9(2009) → GDK 0..9
  if (code >= 2017 && code <= 2042) return (unsigned int)(0x0061 + (code - 2017));
  if (code >= 2000 && code <= 2009) return (unsigned int)(0x0030 + (code - 2000));
  return 0;
}

// BUG-158-47: 返回 X11 硬件键码; 0 表示不在表内 (退回 keyval).
static unsigned short KeyCodeToHardwareKeycode(int code) {
  for (int i = 0; kKeyMap[i].code; i++) {
    if (kKeyMap[i].code == code) return kKeyMap[i].hw;
  }
  // 字母/数字的 X11 物理键码 (CODE_MAP_X11 KeyA..KeyZ / Digit0..Digit9)
  if (code >= 2017 && code <= 2042) {
    static const unsigned char kX11Letters[26] = {
      0x26, 0x38, 0x36, 0x28, 0x1A, 0x29, 0x2A, 0x2B, 0x1F, 0x2C, 0x2D, 0x2E,
      0x3A, 0x39, 0x20, 0x21, 0x18, 0x1B, 0x27, 0x1C, 0x1E, 0x37, 0x19, 0x35,
      0x1D, 0x34
    };
    return kX11Letters[code - 2017];
  }
  if (code >= 2000 && code <= 2009) {
    static const unsigned char kX11Digits[10] = {
      0x13, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12
    };
    return kX11Digits[code - 2000];
  }
  return 0;
}

// BUG-158-95: OHOS 的 GDK keymap 是 identity, keyval 不会随 Shift/CapsLock
// 变化. 若不在桥内转换, Shift+a 仍注入小写 'a' (Gecko keypress charCode=0,
// 大写字母与 !@#$%^&*()_+{}|:"<>?~ 等符号完全无法输入). 按 US 布局转换.
static unsigned int ApplyShiftCaps(unsigned int keyval, bool shift, bool caps) {
  if (keyval >= 'a' && keyval <= 'z') {
    bool upper = shift != caps;
    return upper ? (keyval - 0x20) : keyval;
  }
  if (!shift) return keyval;
  if (keyval >= '0' && keyval <= '9') {
    static const unsigned int kShiftDigits[10] = {
      ')', '!', '@', '#', '$', '%', '^', '&', '*', '('
    };
    return kShiftDigits[keyval - '0'];
  }
  switch (keyval) {
    case '-': return '_';
    case '=': return '+';
    case '[': return '{';
    case ']': return '}';
    case '\\': return '|';
    case ';': return ':';
    case '\'': return '"';
    case '`': return '~';
    case ',': return '<';
    case '.': return '>';
    case '/': return '?';
    default: return keyval;
  }
}

// BUG-037: 修饰键状态在桥内跟踪（主窗口 native key 回调与子窗口 ArkTS
// onKeyEvent 共用；同一时刻只有一个窗口有键盘焦点）。
static bool g_nat_shift = false, g_nat_ctrl = false, g_nat_alt = false;
static bool g_nat_caps = false;

// 系统返回键 (KeyCode 2) 专用入口: 由 ArkTS onBackPress 调用 (系统返回键
// 不走 XComponent onKeyEvent)。见 ImeHandleBackKey。
void firefox_bridge_handle_back() {
  ImeHandleBackKey();
}

// 最大化/还原: ArkUI 只改 XComponent 的布局尺寸, surface 本身不重建,
// onSurfaceChanged 不触发 —— GDK 一直用旧几何, 于是"还原不生效"(窗口仍按
// 最大化尺寸渲染) 且 popup 锚点/命中测试用错坐标系。ArkTS 用 onAreaChange
// 上报新布局尺寸, 这里转发到 GDK 的 notify_resize。
void firefox_bridge_notify_layout_size(int width, int height) {
  if (width <= 0 || height <= 0) return;
  if (!atomic_load(&g_ready) || !g_gdk_notify_resize || !g_ohos_display) return;
  g_gdk_notify_resize(g_ohos_display, width, height);
}

static void DispatchKeyEventInternal(int keycode, int action, bool shift,
                                     bool ctrl, bool alt, void *target_nw) {
  // BUG-158-34: surface 销毁/重建过渡期拒绝注入 (同 dispatch_touch_event)。
  if (!atomic_load(&g_ready) || !g_gdk_inject_key || !g_ohos_display) return;

  // 返回键 (2): 只处理按下; 语义见 ImeHandleBackKey
  if (keycode == 2) {
    if (action == 0) ImeHandleBackKey();
    return;
  }

  /* BUG-158-95: CapsLock 在桥内维护锁存状态并消费（identity keymap 下
   * Gecko 不跟踪锁存）；Shift/CapsLock 按 US 布局转换 keyval。 */
  if (keycode == 2074) {
    if (action == 0) {
      g_nat_caps = !g_nat_caps;
      OH_LOG_INFO_JS("caps_lock: %{public}s", g_nat_caps ? "on" : "off");
    }
    return;
  }

  unsigned int keyval = KeyCodeToKeyval(keycode);
  if (keyval == 0) {
    OH_LOG_WARN_JS("dispatch_key: 未知 KeyCode %{public}d (action=%{public}d)", keycode, action);
    return;
  }
  keyval = ApplyShiftCaps(keyval, shift, g_nat_caps);

  /* 多 Surface 阶段 11: F11 统一在 bridge 拦截。单进程嵌入下 content
   * 焦点时 Gecko 的 chrome XUL key 收不到 F11（click chrome 才有效），
   * 因此直接切 chrome 窗口的 window.fullScreen：退出与进入行为一致，
   * 不依赖焦点；GDK 侧把动作投递到 GTK 主循环执行。 */
  if (keyval == 0xffc8) {
    if (action == 0) {
      void *nw = target_nw != nullptr ? target_nw : g_native_window;
      if (g_gdk_toggle_fullscreen_for_nw != nullptr && g_ohos_display != nullptr &&
          nw != nullptr) {
        g_gdk_toggle_fullscreen_for_nw(g_ohos_display, nw);
      }
    }
    return;
  }

  /* 多 Surface 阶段 14: Esc 退出浏览器全屏（Linux/Firefox 习惯）。仅当
   * 目标窗口处于全屏时拦截；其它场景（关菜单/停止加载）照常注入。 */
  if (keyval == 0xff1b) {
    void *nw = target_nw != nullptr ? target_nw : g_native_window;
    if (action == 0 && g_gdk_is_fullscreen_for_nw != nullptr &&
        g_gdk_toggle_fullscreen_for_nw != nullptr && g_ohos_display != nullptr &&
        nw != nullptr && g_gdk_is_fullscreen_for_nw(g_ohos_display, nw)) {
      g_gdk_toggle_fullscreen_for_nw(g_ohos_display, nw);
      return;
    }
  }

  /* 多 Surface 阶段 14/16: Alt+F10（GNOME）最大化/还原；部分环境 Alt
   * 修饰事件不下发，Ctrl+F10 作为等价快捷键兜底。按目标窗口分发到
   * ArkTS 主窗口 maximize/restore 或子窗口 onSubMaximize。 */
  if (keyval == 0xffc7 && !shift && (alt || ctrl)) {
    if (action == 0) {
      void *nw = target_nw != nullptr ? target_nw : g_native_window;
      EmitToggleMaximizeForNw(nw);
    }
    return;
  }

  /* 多 Surface 阶段 21: F9 最小化（GNOME 用 Alt+F9）。修饰键事件
   * 在部分环境（uitest/某些输入法）不下发，因此不要求修饰键：F9 直接
   * 最小化；Alt+F9 在修饰键正常派发时走同一路径。 */
  if (keyval == 0xffc6 && !shift && !ctrl && !alt) {
    if (action == 0) {
      void *nw = target_nw != nullptr ? target_nw : g_native_window;
      EmitMinimizeForNw(nw);
    }
    return;
  }

  /* 多 Surface 阶段 23: Ctrl+F 查找栏。嵌入下单进程 content 焦点时
   * chrome XUL key 收不到（与 F11/F5 同因）；经 nsICommandManager
   * doCommand 直接执行 chrome 命令（焦点无关）。 */
  if ((keyval == 0x0066 || keyval == 0x0046) && ctrl && !alt && !shift) {
    if (action == 0) {
      void *nw = target_nw != nullptr ? target_nw : g_native_window;
      if (g_gdk_do_command_for_nw != nullptr && g_ohos_display != nullptr &&
          nw != nullptr) {
          g_gdk_do_command_for_nw(g_ohos_display, nw, "cmd_find");
        }
    }
    return;
  }

  /* 多 Surface 阶段 22: Ctrl++/Ctrl+-/Ctrl+0 页面缩放（主/子窗口、
   * 任意焦点）。桌面习惯：Ctrl+= 放大、Ctrl+- 缩小、Ctrl+0 还原 100%。
   * Shift+= 经 ApplyShiftCaps 变成 '+'，同样按放大处理。 */
  if (ctrl && !alt &&
      (keyval == GDK_KEY_equal || keyval == GDK_KEY_plus ||
       keyval == GDK_KEY_minus || keyval == GDK_KEY_0)) {
    if (action == 0) {
      void *nw = target_nw != nullptr ? target_nw : g_native_window;
      float delta = 0.0f;
      if (keyval == GDK_KEY_equal || keyval == GDK_KEY_plus) {
        delta = 0.1f;
      } else if (keyval == GDK_KEY_minus) {
        delta = -0.1f;
      } else {
        /* Ctrl+0：还原 100%（GDK reset 导出，delta=-2.0f 哨兵）。 */
        if (g_gdk_zoom_reset_for_nw != nullptr && g_ohos_display != nullptr &&
            nw != nullptr) {
          g_gdk_zoom_reset_for_nw(g_ohos_display, nw);
        }
        return;
      }
      if (g_gdk_zoom_for_nw != nullptr && g_ohos_display != nullptr &&
          nw != nullptr) {
        g_gdk_zoom_for_nw(g_ohos_display, nw, delta);
      }
    }
    return;
  }

  /* 多 Surface 阶段 17: F5 按目标窗口重载（主/子窗口、任意焦点）。
   * 单进程嵌入下 content 焦点时 chrome XUL key 收不到 F5。 */
  if (keyval == 0xffc2 && !ctrl && !alt && !shift) {
    if (action == 0) {
      void *nw = target_nw != nullptr ? target_nw : g_native_window;
      if (g_gdk_reload_for_nw != nullptr && g_ohos_display != nullptr &&
          nw != nullptr) {
        g_gdk_reload_for_nw(g_ohos_display, nw);
      }
    }
    return;
  }

  /* 多 Surface 阶段 17: Ctrl+Q 退出应用（与 Linux Firefox 一致）。 */
  if ((keyval == 0x0071 || keyval == 0x0051) && ctrl && !alt && !shift) {
    if (action == 0) {
      EmitQuitEvent();
    }
    return;
  }

  unsigned int state = 0;
  if (shift) state |= GDK_SHIFT_MASK;
  if (g_nat_caps) state |= GDK_LOCK_MASK;
  if (ctrl)  state |= GDK_CONTROL_MASK;
  if (alt)   state |= GDK_MOD1_MASK;
  // 自身键按下期间也置位对应 modifier (GTK 预期)
  if (keyval == GDK_KEY_Shift_L || keyval == GDK_KEY_Shift_R) state |= GDK_SHIFT_MASK;
  else if (keyval == GDK_KEY_Control_L || keyval == GDK_KEY_Control_R) state |= GDK_CONTROL_MASK;
  else if (keyval == GDK_KEY_Alt_L || keyval == GDK_KEY_Alt_R) state |= GDK_MOD1_MASK;

  // action: 0=down 1=up (与 ArkTS KeyType 约定一致, 由 NAPI 层传入)
  unsigned int time_ms = (unsigned int)(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  // BUG-158-47: hardware_keycode 填 X11 物理键码 (ComputeDOMCodeNameIndex 按此查表
  // 得 event.code); 不在表内退回 keyval (字母/数字, 维持原行为).
  unsigned short hw = KeyCodeToHardwareKeycode(keycode);
  if (hw == 0) hw = (unsigned short)keyval;
  if (target_nw != nullptr && g_gdk_inject_key_target) {
    g_gdk_inject_key_target(g_ohos_display, target_nw, keyval, hw,
                            action == 0, state, time_ms);
  } else {
    g_gdk_inject_key(g_ohos_display, keyval, hw, action == 0, state, time_ms);
  }
  // BUG-158-47 diagnostics: pull the backend's key routing trace into hilog.
  // BUG-158-103: 诊断用 key_trace 缓冲由 g_snprintf 填充, 尾部字符串
  // (tls/tree) 可能超长触发 glib g_snprintf abort (SIGABRT)。仅在显式
  // 诊断开关下启用, 且给 8KB 余量避免截断断言。
  if (g_gdk_key_trace && getenv("FFX_KEY_TRACE")) {
    char kb[8192] = {0};
    g_gdk_key_trace(kb, sizeof(kb));
    if (kb[0]) {
      OH_LOG_INFO_JS("key_trace: %{public}s", kb);
    }
  }
}

void firefox_bridge_dispatch_key_event(int keycode, int action, bool shift,
                                       bool ctrl, bool alt) {
  DispatchKeyEventInternal(keycode, action, shift, ctrl, alt, nullptr);
}

/* 多 Surface 阶段 4b: 子窗口 ArkTS onKeyEvent 入口。修饰键状态与主窗口
 * native key 共用；事件按 surfaceId 定向到该子窗口自己的 toplevel。 */
void firefox_bridge_inject_sub_key(const char *aSurfaceId, int keycode,
                                   int action) {
  if (g_ohos_display == nullptr) {
    return;
  }
  FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
  if (e == nullptr && g_sub_surface_count == 1) {
    e = &g_sub_surfaces[0];
  }
  if (e == nullptr || e->nw == nullptr) {
    OH_LOG_WARN_JS("inject_sub_key: no surface for id=%{public}s",
                   aSurfaceId ? aSurfaceId : "?");
    return;
  }
  bool is_down = (action == 0);
  switch (keycode) {
    case 2047: case 2048: g_nat_shift = is_down; break;
    case 2072: case 2073: g_nat_ctrl = is_down; break;
    case 2045: case 2046: g_nat_alt = is_down; break;
    default: break;
  }
  OH_LOG_INFO_JS("sub_key: id=%{public}s code=%{public}d action=%{public}d",
                 aSurfaceId ? aSurfaceId : "?", keycode, action);
  DispatchKeyEventInternal(keycode, action, g_nat_shift, g_nat_ctrl, g_nat_alt,
                           e->nw);
}

/* 阶段 14: 子窗口 ArkTS 组合键（Alt+F10 等）。ArkTS onKeyEvent 对
 * modifier-only 事件不稳定（Alt 可能不下发），因此由 KeyEvent.
 * getModifierKeyState 读取状态并随主键一并传入；这里直接用该状态分发，
 * 不改动主窗口 native 路径共享的 g_nat_* 全局。 */
void firefox_bridge_inject_sub_key_mods(const char *aSurfaceId, int keycode,
                                        int action, int shift, int ctrl,
                                        int alt) {
  void *target_nw = nullptr;
  if (g_ohos_display == nullptr) {
    return;
  }
  FfxSubSurfaceEntry *e = find_sub_surface(aSurfaceId);
  if (e == nullptr && g_sub_surface_count == 1) {
    e = &g_sub_surfaces[0];
  }
  if (e == nullptr || e->nw == nullptr) {
    OH_LOG_WARN_JS("inject_sub_key_mods: no surface for id=%{public}s",
                   aSurfaceId ? aSurfaceId : "?");
    return;
  }
  target_nw = e->nw;
  DispatchKeyEventInternal(keycode, action, shift != 0, ctrl != 0, alt != 0,
                           target_nw);
}

// BUG-037: 原生键事件入口 (XComponent RegisterKeyEventCallback)。
// ArkTS onKeyEvent 对主窗口 XComponent 从不触发, 原生回调不经过 ArkTS。
void firefox_bridge_dispatch_native_key_event(int keycode, int action) {
  // 先更新修饰键跟踪 (Down/Up 都要处理, 避免状态卡死)
  bool is_down = (action == 0);
  switch (keycode) {
    case 2047: case 2048: g_nat_shift = is_down; break;
    case 2072: case 2073: g_nat_ctrl = is_down; break;
    case 2045: case 2046: g_nat_alt = is_down; break;
    default: break;
  }
  OH_LOG_INFO_JS("native_key: code=%{public}d action=%{public}d", keycode, action);
  firefox_bridge_dispatch_key_event(keycode, action, g_nat_shift, g_nat_ctrl, g_nat_alt);
}

// ============================================================
// Navigation control - 对接 Gecko
// ============================================================

// 手机形态切换: 运行时更新 user.js / userChrome.css, 使旋转屏幕、
// 折叠屏展开/折叠、平板/手机形态切换无需重启即可生效 (BUG-158-102)。
void firefox_bridge_set_phone_mode(bool enabled, float dpr) {
  bool changed = (atomic_load(&g_phone_mode) != enabled);
  atomic_store(&g_phone_mode, enabled);
  int milli = (int)(dpr * 1000.0f + 0.5f);
  if (milli < 500) milli = 500;
  if (milli > 5000) milli = 5000;
  bool dpr_changed = (atomic_load(&g_phone_dpr_milli) != milli);
  atomic_store(&g_phone_dpr_milli, milli);
  OH_LOG_INFO_JS("set_phone_mode: enabled=%{public}d dpr=%{public}.2f",
                 enabled ? 1 : 0, milli / 1000.0f);
  if (!changed && !dpr_changed) return;

  // 同步更新当前 profile 的 user.js / userChrome.css, 避免旋转后残留旧配置
  // profile 根与 GeckoMainThread 一致: $HOME=/data/storage/el2/base/haps/entry/cache
  const char *ff_root = "/data/storage/el2/base/haps/entry/cache";
  char prof[PATH_MAX] = {0};
  snprintf(prof, sizeof(prof), "%s/ffx-profile", ff_root);
  struct stat st;
  if (stat(prof, &st) != 0) {
    return;
  }
  char prefs_path[PATH_MAX];
  snprintf(prefs_path, sizeof(prefs_path), "%s/user.js", prof);
  FILE *prefs = fopen(prefs_path, "w");
  if (prefs) {
    float scale = milli / 1000.0f;
    // 手机形态不按超高 DPR 整体放大 chrome (ArkTS 已按 vp 自适应),
    // 只用 dpr 修正移动 viewport 的 css 像素比, 避免超大屏文字过小/过大。
    if (enabled) {
      fprintf(prefs, "user_pref(\"toolkit.legacyUserProfileCustomizations.stylesheets\", true);\n");
      fprintf(prefs, "user_pref(\"general.useragent.override\", \"Mozilla/5.0 (Android 14; Mobile; rv:158.0) Gecko/158.0 Firefox/158.0\");\n");
      fprintf(prefs, "user_pref(\"dom.meta-viewport.enabled\", true);\n");
      fprintf(prefs, "user_pref(\"layout.css.devPixelsPerPx\", \"%.2f\");\n", scale);
      fprintf(prefs, "user_pref(\"browser.uidensity\", 2);\n");
      fprintf(prefs, "user_pref(\"browser.touchmode.auto\", true);\n");
    } else {
      fprintf(prefs, "user_pref(\"toolkit.legacyUserProfileCustomizations.stylesheets\", false);\n");
      fprintf(prefs, "user_pref(\"layout.css.devPixelsPerPx\", \"-1.0\");\n");
      fprintf(prefs, "user_pref(\"browser.uidensity\", 0);\n");
      fprintf(prefs, "user_pref(\"browser.touchmode.auto\", false);\n");
    }
    fclose(prefs);
  }
  char css_path[PATH_MAX];
  snprintf(css_path, sizeof(css_path), "%s/chrome/userChrome.css", prof);
  mkdir(dirname(css_path), 0755);
  FILE *css = fopen(css_path, "w");
  if (css) {
    if (enabled) {
      fprintf(css,
              "/* OpenHarmony phone mode: hide desktop Firefox chrome */\n"
              "#navigator-toolbox, #titlebar, #TabsToolbar, #nav-bar, "
              "#PersonalToolbar, #toolbar-menubar, #browser-bottombox, "
              "#sidebar-box, #sidebar-splitter, #statuspanel, "
              "#statuspanel-label { display: none !important; "
              "visibility: collapse !important; }\n"
              "#browser { margin: 0 !important; padding: 0 !important; }\n");
    } else {
      fprintf(css, "/* OpenHarmony desktop mode: no chrome overrides */\n");
    }
    fclose(css);
  }
  OH_LOG_INFO_JS("set_phone_mode: updated profile prefs (phone=%{public}d)",
                 enabled ? 1 : 0);
}

void firefox_bridge_set_startup_url(const char *url) {
  if (url == nullptr) return;
  strncpy(g_startup_url, url, sizeof(g_startup_url) - 1);
  g_startup_url[sizeof(g_startup_url) - 1] = '\0';
  OH_LOG_INFO_JS("set_startup_url: %{public}s", g_startup_url);
}

void firefox_bridge_load_url(const char *url) {
  if (url == nullptr) return;
  atomic_store(&g_user_navigated, true);
  strncpy(g_current_url, url, sizeof(g_current_url) - 1);
  g_current_url[sizeof(g_current_url) - 1] = '\0';
  OH_LOG_INFO_JS("load_url: %{public}s", url);
  // 标记 loading, 让 App 状态栏立即进入 "Loading…"(真正状态由 glue 的
  // web progress 监听回写)。
  atomic_store(&g_loading, true);
  if (g_firefox_load_uri) {
    g_firefox_load_uri(url);
  } else {
    OH_LOG_WARN_JS("FirefoxOHOSLoadURI 未找到, 运行时导航不可用 (回退 stub)");
    DispatchNavToGecko(url);
  }
}

// 新标签页打开 URL (下载文件文本预览等): 经 libxul glue 的
// nsIBrowserDOMWindow::openURI(OPEN_NEWTAB_FOREGROUND) 打开, 不覆盖当前页。
void firefox_bridge_open_url_new_tab(const char *url) {
  if (url == nullptr) return;
  atomic_store(&g_user_navigated, true);
  OH_LOG_INFO_JS("open_url_new_tab: %{public}s", url);
  if (g_firefox_open_new_tab) {
    g_firefox_open_new_tab(url);
  } else {
    OH_LOG_WARN_JS("FirefoxOHOSOpenURIInNewTab 未找到, 回退当前标签加载");
    firefox_bridge_load_url(url);
  }
}

// 从 libxul glue 拉取实时导航状态, 刷新 bridge 的 atomic 状态。
static void RefreshNavState() {
  if (!g_firefox_get_nav_state) return;
  bool l = false, b = false, f = false;
  char u[2048] = {0};
  g_firefox_get_nav_state(&l, &b, &f, u, sizeof(u));
  atomic_store(&g_loading, l);
  atomic_store(&g_can_go_back, b);
  atomic_store(&g_can_go_forward, f);
  if (u[0]) strncpy(g_current_url, u, sizeof(g_current_url) - 1);
  // 页面标题 (FirefoxOHOSGetTitle, 自 glue 的 docshell 读回); 窗口标题
  // 事件已写入 g_title 时不再覆盖, 避免 docshell 标题滞后。
  if (g_firefox_get_title) {
    char t[1024] = {0};
    g_firefox_get_title(t, sizeof(t));
    if (t[0] && g_title[0] == '\0') strncpy(g_title, t, sizeof(g_title) - 1);
  }
}

void firefox_bridge_go_back(void) {
  OH_LOG_INFO_JS("go_back");
  if (g_firefox_go_back) g_firefox_go_back();
}

void firefox_bridge_go_forward(void) {
  OH_LOG_INFO_JS("go_forward");
  if (g_firefox_go_forward) g_firefox_go_forward();
}

// 启动页保障: embedding 里 -url 命令行可能被忽略, 留下 about:blank 空标签,
// 表现为 "空白首页, 不能操作". 浏览器窗口就绪后, 若当前标签仍是空白, 通过
// 运行时 glue 显式加载启动 URL (默认 about:home)。持续重试直到 URL 真正改变,
// 避免浏览器窗口/内容壳尚未就绪时单次 LoadURI 静默 no-op 后彻底放弃。
static int EnsureStartupPageLoaded(void*) {
  // glue 尚未就绪 (AcquireBootstrap 未完成 dlsym): 不计数, 稍后重试。
  // Gecko 启动慢 (dlopen 137MB libxul.so 耗时 30-60s), 若把这段等待算进
  // tries 上限, 会在页面加载前就放弃 → 永久白屏。
  if (!g_firefox_load_uri || !g_firefox_get_nav_state || !g_firefox_init_nav)
    return 1; // G_SOURCE_CONTINUE

  // 用户已主动导航 (设置/历史/地址栏等): 立即停止启动页重试, 否则后续
  // LoadURI(启动页) 会把用户正在加载的页面取消 (BUG-158-104)。
  if (atomic_load(&g_user_navigated)) {
    OH_LOG_INFO_JS("EnsureStartupPageLoaded: 用户已导航, 停止启动页重试");
    return 0; // G_SOURCE_REMOVE
  }

  static int tries = 0;
  // 真正尝试 LoadURI 的次数上限 (约 60s)。空轮询 (窗口未就绪) 不计入,
  // 否则 Gecko 慢启动时会过早放弃。
  if (tries > 40) {
    OH_LOG_INFO_JS("EnsureStartupPageLoaded: 超过重试上限, 放弃自动加载");
    return 0; // G_SOURCE_REMOVE
  }

  // 挂载 web-progress 监听并刷新导航状态 (在主线程执行)。
  g_firefox_init_nav();

  bool l = false, b = false, f = false;
  char u[2048] = {0};
  g_firefox_get_nav_state(&l, &b, &f, u, sizeof(u));

  // 已有加载在进行中 (含用户导航或上一次启动页加载): 等待其提交/失败,
  // 不要重复 LoadURI —— 重复调用会取消当前加载, 离线时导致 url 永远停在
  // about:blank 并持续重试 (BUG-158-104)。
  if (l) return 1; // G_SOURCE_CONTINUE

  if (u[0] == '\0') {
    // FFX-DIAG 真机定位: 内容壳存在但 currentURI 为 null —— 146 单进程下
    // browser.js 初始标签加载链路中断, 首页永远不会被 Gecko 自己加载。
    // 此时不能再"等待 URL 出现", 否则死锁 (真机表现为空白首页)。
    // 等 5 拍确认非时序问题后, 直接尝试加载启动 URL。
    static int empty_polls = 0;
    if (++empty_polls < 5) return 1; // G_SOURCE_CONTINUE
    const char *url = g_startup_url[0] ? g_startup_url : "about:home";
    ++tries;
    OH_LOG_INFO_JS(
        "EnsureStartupPageLoaded: URL 为空 (docShell 就绪但无页面), 直接加载 "
        "%{public}s (第%d次)", url, tries);
    g_firefox_load_uri(url);
    return 1; // G_SOURCE_CONTINUE
  }
  if (strcmp(u, "about:blank") == 0 || strcmp(u, "about:newtab") == 0) {
    const char *url = g_startup_url[0] ? g_startup_url : "about:home";
    ++tries;
    OH_LOG_INFO_JS(
        "EnsureStartupPageLoaded: 当前标签=%{public}s, 尝试加载 %{public}s (第%d次)",
        u, url, tries);
    g_firefox_load_uri(url);
    // 不立即移除: 下一拍再确认 URL 是否已变化; 若浏览器窗口尚未就绪导致
    // LoadURI 内部 no-op, 会继续重试直到真正加载成功。
    return 1; // G_SOURCE_CONTINUE
  }
  OH_LOG_INFO_JS("EnsureStartupPageLoaded: 已有页面 %{public}s, 自动加载完成", u);
  return 0; // G_SOURCE_REMOVE
}

// 后台轮询线程 (pthread 入口): 每 1.5s 检查并(必要时)加载启动页, 直到成功或放弃。
// 用 pthread 而非 std::thread: libffxbridge 是独立 .so, 不链接 libxul, 而
// std::thread 的构造会引用 Firefox 自定义的 moz_xmalloc, 导致链接失败。
static void* ffx_startup_loader_thread(void*) {
  for (int i = 0; i < 45; i++) {
    usleep(1500 * 1000);
    if (EnsureStartupPageLoaded(nullptr) == 0) break;
  }
  return nullptr;
}

void firefox_bridge_reload(void) {
  OH_LOG_INFO_JS("reload");
  if (g_firefox_reload) g_firefox_reload();
}

void firefox_bridge_stop(void) {
  OH_LOG_INFO_JS("stop");
  if (g_firefox_stop) g_firefox_stop();
}

// ============================================================
// Page state queries - 读 atomic 状态
// ============================================================

bool firefox_bridge_can_go_back(void) {
  RefreshNavState();
  return atomic_load(&g_can_go_back);
}

bool firefox_bridge_can_go_forward(void) {
  RefreshNavState();
  return atomic_load(&g_can_go_forward);
}

bool firefox_bridge_is_loading(void) {
  RefreshNavState();
  return atomic_load(&g_loading);
}

void firefox_bridge_get_current_url(char *out, size_t cap) {
  if (out == nullptr || cap == 0) return;
  RefreshNavState();
  strncpy(out, g_current_url, cap - 1);
  out[cap - 1] = '\0';
}

void firefox_bridge_get_title(char *out, size_t cap) {
  if (out == nullptr || cap == 0) return;
  strncpy(out, g_title, cap - 1);
  out[cap - 1] = '\0';
}

void firefox_bridge_get_phone_ui_state(int *tab_count, bool *secure,
                                       int *zoom_percent) {
  if (g_firefox_get_phone_ui_state) {
    g_firefox_get_phone_ui_state(tab_count, secure, zoom_percent);
  } else {
    if (tab_count) *tab_count = 1;
    if (secure) *secure = false;
    if (zoom_percent) *zoom_percent = 100;
  }
}

void firefox_bridge_set_zoom(float aZoom) {
  if (g_firefox_set_zoom) g_firefox_set_zoom(aZoom);
}

void firefox_bridge_run_chrome_command(const char *aCommand) {
  if (aCommand && g_firefox_run_chrome_command) {
    g_firefox_run_chrome_command(aCommand);
  }
}

// ---- BUG-158-28: 文件选择桥 (匿名 namespace 之外, 外部链接匹配头文件
// FFX_EXPORT 声明; 同 TU 内引用 g_fp_tsf/CallJsOnRequest 等内部符号合法) ----

void firefox_bridge_filepicker_set_handler(void *env, void *jsFn) {
  if (g_fp_tsf || !env || !jsFn) return;
  napi_value name;
  if (napi_create_string_utf8((napi_env)env, "ffxFilePicker", NAPI_AUTO_LENGTH,
                              &name) != napi_ok) {
    return;
  }
  napi_threadsafe_function tsf = nullptr;
  if (napi_create_threadsafe_function((napi_env)env, (napi_value)jsFn, nullptr,
                                      name, 0, 1, nullptr, nullptr, nullptr,
                                      CallJsOnRequest, &tsf) != napi_ok) {
    return;
  }
  g_fp_tsf = tsf;
}

void firefox_bridge_filepicker_resolve(long long aId, int aOk,
                                       const char *aPaths) {
  OH_LOG_INFO(LOG_APP, "fp_resolve: id=%{public}lld ok=%{public}d xul=%{public}llx paths=%{public}s",
              aId, aOk, (unsigned long long)(uintptr_t)g_libxul_handle,
              aPaths ? aPaths : "(null)");
  if (!g_libxul_handle) return;
  typedef void (*resolve_fn)(long long, int, const char *);
  void *sym = dlsym(g_libxul_handle, "FirefoxOHOSFilePickerResolve");
  if (sym) {
    ((resolve_fn)sym)(aId, aOk, aPaths ? aPaths : "");
  } else {
    OH_LOG_ERROR(LOG_APP, "fp_resolve: dlsym FirefoxOHOSFilePickerResolve failed");
  }
}

// ---- BUG-158-33: 窗口失焦 → 关闭打开的菜单 (popup) ----
// ArkTS windowFocusChange(false) → 本函数 → gdk_ohos_display_dismiss_popups
// (GDK 侧为每个已映射 TEMP toplevel 合成 FOCUS_CHANGE(in=FALSE), 走标准
// GtkMenuShell focus-out 关闭路径)。has_focus=true 时是 no-op (获焦不改变
// 已打开/已关闭的菜单状态, 且避免抢走用户正在输入的焦点)。
void firefox_bridge_window_focus_changed(bool has_focus) {
  if (has_focus) return;  // BUG-158-33: 获焦无需操作 — IME 由焦点钩子驱动
  if (g_gdk_dismiss_popups && g_ohos_display) {
    g_gdk_dismiss_popups(g_ohos_display);
    OH_LOG_INFO_JS("window focus loss → dismiss_popups called");
  } else {
    OH_LOG_WARN_JS("window focus loss → dismiss_popups unavailable "
                   "(fn=%{public}p display=%{public}p)",
                   (void *)g_gdk_dismiss_popups, (void *)g_ohos_display);
  }
}
