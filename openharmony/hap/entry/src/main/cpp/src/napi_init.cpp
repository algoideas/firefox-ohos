/*
 * Firefox native bridge — NAPI module skeleton.
 *
 * libffxbridge.so is loaded by XComponent(libraryname='ffx'). Its NAPI
 * module registers XComponent lifecycle callbacks and exports the ArkTS-facing
 * control surface (loadUrl/goBack/goForward/reload/stop/...).
 *
 * MVP wiring:
 *   - isLoaded() / getXComponentId(): bridge readiness queries
 *   - loadUrl(url): forwards to firefox_bridge_load_url (stub until Gecko up)
 *   - goBack/goForward/reload/stop: navigation stubs
 *
 * The Gecko/XPCOM integration (starting the GTK main loop, bootstrapping
 * libxul.so, driving nsIWebNavigation) is implemented in firefox_bridge.cpp
 * and kept out of the NAPI layer for testability.
 */

#include <hilog/log.h>
#include <ace/xcomponent/native_interface_xcomponent.h>
#include <napi/native_api.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#include "firefox_bridge.h"

#define LOG_DOMAIN 0xC0DE
#define LOG_TAG "ffx_napi"

namespace {

// ---- Bridge state (single-instance for MVP) ----
atomic_int g_loaded = 0;
char g_xcomp_id[OH_XCOMPONENT_ID_LEN_MAX + 1] = {0};

// ---- XComponent lifecycle callbacks ----
static bool IsSecondaryComponent(OH_NativeXComponent *component, char *outId, size_t outSize) {
    if (outId == nullptr || outSize == 0) {
        return false;
    }
    outId[0] = '\0';
    uint64_t id_len = outSize;
    OH_NativeXComponent_GetXComponentId(component, outId, &id_len);
    return g_xcomp_id[0] != '\0' && strcmp(outId, g_xcomp_id) != 0;
}

void OnSurfaceCreated(OH_NativeXComponent *component, void *window) {
    if (component == nullptr || window == nullptr) {
        return;
    }
    char id[OH_XCOMPONENT_ID_LEN_MAX + 1] = {0};
    if (IsSecondaryComponent(component, id, sizeof(id))) {
        // 多 Surface 阶段 2：子窗口 XComponent → 绑定到等待中的 Gecko toplevel
        uint64_t w = 0, h = 0;
        OH_NativeXComponent_GetXComponentSize(component, window, &w, &h);
        OH_LOG_INFO(LOG_APP, "OnSurfaceCreated sub id=%{public}s %{public}llux%{public}llu",
                    id, (unsigned long long)w, (unsigned long long)h);
        firefox_bridge_on_sub_surface_created(id, window, (int)w, (int)h);
        return;
    }
    uint64_t id_len = sizeof(g_xcomp_id);
    OH_NativeXComponent_GetXComponentId(component, g_xcomp_id, &id_len);
    OH_LOG_INFO(LOG_APP, "OnSurfaceCreated id=%{public}s", g_xcomp_id);
    firefox_bridge_on_surface_created(component, window);
    atomic_store(&g_loaded, 1);
}

void OnSurfaceChanged(OH_NativeXComponent *component, void *window) {
    if (component == nullptr || window == nullptr) {
        return;
    }
    char id[OH_XCOMPONENT_ID_LEN_MAX + 1] = {0};
    if (IsSecondaryComponent(component, id, sizeof(id))) {
        uint64_t w = 0, h = 0;
        OH_NativeXComponent_GetXComponentSize(component, window, &w, &h);
        OH_LOG_INFO(LOG_APP, "OnSurfaceChanged sub id=%{public}s %{public}llux%{public}llu",
                    id, (unsigned long long)w, (unsigned long long)h);
        firefox_bridge_on_sub_surface_changed(id, window, (int)w, (int)h);
        return;
    }
    OH_LOG_INFO(LOG_APP, "OnSurfaceChanged");
    firefox_bridge_on_surface_changed(component, window);
}

void OnSurfaceDestroyed(OH_NativeXComponent *component, void *window) {
    if (component == nullptr || window == nullptr) {
        return;
    }
    char id[OH_XCOMPONENT_ID_LEN_MAX + 1] = {0};
    if (IsSecondaryComponent(component, id, sizeof(id))) {
        OH_LOG_INFO(LOG_APP, "OnSurfaceDestroyed sub id=%{public}s", id);
        firefox_bridge_on_sub_surface_destroyed(id, window);
        return;
    }
    OH_LOG_INFO(LOG_APP, "OnSurfaceDestroyed");
    firefox_bridge_on_surface_destroyed(component, window);
    atomic_store(&g_loaded, 0);
}

void DispatchTouchEvent(OH_NativeXComponent *component, void *window) {
    // Touch event forwarding to GDK is handled inside firefox_bridge.
    firefox_bridge_dispatch_touch_event(component, window);
}

// BUG-037 物理键: ArkTS onKeyEvent 对本窗口从不触发 (焦点已确认落在
// XComponent, AceFocus onFocus; IME 会话也排除), 改走原生键事件回调 ——
// 与触摸/鼠标回调同构, 签名 callback(component, window)。
void DispatchKeyEvent(OH_NativeXComponent *component, void *window) {
    OH_NativeXComponent_KeyEvent *key_event = nullptr;
    if (OH_NativeXComponent_GetKeyEvent(component, &key_event) != 0 ||
        key_event == nullptr) {
        OH_LOG_ERROR(LOG_APP, "GetKeyEvent failed");
        return;
    }
    OH_NativeXComponent_KeyAction action = OH_NATIVEXCOMPONENT_KEY_ACTION_UNKNOWN;
    OH_NativeXComponent_KeyCode code = KEY_UNKNOWN;
    OH_NativeXComponent_GetKeyEventAction(key_event, &action);
    OH_NativeXComponent_GetKeyEventCode(key_event, &code);
    // action: 0=down 1=up (与 sendKey 的 ArkTS 约定一致)
    firefox_bridge_dispatch_native_key_event((int)code, (int)action);
}

void DispatchMouseEvent(OH_NativeXComponent *component, void *window) {
    firefox_bridge_dispatch_mouse_event(component, window);
}

// ---- 窗口焦点 (ArkTS windowFocusChange → bridge → GDK dismiss popups) ----
// BUG-158-33: 点击窗口外 (桌面/他窗) 使本窗口失焦时, GTK 侧收不到
// focus-out, 打开的菜单永远留在屏幕上 (且错位在窗口左上角, 吞掉
// 输入框区域的点击 → 软键盘不弹)。失焦 → 关菜单。
napi_value OnWindowFocusChanged(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool has_focus = true;
    if (argc >= 1) napi_get_value_bool(env, args[0], &has_focus);
    firefox_bridge_window_focus_changed(has_focus);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 键盘事件 (ArkTS onKeyEvent → sendKey → GDK inject_key) ----
napi_value SendKey(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 2) {
        napi_throw_type_error(env, nullptr, "sendKey requires (keycode: number, action: number, shift?: boolean, ctrl?: boolean, alt?: boolean)");
        return nullptr;
    }
    int32_t keycode = 0, action = 0;
    bool shift = false, ctrl = false, alt = false;
    napi_get_value_int32(env, args[0], &keycode);
    napi_get_value_int32(env, args[1], &action);
    if (argc > 2) napi_get_value_bool(env, args[2], &shift);
    if (argc > 3) napi_get_value_bool(env, args[3], &ctrl);
    if (argc > 4) napi_get_value_bool(env, args[4], &alt);
    firefox_bridge_dispatch_key_event(keycode, action, shift, ctrl, alt);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 鼠标滚轮 (ArkTS onAxisEvent → sendScroll → GDK inject_mouse_target) ----
napi_value SendScroll(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 4) {
        napi_throw_type_error(env, nullptr, "sendScroll requires (surfaceId: string, x: number, y: number, vertical: number, horizontal?: number)");
        return nullptr;
    }
    char sid[64] = {0};
    double x = 0, y = 0, vertical = 0, horizontal = 0;
    if (args[0] != nullptr) {
        napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, nullptr);
    }
    napi_get_value_double(env, args[1], &x);
    napi_get_value_double(env, args[2], &y);
    napi_get_value_double(env, args[3], &vertical);
    if (argc > 4 && args[4] != nullptr) {
        napi_get_value_double(env, args[4], &horizontal);
    }
    firefox_bridge_inject_scroll(sid, x, y, vertical, horizontal);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

void DispatchHoverEvent(OH_NativeXComponent *component, bool isHover) {
    (void)component;
    (void)isHover;
}

static OH_NativeXComponent_Callback g_xcomp_cb;
static OH_NativeXComponent_MouseEvent_Callback g_mouse_cb;

// ---- 多 Surface 阶段 2: 子窗口 surfaceId 绑定 ----
napi_value BindSubSurface(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1 || args[0] == nullptr) {
        napi_throw_type_error(env, nullptr, "bindSubSurface requires (surfaceId, w?, h?)");
        return nullptr;
    }
    char sid[64] = {0};
    napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, nullptr);
    int32_t w = 0, h = 0;
    if (argc > 1) napi_get_value_int32(env, args[1], &w);
    if (argc > 2) napi_get_value_int32(env, args[2], &h);
    OH_LOG_INFO(LOG_APP, "BindSubSurface id=%{public}s %{public}dx%{public}d", sid, w, h);
    firefox_bridge_bind_sub_surface(sid, w, h);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 多 Surface 阶段 3/4c: 子窗口触摸注入（ArkTS onTouch, 带 surfaceId） ----
napi_value InjectSubTouch(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char sid[64] = {0};
    size_t sid_len = 0;
    int32_t phase = 0;
    double x = 0, y = 0;
    if (argc >= 1 && args[0] != nullptr) {
        napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, &sid_len);
    }
    if (argc >= 2 && args[1] != nullptr) napi_get_value_int32(env, args[1], &phase);
    if (argc >= 3 && args[2] != nullptr) napi_get_value_double(env, args[2], &x);
    if (argc >= 4 && args[3] != nullptr) napi_get_value_double(env, args[3], &y);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t t = (uint32_t)((uint64_t)ts.tv_sec * 1000u +
                            (uint64_t)ts.tv_nsec / 1000000u);
    firefox_bridge_inject_sub_touch(sid, (int)phase, x, y, t);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 子窗口鼠标事件（ArkTS onMouse, 带 surfaceId） ----
napi_value InjectSubMouse(napi_env env, napi_callback_info info) {
    size_t argc = 6;
    napi_value args[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char sid[64] = {0};
    size_t sid_len = 0;
    int32_t action = 0, button = 5;
    double x = 0, y = 0;
    int64_t time_ms = 0;
    if (argc >= 1 && args[0] != nullptr) {
        napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, &sid_len);
    }
    if (argc >= 2 && args[1] != nullptr) napi_get_value_int32(env, args[1], &action);
    if (argc >= 3 && args[2] != nullptr) napi_get_value_int32(env, args[2], &button);
    if (argc >= 4 && args[3] != nullptr) napi_get_value_double(env, args[3], &x);
    if (argc >= 5 && args[4] != nullptr) napi_get_value_double(env, args[4], &y);
    if (argc >= 6 && args[5] != nullptr) napi_get_value_int64(env, args[5], &time_ms);
    if (time_ms <= 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        time_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    }
    firefox_bridge_inject_sub_mouse(sid, (int)action, (int)button, x, y,
                                    (uint32_t)time_ms);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 多 Surface 阶段 3/4c: 子窗口 surface 尺寸变化（带 surfaceId） ----
napi_value ResizeSubSurface(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char sid[64] = {0};
    size_t sid_len = 0;
    int32_t w = 0, h = 0;
    if (argc >= 1 && args[0] != nullptr) {
        napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, &sid_len);
    }
    if (argc >= 2 && args[1] != nullptr) napi_get_value_int32(env, args[1], &w);
    if (argc >= 3 && args[2] != nullptr) napi_get_value_int32(env, args[2], &h);
    firefox_bridge_resize_sub_surface(sid, (int)w, (int)h);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 多 Surface 阶段 4c: 子窗口销毁时清理映射 ----
napi_value UnbindSubSurface(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char sid[64] = {0};
    size_t sid_len = 0;
    if (argc >= 1 && args[0] != nullptr) {
        napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, &sid_len);
    }
    firefox_bridge_unbind_sub_surface(sid);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 多 Surface 阶段 4b: 子窗口硬件键注入（ArkTS onKeyEvent） ----
napi_value InjectSubKey(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char sid[64] = {0};
    size_t sid_len = 0;
    int32_t keycode = 0, action = 0, mods = 0;
    bool has_mods = false;
    if (argc >= 1 && args[0] != nullptr) {
        napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, &sid_len);
    }
    if (argc >= 2 && args[1] != nullptr) napi_get_value_int32(env, args[1], &keycode);
    if (argc >= 3 && args[2] != nullptr) napi_get_value_int32(env, args[2], &action);
    if (argc >= 4 && args[3] != nullptr) {
        has_mods = napi_get_value_int32(env, args[3], &mods) == napi_ok;
    }
    if (has_mods) {
        /* bit0 Shift, bit1 Ctrl, bit2 Alt */
        firefox_bridge_inject_sub_key_mods(sid, (int)keycode, (int)action,
                                           mods & 1, mods & 2, mods & 4);
    } else {
        firefox_bridge_inject_sub_key(sid, (int)keycode, (int)action);
    }
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 多 Surface 阶段 6: 子窗口标题栏关闭按钮 ----
napi_value CloseSubSurface(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    char sid[64] = {0};
    size_t sid_len = 0;
    if (argc >= 1 && args[0] != nullptr) {
        napi_get_value_string_utf8(env, args[0], sid, sizeof(sid) - 1, &sid_len);
    }
    firefox_bridge_close_sub_surface(sid);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- NAPI exported functions ----
napi_value IsLoaded(napi_env env, napi_callback_info /*info*/) {
    napi_value result = nullptr;
    napi_get_boolean(env, atomic_load(&g_loaded) == 1, &result);
    return result;
}

napi_value GetXComponentId(napi_env env, napi_callback_info /*info*/) {
    napi_value result = nullptr;
    napi_create_string_utf8(env, g_xcomp_id, NAPI_AUTO_LENGTH, &result);
    return result;
}

napi_value LoadUrl(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1) {
        napi_throw_type_error(env, nullptr, "loadUrl requires (url: string)");
        return nullptr;
    }
    char url[2048] = {0};
    size_t url_len = 0;
    napi_get_value_string_utf8(env, args[0], url, sizeof(url), &url_len);
    OH_LOG_INFO(LOG_APP, "LoadUrl len=%{public}zu", url_len);
    firefox_bridge_load_url(url);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value OpenUrlNewTab(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1) {
        napi_throw_type_error(env, nullptr,
                              "openUrlNewTab requires (url: string)");
        return nullptr;
    }
    char url[2048] = {0};
    size_t url_len = 0;
    napi_get_value_string_utf8(env, args[0], url, sizeof(url), &url_len);
    OH_LOG_INFO(LOG_APP, "OpenUrlNewTab len=%{public}zu", url_len);
    firefox_bridge_open_url_new_tab(url);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value GoBack(napi_env env, napi_callback_info /*info*/) {
    firefox_bridge_go_back();
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value GoForward(napi_env env, napi_callback_info /*info*/) {
    firefox_bridge_go_forward();
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value Reload(napi_env env, napi_callback_info /*info*/) {
    firefox_bridge_reload();
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value Stop(napi_env env, napi_callback_info /*info*/) {
    firefox_bridge_stop();
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value CanGoBack(napi_env env, napi_callback_info /*info*/) {
    napi_value result = nullptr;
    napi_get_boolean(env, firefox_bridge_can_go_back(), &result);
    return result;
}

napi_value CanGoForward(napi_env env, napi_callback_info /*info*/) {
    napi_value result = nullptr;
    napi_get_boolean(env, firefox_bridge_can_go_forward(), &result);
    return result;
}

napi_value IsLoading(napi_env env, napi_callback_info /*info*/) {
    napi_value result = nullptr;
    napi_get_boolean(env, firefox_bridge_is_loading(), &result);
    return result;
}

napi_value SetStartupUrl(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1) {
        napi_throw_type_error(env, nullptr, "setStartupUrl requires (url: string)");
        return nullptr;
    }
    char url[2048] = {0};
    size_t url_len = 0;
    napi_get_value_string_utf8(env, args[0], url, sizeof(url), &url_len);
    OH_LOG_INFO(LOG_APP, "SetStartupUrl len=%{public}zu", url_len);
    firefox_bridge_set_startup_url(url);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value SetPhoneMode(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool enabled = false;
    double dpr = 1.0;
    if (argc >= 1) napi_get_value_bool(env, args[0], &enabled);
    if (argc >= 2) napi_get_value_double(env, args[1], &dpr);
    OH_LOG_INFO(LOG_APP, "SetPhoneMode enabled=%{public}d dpr=%{public}.2f",
                enabled ? 1 : 0, dpr);
    firefox_bridge_set_phone_mode(enabled, (float)dpr);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value SetGrePath(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1) {
        napi_throw_type_error(env, nullptr, "setGrePath requires (path: string)");
        return nullptr;
    }
    char path[PATH_MAX] = {0};
    size_t path_len = 0;
    napi_get_value_string_utf8(env, args[0], path, sizeof(path), &path_len);
    OH_LOG_INFO(LOG_APP, "SetGrePath len=%{public}zu", path_len);
    firefox_bridge_set_gre_path(path);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value GetCurrentUrl(napi_env env, napi_callback_info /*info*/) {
    char url[2048] = {0};
    firefox_bridge_get_current_url(url, sizeof(url));
    napi_value result = nullptr;
    napi_create_string_utf8(env, url, NAPI_AUTO_LENGTH, &result);
    return result;
}

napi_value GetTitle(napi_env env, napi_callback_info /*info*/) {
    char title[1024] = {0};
    firefox_bridge_get_title(title, sizeof(title));
    napi_value result = nullptr;
    napi_create_string_utf8(env, title, NAPI_AUTO_LENGTH, &result);
    return result;
}

napi_value SetImeConfig(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1) {
        napi_throw_type_error(env, nullptr, "setImeConfig requires (windowId: number)");
        return nullptr;
    }
    int32_t window_id = 0;
    napi_get_value_int32(env, args[0], &window_id);
    bool ok = firefox_bridge_set_ime_config(window_id);
    OH_LOG_INFO(LOG_APP, "SetImeConfig windowId=%{public}d ok=%{public}d", window_id, ok);
    napi_value result = nullptr;
    napi_get_boolean(env, ok, &result);
    return result;
}

napi_value SetImeVisible(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1) {
        napi_throw_type_error(env, nullptr, "setImeVisible requires (visible: boolean)");
        return nullptr;
    }
    bool visible = false;
    napi_get_value_bool(env, args[0], &visible);
    firefox_bridge_set_ime_visible(visible);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value IsImeVisible(napi_env env, napi_callback_info /*info*/) {
    napi_value result = nullptr;
    napi_get_boolean(env, firefox_bridge_is_ime_visible(), &result);
    return result;
}

napi_value HandleBack(napi_env env, napi_callback_info /*info*/) {
    firefox_bridge_handle_back();
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// 最大化/还原时 surface 不重建, onSurfaceChanged 不触发。ArkTS 在
// onAreaChange 里上报新的布局尺寸, 转给 GDK 更新窗口几何。
napi_value NotifyLayoutSize(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int32_t w = 0, h = 0;
    if (argc >= 2) {
        napi_get_value_int32(env, argv[0], &w);
        napi_get_value_int32(env, argv[1], &h);
        firefox_bridge_notify_layout_size((int)w, (int)h);
    }
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// BUG-158-28: 文件选择桥 —— 注册 ArkTS 处理器 (napi 线程安全函数)。
// 与 shell_napi.cpp 的壳实现同名同签名; 本文件为完整桥接层实际生效版本。
napi_value SetFilePickerHandler(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    if (argc >= 1 && argv[0] != nullptr) {
        firefox_bridge_filepicker_set_handler((void *)env, (void *)argv[0]);
    }
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// BUG-158-28: ArkTS DocumentViewPicker 选择完成回传 (id, ok, paths)
napi_value ResolveFilePicker(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int64_t id = 0;
    bool ok = false;
    char paths[8192] = {0};
    if (argc >= 1) napi_get_value_int64(env, argv[0], &id);
    if (argc >= 2) napi_get_value_bool(env, argv[1], &ok);
    if (argc >= 3 && argv[2] != nullptr) {
        napi_get_value_string_utf8(env, argv[2], paths, sizeof(paths) - 1,
                                   nullptr);
    }
    firefox_bridge_filepicker_resolve(id, ok ? 1 : 0, paths);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value GetPhoneUiState(napi_env env, napi_callback_info /*info*/) {
    int tab_count = 1;
    bool secure = false;
    int zoom_percent = 100;
    firefox_bridge_get_phone_ui_state(&tab_count, &secure, &zoom_percent);
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_value v = nullptr;
    napi_create_int32(env, tab_count, &v);
    napi_set_named_property(env, obj, "tabCount", v);
    napi_create_double(env, zoom_percent, &v);
    napi_set_named_property(env, obj, "zoomPercent", v);
    napi_get_boolean(env, secure, &v);
    napi_set_named_property(env, obj, "secure", v);
    return obj;
}

napi_value SetZoom(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    double zoom = -1.0;
    if (argc >= 1) napi_get_value_double(env, argv[0], &zoom);
    firefox_bridge_set_zoom((float)zoom);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value RunChromeCommand(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    char cmd[256] = {0};
    if (argc >= 1 && argv[0] != nullptr) {
        napi_get_value_string_utf8(env, argv[0], cmd, sizeof(cmd) - 1, nullptr);
    }
    firefox_bridge_run_chrome_command(cmd);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

// ---- 辅助：注册一个导出函数 ----
inline void reg_fn(napi_env env, napi_value exports, const char *name,
                   napi_callback cb) {
    napi_value fn = nullptr;
    napi_create_function(env, name, NAPI_AUTO_LENGTH, cb, nullptr, &fn);
    napi_set_named_property(env, exports, name, fn);
}

// ---- NAPI module registration ----
napi_value Export(napi_env env, napi_value exports) {
    OH_LOG_INFO(LOG_APP, "NAPI 模块初始化 (libffxbridge.so)");

    // 配置 XComponent 回调表
    g_xcomp_cb.OnSurfaceCreated = OnSurfaceCreated;
    g_xcomp_cb.OnSurfaceChanged = OnSurfaceChanged;
    g_xcomp_cb.OnSurfaceDestroyed = OnSurfaceDestroyed;
    g_xcomp_cb.DispatchTouchEvent = DispatchTouchEvent;

    g_mouse_cb.DispatchMouseEvent = DispatchMouseEvent;
    g_mouse_cb.DispatchHoverEvent = DispatchHoverEvent;

    // 从 exports 取出 nativeXComponent（由 XComponent 自动注入）
    napi_value xcompObj = nullptr;
    napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &xcompObj);
    OH_NativeXComponent *nativeXComponent = nullptr;
    napi_unwrap(env, xcompObj, reinterpret_cast<void **>(&nativeXComponent));

    if (nativeXComponent != nullptr) {
        OH_NativeXComponent_RegisterCallback(nativeXComponent, &g_xcomp_cb);
        OH_NativeXComponent_RegisterMouseEventCallback(nativeXComponent,
                                                       &g_mouse_cb);
        // BUG-037 物理键: ArkTS onKeyEvent 不触发, 走原生键回调。
        int32_t krc = OH_NativeXComponent_RegisterKeyEventCallback(
            nativeXComponent, DispatchKeyEvent);
        OH_LOG_INFO(LOG_APP,
                    "XComponent 回调注册成功: nativeXComponent=%{public}p key_rc=%{public}d",
                    nativeXComponent, krc);
    } else {
        OH_LOG_ERROR(LOG_APP, "未找到 nativeXComponent，XComponent 回调未注册");
    }

    // 导出 ArkTS 可调用函数
    reg_fn(env, exports, "isLoaded", IsLoaded);
    reg_fn(env, exports, "getXComponentId", GetXComponentId);
    reg_fn(env, exports, "bindSubSurface", BindSubSurface);
    reg_fn(env, exports, "injectSubTouch", InjectSubTouch);
    reg_fn(env, exports, "injectSubMouse", InjectSubMouse);
    reg_fn(env, exports, "resizeSubSurface", ResizeSubSurface);
    reg_fn(env, exports, "unbindSubSurface", UnbindSubSurface);
    reg_fn(env, exports, "closeSubSurface", CloseSubSurface);
    reg_fn(env, exports, "injectSubKey", InjectSubKey);
    reg_fn(env, exports, "notifyLayoutSize", NotifyLayoutSize);
    reg_fn(env, exports, "setGrePath", SetGrePath);
    reg_fn(env, exports, "setPhoneMode", SetPhoneMode);
    reg_fn(env, exports, "setStartupUrl", SetStartupUrl);
    reg_fn(env, exports, "loadUrl", LoadUrl);
    reg_fn(env, exports, "openUrlNewTab", OpenUrlNewTab);
    reg_fn(env, exports, "goBack", GoBack);
    reg_fn(env, exports, "goForward", GoForward);
    reg_fn(env, exports, "reload", Reload);
    reg_fn(env, exports, "stop", Stop);
    reg_fn(env, exports, "canGoBack", CanGoBack);
    reg_fn(env, exports, "canGoForward", CanGoForward);
    reg_fn(env, exports, "isLoading", IsLoading);
    reg_fn(env, exports, "getCurrentUrl", GetCurrentUrl);
    reg_fn(env, exports, "getTitle", GetTitle);
    reg_fn(env, exports, "getPhoneUiState", GetPhoneUiState);
    reg_fn(env, exports, "setZoom", SetZoom);
    reg_fn(env, exports, "runChromeCommand", RunChromeCommand);
    reg_fn(env, exports, "sendKey", SendKey);
    reg_fn(env, exports, "sendScroll", SendScroll);
    reg_fn(env, exports, "setImeConfig", SetImeConfig);
    reg_fn(env, exports, "setImeVisible", SetImeVisible);
    reg_fn(env, exports, "isImeVisible", IsImeVisible);
    reg_fn(env, exports, "handleBack", HandleBack);
    reg_fn(env, exports, "onWindowFocusChanged", OnWindowFocusChanged);
    reg_fn(env, exports, "setFilePickerHandler", SetFilePickerHandler);
    reg_fn(env, exports, "resolveFilePicker", ResolveFilePicker);

    return exports;
}

static napi_module ffxBridgeModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Export,
    .nm_modname = "ffxbridge",
    .nm_priv = nullptr,
    .reserved = {0},
};

}  // namespace

extern "C" __attribute__((constructor, visibility("default"))) void RegisterModule(void) {
    napi_module_register(&ffxBridgeModule);
}
