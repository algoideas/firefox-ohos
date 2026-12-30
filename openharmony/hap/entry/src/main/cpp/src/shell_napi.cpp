// ============================================================================
// shell_napi.cpp — Firefox 146.0 OHOS 移植：bridge 壳 NAPI（引擎未构建时）
//
// 当 146 引擎尚未交叉编译（无 objdir-arm64/dist/include 头）时，本文件编译为
// libffxbridge.so，向 ArkTS 侧提供与完整桥接层（napi_init.cpp + firefox_bridge.cpp）
// **同名同签名**的占位接口，保证 HAP 一键编译与安装闭环；引擎构建完成后
// CMake 自动切换为完整桥接层（见 CMakeLists.txt 的 GECKO_HEADERS_READY 门禁）。
//
// 接口清单与 ArkTS 调用侧（Index.ets / EntryAbility.ets）一致：
//   setGrePath / setImeConfig / setStartupUrl / isLoaded /
//   getXComponentId / handleBack / sendKey
// ============================================================================
#include "napi/native_api.h"
#include <hilog/log.h>

#define LOG_DOMAIN 0xC0DE
#define LOG_TAG "FFX-SHELL"

static char g_grePath[512] = {0};
static char g_startupUrl[2048] = {0};
static int g_imeWindowId = -1;

static napi_value SetGrePath(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        size_t len = 0;
        napi_get_value_string_utf8(env, args[0], g_grePath, sizeof(g_grePath), &len);
        OH_LOG_INFO(LOG_APP, "shell: setGrePath(%{public}s) — engine not built, stored", g_grePath);
    }
    napi_value undef;
    napi_get_undefined(env, &undef);
    return undef;
}

static napi_value SetImeConfig(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        double id = -1;
        if (napi_get_value_double(env, args[0], &id) == napi_ok) {
            g_imeWindowId = (int)id;
        }
    }
    OH_LOG_INFO(LOG_APP, "shell: setImeConfig(windowId=%{public}d) — engine not built", g_imeWindowId);
    napi_value undef;
    napi_get_undefined(env, &undef);
    return undef;
}

static napi_value SetStartupUrl(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        size_t len = 0;
        napi_get_value_string_utf8(env, args[0], g_startupUrl, sizeof(g_startupUrl), &len);
    }
    napi_value undef;
    napi_get_undefined(env, &undef);
    return undef;
}

static napi_value IsLoaded(napi_env env, napi_callback_info /*info*/)
{
    napi_value result;
    napi_get_boolean(env, false, &result);
    return result;
}

static napi_value GetXComponentId(napi_env env, napi_callback_info /*info*/)
{
    napi_value result;
    napi_create_string_utf8(env, "", NAPI_AUTO_LENGTH, &result);
    return result;
}

static napi_value HandleBack(napi_env env, napi_callback_info /*info*/)
{
    napi_value result;
    napi_get_boolean(env, false, &result);
    return result;
}

static napi_value SendKey(napi_env env, napi_callback_info /*info*/)
{
    napi_value undef;
    napi_get_undefined(env, &undef);
    return undef;
}

/* BUG-158-28: 文件选择桥 —— 注册 ArkTS 处理器 (napi 线程安全函数) */
static napi_value SetFilePickerHandler(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    if (argc >= 1 && argv[0] != nullptr) {
        firefox_bridge_filepicker_set_handler((void *)env, (void *)argv[0]);
    }
    napi_value undef;
    napi_get_undefined(env, &undef);
    return undef;
}

/* BUG-158-28: ArkTS 选择完成回传 (id, ok, paths) */
static napi_value ResolveFilePicker(napi_env env, napi_callback_info info)
{
    size_t argc = 3;
    napi_value argv[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    long long id = 0;
    bool ok = false;
    char paths[8192] = {0};
    size_t len = 0;
    if (argc >= 1) napi_get_value_int64(env, argv[0], &id);
    if (argc >= 2) napi_get_value_bool(env, argv[1], &ok);
    if (argc >= 3 && argv[2] != nullptr) {
        napi_get_value_string_utf8(env, argv[2], paths, sizeof(paths) - 1, &len);
    }
    firefox_bridge_filepicker_resolve(id, ok ? 1 : 0, paths);
    napi_value undef;
    napi_get_undefined(env, &undef);
    return undef;
}

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor desc[] = {
        { "setGrePath",      nullptr, SetGrePath,      nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setImeConfig",    nullptr, SetImeConfig,    nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setStartupUrl",   nullptr, SetStartupUrl,   nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isLoaded",        nullptr, IsLoaded,        nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getXComponentId", nullptr, GetXComponentId, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "handleBack",      nullptr, HandleBack,      nullptr, nullptr, nullptr, napi_default, nullptr },
        { "sendKey",         nullptr, SendKey,         nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setFilePickerHandler", nullptr, SetFilePickerHandler, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "resolveFilePicker",    nullptr, ResolveFilePicker,    nullptr, nullptr, nullptr, napi_default, nullptr },
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    return exports;
}
EXTERN_C_END

static napi_module ffxShellModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "ffxbridge",
    .nm_priv = nullptr,
    .reserved = { 0 },
};

extern "C" __attribute__((constructor)) void RegisterFfxShellModule(void)
{
    napi_module_register(&ffxShellModule);
}
