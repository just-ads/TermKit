#include "TerminalPort.h"
#include "SshPort.h"
#include <napi/native_api.h>
#include <hilog/log.h>
#include <memory>
#include <new>

namespace {
struct Bridge {
    const SshPort *ssh;
    TerminalSink terminal{};
    bool claimed = false;

    explicit Bridge(const SshPort *port) : ssh(port) { ssh->retain(ssh); }
    ~Bridge()
    {
        if (claimed) ssh->unbind(ssh);
        ssh->release(ssh);
    }
};

void Start(void *context, TerminalSink sink)
{
    auto bridge = static_cast<Bridge *>(context);
    bridge->terminal = sink;
    bridge->ssh->bind(bridge->ssh, &bridge->terminal, [](void *context, const uint8_t *bytes, size_t size) {
        const auto &target = *static_cast<TerminalSink *>(context);
        target.write(target.context, reinterpret_cast<const char *>(bytes), size);
    });
}

void Stop(void *context)
{
    delete static_cast<Bridge *>(context);
}

void Resize(void *context, uint16_t width, uint16_t height)
{
    auto port = static_cast<Bridge *>(context)->ssh;
    port->resize(port, width, height);
}

void Reply(void *context, const char *data, size_t size)
{
    auto port = static_cast<Bridge *>(context)->ssh;
    if (!port->write(port, data, size)) OH_LOG_Print(LOG_APP, LOG_WARN, 0x0201, "TermKit", "PTY reply rejected");
}

napi_value Attach(napi_env env, napi_callback_info info)
{
    size_t count = 2;
    napi_value args[2], external;
    void *view = nullptr, *transport = nullptr;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != 2 ||
        napi_get_named_property(env, args[0], "terminalPort", &external) != napi_ok ||
        napi_get_value_external(env, external, &view) != napi_ok || !view ||
        static_cast<TerminalPort *>(view)->version != 4 ||
        napi_get_value_external(env, args[1], &transport) != napi_ok || !transport ||
        static_cast<const SshPort *>(transport)->version != 3) {
        napi_throw_error(env, nullptr, "Invalid terminal or SSH port");
        return nullptr;
    }
    auto terminal = static_cast<TerminalPort *>(view);
    auto port = static_cast<const SshPort *>(transport);
    std::unique_ptr<Bridge> bridge(new (std::nothrow) Bridge(port));
    if (!bridge) {
        napi_throw_error(env, nullptr, "Cannot allocate SSH bridge");
        return nullptr;
    }
    bridge->claimed = port->claim(port);
    if (!bridge->claimed) {
        napi_throw_error(env, "SSH_PORT_UNAVAILABLE", "SSH port is busy or no longer available");
        return nullptr;
    }
    if (!terminal->attach(terminal, {bridge.get(), Start, Stop, Resize, Reply})) {
        napi_throw_error(env, "TERMINAL_UNAVAILABLE", "Cannot attach SSH port");
        return nullptr;
    }
    bridge.release(); // TerminalCore now owns the bridge until Stop, even before the first layout.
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
