#include "TerminalPort.h"
#include "SshPort.h"
#include <napi/native_api.h>
#include <hilog/log.h>

namespace {
// The shell owns one surface. Both ports live for the lifetime of their native modules.
const SshPort *ssh = nullptr;
TerminalSink terminal{};

void Start(TerminalSink sink)
{
    terminal = sink;
    ssh->bind(&terminal, [](void *context, const uint8_t *bytes, size_t size) {
        const auto &target = *static_cast<TerminalSink *>(context);
        target.write(target.context, reinterpret_cast<const char *>(bytes), size);
    });
}

void Reply(const char *data, size_t size)
{
    if (!ssh->write(data, size)) OH_LOG_Print(LOG_APP, LOG_WARN, 0x0201, "TermKit", "PTY reply rejected");
}

napi_value Attach(napi_env env, napi_callback_info info)
{
    size_t count = 2;
    napi_value args[2], external;
    void *view = nullptr, *transport = nullptr;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != 2 ||
        napi_get_named_property(env, args[0], "terminalPort", &external) != napi_ok ||
        napi_get_value_external(env, external, &view) != napi_ok || !view ||
        static_cast<TerminalPort *>(view)->version != 3 ||
        napi_get_value_external(env, args[1], &transport) != napi_ok || !transport ||
        (ssh && ssh != transport)) {
        napi_throw_error(env, nullptr, "Invalid terminal or SSH port");
        return nullptr;
    }
    if (!ssh) ssh = static_cast<const SshPort *>(transport);
    static_cast<TerminalPort *>(view)->attach({Start, ssh->unbind, nullptr, nullptr, ssh->resize, Reply});
    return nullptr;
}

napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor method{"attachSsh", nullptr, Attach, nullptr, nullptr, nullptr, napi_default, nullptr};
    return napi_define_properties(env, exports, 1, &method) == napi_ok ? exports : nullptr;
}
}

extern "C" __attribute__((constructor)) void RegisterSession()
{
    static napi_module module{1, 0, nullptr, Init, "session", nullptr, {nullptr}};
    napi_module_register(&module);
}
