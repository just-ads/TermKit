#pragma once
#include "VtSession.h"
#include "include/TerminalPort.h"
#include <chrono>

// Persistent state. No dependency on a native window, render thread or ArkTS.
class TerminalCore {
public:
    using Invalidate = void (*)(void *, size_t, long long);
    VtSession vt;

    bool Attach(TerminalSource next)
    {
        std::lock_guard lock(sourceMutex);
        if (source.start || !next.start || !next.stop) return false;
        if (next.reply && !vt.SetReply(next.context, next.reply)) return false;
        source = next;
        if (columns) Start();
        return true;
    }

    // First attachment and first layout may arrive in either order. Once the
    // VT has a real grid, it keeps that grid even without a visible view.
    bool Resize(uint16_t width, uint16_t height, int cell)
    {
        std::lock_guard lock(sourceMutex);
        const bool changed = width != columns || height != rows;
        if (!changed && cell == unit) return true;
        if (!vt.Resize(width, height, cell, 2 * cell)) return false;
        const bool first = !columns;
        columns = width;
        rows = height;
        unit = cell;
        if (first && source.start) Start();
        else if (changed && source.resize) source.resize(source.context, columns, rows);
        return true;
    }

    // Detaching waits only for the short invalidation callback, not the producer.
    void SetView(void *context, Invalidate notify)
    {
        std::lock_guard lock(viewMutex);
        view = context;
        invalidate = notify;
    }

    // The owner joins the renderer first. stop drains all in-flight writes.
    ~TerminalCore()
    {
        if (source.stop) source.stop(source.context);
    }

private:
    std::mutex sourceMutex, viewMutex;
    TerminalSource source{};
    uint16_t columns = 0, rows = 0;
    int unit = 0;
    void *view = nullptr;
    Invalidate invalidate = nullptr;

    void Start()
    {
        if (source.resize) source.resize(source.context, columns, rows);
        source.start(source.context, {this, Write});
    }

    static void Write(void *context, const char *data, size_t size)
    {
        auto &core = *static_cast<TerminalCore *>(context);
        long long begin = 0;
#ifndef NDEBUG
        begin = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
        core.vt.Feed(data, size);
        std::lock_guard lock(core.viewMutex);
        if (core.invalidate) core.invalidate(core.view, size, begin);
    }
};
