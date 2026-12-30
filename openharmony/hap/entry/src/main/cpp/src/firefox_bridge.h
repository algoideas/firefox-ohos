/*
 * Firefox native bridge — header.
 *
 * Declares the C-callable surface implemented by firefox_bridge.cpp and
 * consumed by the NAPI layer (napi_init.cpp). Keeping the bridge behind a
 * plain-C interface lets us unit-test it without pulling in NAPI.
 */

#pragma once

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// -fvisibility=hidden 下必须显式导出 C 入口,否则 napi_init.cpp 拿不到符号,
// ArkTS import 'libffxbridge.so' 时 napi 模块注册入口不可见 → undefined.
#define FFX_EXPORT __attribute__((visibility("default")))

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Gecko GRE 路径对接 (沙箱访问) ---- */
FFX_EXPORT void firefox_bridge_set_gre_path(const char *path);

/* ---- XComponent lifecycle ---- */
FFX_EXPORT void firefox_bridge_on_surface_created(OH_NativeXComponent *component, void *window);
FFX_EXPORT void firefox_bridge_on_surface_changed(OH_NativeXComponent *component, void *window);
FFX_EXPORT void firefox_bridge_on_surface_destroyed(OH_NativeXComponent *component, void *window);

// 多 Surface 阶段 2：ArkTS 子窗口 surfaceId → OHNativeWindow → GDK 绑定
void firefox_bridge_bind_sub_surface(const char *aSurfaceId, int aW, int aH);
void firefox_bridge_inject_sub_touch(const char *aSurfaceId, int aPhase,
                                     double aX, double aY, uint32_t aTimeMs);
/* 子窗口鼠标事件（ArkTS onMouse）：action 0=press 1=release 2=move 3=hover，
 * button 0=left 1=right 2=middle 3=back 4=forward 5=none（ArkTS MouseButton）。 */
void firefox_bridge_inject_sub_mouse(const char *aSurfaceId, int aAction,
                                     int aButton, double aX, double aY,
                                     uint32_t aTimeMs);
// 多 Surface 阶段 3：子窗口 surface 尺寸变化（窗口 resize），px 单位
void firefox_bridge_resize_sub_surface(const char *aSurfaceId, int aW, int aH);
// 多 Surface 阶段 4c：子窗口销毁时移除 surfaceId → OHNativeWindow 映射
void firefox_bridge_unbind_sub_surface(const char *aSurfaceId);
// 多 Surface 阶段 6：子窗口标题栏关闭按钮（按 surfaceId 关闭 Gecko 窗口）
void firefox_bridge_close_sub_surface(const char *aSurfaceId);
// 多 Surface 阶段 4b：子窗口硬件键（ArkTS onKeyEvent），action 0=down 1=up
void firefox_bridge_inject_sub_key(const char *aSurfaceId, int keycode,
                                   int action);
/* 阶段 14: 带修饰键状态的子窗口键盘入口（ArkTS KeyEvent
 * getModifierKeyState）。shift/ctrl/alt 为 0/1。 */
void firefox_bridge_inject_sub_key_mods(const char *aSurfaceId, int keycode,
                                        int action, int shift, int ctrl,
                                        int alt);

// 多 Surface 阶段 2：子窗口 XComponent surface 生命周期（按 component id 区分）
void firefox_bridge_on_sub_surface_created(const char *aId, void *aWindow, int aW, int aH);
void firefox_bridge_on_sub_surface_changed(const char *aId, void *aWindow, int aW, int aH);
void firefox_bridge_on_sub_surface_destroyed(const char *aId, void *aWindow);

/* ---- Input forwarding ---- */
FFX_EXPORT void firefox_bridge_dispatch_touch_event(OH_NativeXComponent *component, void *window);
FFX_EXPORT void firefox_bridge_dispatch_mouse_event(OH_NativeXComponent *component, void *window);
/* 鼠标滚轮 (ArkTS onAxisEvent): surfaceId 为空 = 主窗口; x/y 为窗口内 px. */
FFX_EXPORT void firefox_bridge_inject_scroll(const char *aSurfaceId,
                                             double x, double y,
                                             double vertical, double horizontal);
/* 键盘事件: keycode=OHOS KeyCode, action 0=down 1=up, 修饰键由调用方传入 */
FFX_EXPORT void firefox_bridge_dispatch_key_event(int keycode, int action,
                                                  bool shift, bool ctrl, bool alt);
/* 原生键事件 (XComponent RegisterKeyEventCallback, BUG-037): 无 ArkTS 参与,
 * 修饰键在桥内自行跟踪 */
FFX_EXPORT void firefox_bridge_dispatch_native_key_event(int keycode, int action);
/* 系统返回键 (onBackPress): 先关键盘, 否则 Alt+Left 返回导航 */
FFX_EXPORT void firefox_bridge_handle_back(void);
/* 布局尺寸变化 (XComponent onAreaChange): 最大化/还原时 ArkUI 只改变
 * XComponent 的布局大小, 不重建 surface, 因此 onSurfaceChanged 不触发,
 * GDK 拿不到新几何。ArkTS 主动上报新尺寸, 转发给 GDK notify_resize。 */
FFX_EXPORT void firefox_bridge_notify_layout_size(int width, int height);
/* 窗口焦点变化 (windowFocusChange): 失焦时关闭打开的菜单 (BUG-158-33) */
FFX_EXPORT void firefox_bridge_window_focus_changed(bool has_focus);

/* ---- 软键盘 (native IME) ---- */
/* 注册 TextEditorProxy + Attach (主线程调用, window_id 来自 ArkTS) */
FFX_EXPORT bool firefox_bridge_set_ime_config(int32_t window_id);
FFX_EXPORT void firefox_bridge_set_ime_visible(bool visible);
FFX_EXPORT bool firefox_bridge_is_ime_visible(void);

/* ---- Navigation control ---- */
FFX_EXPORT void firefox_bridge_set_startup_url(const char *url);
/* 手机形态 UI: 竖屏手机启用移动端 chrome 隐藏 + 移动 UA/viewport/DPR */
FFX_EXPORT void firefox_bridge_set_phone_mode(bool enabled, float dpr);
FFX_EXPORT void firefox_bridge_load_url(const char *url);
FFX_EXPORT void firefox_bridge_open_url_new_tab(const char *url);
FFX_EXPORT void firefox_bridge_go_back(void);
FFX_EXPORT void firefox_bridge_go_forward(void);
FFX_EXPORT void firefox_bridge_reload(void);
FFX_EXPORT void firefox_bridge_stop(void);
/* 页面缩放 (aZoom < 0 = 重置 100%) */
FFX_EXPORT void firefox_bridge_set_zoom(float aZoom);
/* 执行桌面 Firefox chrome 命令 (Cmd+*, 焦点无关) */
FFX_EXPORT void firefox_bridge_run_chrome_command(const char *aCommand);

/* ---- Page state queries ---- */
FFX_EXPORT bool firefox_bridge_can_go_back(void);
FFX_EXPORT bool firefox_bridge_can_go_forward(void);
FFX_EXPORT bool firefox_bridge_is_loading(void);
FFX_EXPORT void firefox_bridge_get_current_url(char *out, size_t cap);
FFX_EXPORT void firefox_bridge_get_title(char *out, size_t cap);
/* 手机 UI 扩展状态: 标签数 / HTTPS 安全 / 当前缩放百分比 */
FFX_EXPORT void firefox_bridge_get_phone_ui_state(int *tab_count, bool *secure,
                                                  int *zoom_percent);

/* ---- FilePicker (BUG-158-28): Gecko nsFilePicker ⇄ ArkTS DocumentViewPicker ---- */
/* env/jsFn 实为 napi_env/napi_value, 用 void* 保持头文件纯 C */
FFX_EXPORT void firefox_bridge_filepicker_set_handler(void *env, void *jsFn);
/* aId: 请求 id; aOk: 1 成功 0 取消; aPaths: open = '\n' 分隔的
 * /proc/self/fd 路径 (ArkTS 侧保活 fd), save = 目标 URI (取消为空) */
FFX_EXPORT void firefox_bridge_filepicker_resolve(long long aId, int aOk,
                                                  const char *aPaths);

#ifdef __cplusplus
}
#endif
