#include <ace/xcomponent/native_interface_xcomponent.h>
#include <chrono>
#include "RunCache.h"
#include <napi/native_api.h>
#define LOG_TAG "TermKitSurface"
#define LOG_DOMAIN 0x0201
#include <hilog/log.h>
#include <deviceinfo.h>
#include <dlfcn.h>
#include <native_drawing/drawing_gpu_context.h>
#include <native_drawing/drawing_surface.h>
#include <native_drawing/drawing_font_collection.h>
#include <native_drawing/drawing_font_mgr.h>
#include <native_drawing/drawing_typeface.h>
#include <native_drawing/drawing_text_typography.h>
#include <native_drawing/drawing_rect.h>
#include <native_buffer/native_buffer.h>
#include <native_window/external_window.h>
#include <native_vsync/native_vsync.h>
#include <native_drawing/drawing_bitmap.h>
#include <native_drawing/drawing_brush.h>
#include <native_drawing/drawing_canvas.h>
#include <native_drawing/drawing_font.h>
#include <native_drawing/drawing_text_blob.h>
#include "VtSession.h"
#include "Selection.h"
#include <algorithm>
#include <atomic>
#include "TerminalCore.h"
#include <unordered_map>
#include <memory>
#include <cmath>
#include <window_manager/oh_display_manager.h>
#include <condition_variable>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
struct Viewport {
    int width = 0;
    int height = 0;
};

// 12 fp text, two cell widths per row, one cell width padding on all sides.
struct Grid {
    int unit;
    uint16_t columns;
    uint16_t rows;
};

bool ComputeGrid(Viewport size, Grid &grid)
{
    float density = 0;
    if (OH_NativeDisplayManager_GetDefaultDisplayScaledDensity(&density) != DISPLAY_MANAGER_OK ||
        !std::isfinite(density) || density <= 0) return false;
    const int unit = std::max(1, int(std::round(12.f * density / 1.6f)));
    const int columns = std::max(1, size.width / unit - 2);
    const int rows = std::max(1, size.height / (2 * unit) - 1);
    if (columns > UINT16_MAX || rows > UINT16_MAX) return false;
    grid = {unit, uint16_t(columns), uint16_t(rows)};
    return true;
}

// Keep the shaping engine off the ASCII hot path. A VT grapheme may contain
// multiple code points, but its advance always comes from the terminal grid.
bool PaintGrapheme(OH_Drawing_Canvas *canvas, float unit, OH_Drawing_Typography *line, float x, float y, float span)
{
    const float width = OH_Drawing_TypographyGetLongestLine(line);
    auto clip = OH_Drawing_RectCreate(x, y, x + span, y + 2 * unit);
    if (!clip) return false;
    OH_Drawing_CanvasSave(canvas);
    OH_Drawing_CanvasClipRect(canvas, clip, INTERSECT, false);
    OH_Drawing_CanvasTranslate(canvas, x + std::max(0.f, (span - width) / 2), y + 1.5f * unit);
    if (width > span) OH_Drawing_CanvasScale(canvas, span / width, 1);
    OH_Drawing_TypographyPaint(line, canvas, 0, -OH_Drawing_TypographyGetAlphabeticBaseline(line));
    OH_Drawing_CanvasRestore(canvas);
    OH_Drawing_RectDestroy(clip);
    return true;
}

struct TextCommand {
    float x, y, width, height;
    uint32_t color;
    std::shared_ptr<OH_Drawing_TextBlob> blob;
    std::shared_ptr<OH_Drawing_Typography> grapheme;
};

// One immutable text layer per render thread. It never contains the cursor or
// window pixels: rotating buffers replay the same commands without GPU readback.
using TextLayer = std::vector<TextCommand>;

bool PrepareText(TextLayer &layer, float unit, const Frame &frame)
{
    using namespace std;
    layer.clear();
    thread_local unique_ptr<OH_Drawing_FontMgr, decltype(&OH_Drawing_FontMgrDestroy)> manager(
        OH_Drawing_FontMgrCreate(), OH_Drawing_FontMgrDestroy);
    if (!manager) return false;
    thread_local unique_ptr<OH_Drawing_Typeface, decltype(&OH_Drawing_TypefaceDestroy)> mono(
        OH_Drawing_FontMgrMatchFamilyStyle(manager.get(), "monospace", {FONT_WEIGHT_400, FONT_WIDTH_NORMAL, FONT_STYLE_NORMAL}),
        OH_Drawing_TypefaceDestroy);
    unique_ptr<OH_Drawing_Font, decltype(&OH_Drawing_FontDestroy)> font(OH_Drawing_FontCreate(), OH_Drawing_FontDestroy);
    if (!font) return false;
    if (mono) OH_Drawing_FontSetTypeface(font.get(), mono.get());
    thread_local RunCache cache;
    OH_Drawing_FontSetTextSize(font.get(), unit * 1.6f);
    float advance = 0;
    if (OH_Drawing_FontMeasureText(font.get(), "W", 1, TEXT_ENCODING_UTF8, nullptr, &advance) != 0 || advance <= 0)
        return false;
    OH_Drawing_FontSetScaleX(font.get(), unit / advance);
    const float stroke = max(1.f, round(unit / 12));
    for (size_t row = 0; row < frame.lines.size(); ++row) for (const auto &run : *frame.lines[row]) {
        if (run.background != Run::DefaultBackground) layer.push_back({(run.x + 1) * unit, (2 * row + 1) * unit,
            unit * run.columns, 2 * unit, run.background, {}, {}});
    }
    for (size_t row = 0; row < frame.lines.size(); ++row) for (const auto &run : *frame.lines[row]) {
        const float x = (run.x + 1) * unit, y = (2 * row + 1) * unit, span = run.columns * unit;
        if (run.underline) layer.push_back({x, y + 1.7f * unit, span, stroke, run.color, {}, {}});
        if (run.strike) layer.push_back({x, y + unit, span, stroke, run.color, {}, {}});
        if (run.overline) layer.push_back({x, y, span, stroke, run.color, {}, {}});
        if (run.text.empty()) continue;
        if (std::any_of(run.text.begin(), run.text.end(), [](unsigned char c) { return c >= 0x80; })) {
            auto line = cache.Grapheme(run, unit);
            if (!line) return false;
            layer.push_back({x, y, span, 2 * unit, run.color, {}, std::move(line)});
            continue;
        }
        if (run.text.size() != static_cast<size_t>(run.columns)) return false;
        OH_Drawing_FontSetFakeBoldText(font.get(), run.bold);
        OH_Drawing_FontSetTextSkewX(font.get(), run.italic ? -0.2f : 0.f);
        auto blob = cache.Ascii(run, font.get(), unit);
        if (!blob) return false;
        layer.push_back({x, y + 1.5f * unit, span, 0, run.color, std::move(blob), {}});
    }
    return true;
}

bool PaintRows(OH_Drawing_Canvas *canvas, float unit, const TextLayer &layer)
{
    thread_local std::unique_ptr<OH_Drawing_Brush, decltype(&OH_Drawing_BrushDestroy)> brush(
        OH_Drawing_BrushCreate(), OH_Drawing_BrushDestroy);
    if (!brush) return false;
    for (const auto &cmd : layer) {
        if (cmd.grapheme) {
            if (!PaintGrapheme(canvas, unit, cmd.grapheme.get(), cmd.x, cmd.y, cmd.width)) return false;
            continue;
        }
        OH_Drawing_BrushSetColor(brush.get(), cmd.color);
        OH_Drawing_CanvasAttachBrush(canvas, brush.get());
        if (cmd.blob) {
            OH_Drawing_CanvasDrawTextBlob(canvas, cmd.blob.get(), cmd.x, cmd.y);
        } else {
            auto rect = OH_Drawing_RectCreate(cmd.x, cmd.y, cmd.x + cmd.width, cmd.y + cmd.height);
            if (!rect) {
                OH_Drawing_CanvasDetachBrush(canvas);
                return false;
            }
            OH_Drawing_CanvasDrawRect(canvas, rect);
            OH_Drawing_RectDestroy(rect);
        }
        OH_Drawing_CanvasDetachBrush(canvas);
    }
    return true;
}

// Both layers use the same grid transform and are submitted in a single window buffer.
bool PaintCursor(OH_Drawing_Canvas *canvas, int unit, const Frame &frame, int offset)
{
    if (frame.cursorX < 0 || frame.cursorY < 0) return true;
    const int x = (frame.cursorX + 1) * unit;
    const int bottom = (2 * frame.cursorY + 3) * unit + offset;
    const int y = std::max(unit, bottom - std::max(1, int(std::round(unit / 12.f))));
    const int end = std::min(bottom, (2 * frame.rows + 1) * unit);
    if (y >= end) return true;
    thread_local std::unique_ptr<OH_Drawing_Brush, decltype(&OH_Drawing_BrushDestroy)> brush(
        OH_Drawing_BrushCreate(), OH_Drawing_BrushDestroy);
    if (!brush) return false;
    auto rect = OH_Drawing_RectCreate(x, y, x + unit, end);
    if (!rect) return false;
    OH_Drawing_BrushSetColor(brush.get(), 0xff65e8be);
    OH_Drawing_CanvasAttachBrush(canvas, brush.get());
    OH_Drawing_CanvasDrawRect(canvas, rect);
    OH_Drawing_CanvasDetachBrush(canvas);
    OH_Drawing_RectDestroy(rect);
    return true;
}

bool PaintText(OH_Drawing_Canvas *canvas, float unit, const Frame &frame, int offset, const TextLayer &layer)
{
    OH_Drawing_CanvasClear(canvas, 0xff101924);
    // Clip before translation: the overscan row must never paint into the bottom margin.
    auto viewport = OH_Drawing_RectCreate(0, unit, OH_Drawing_CanvasGetWidth(canvas), (2 * frame.rows + 1) * unit);
    if (!viewport) return false;
    OH_Drawing_CanvasSave(canvas);
    OH_Drawing_CanvasClipRect(canvas, viewport, INTERSECT, false);
    OH_Drawing_RectDestroy(viewport);
    OH_Drawing_CanvasTranslate(canvas, 0, offset);
    const bool ok = PaintRows(canvas, unit, layer);
    OH_Drawing_CanvasRestore(canvas);
    return ok;
}

// No API 16 imports in the shared object's relocation table on API 12–15.
class GpuSurface {
public:
    GpuSurface() = default;
    GpuSurface(const GpuSurface &) = delete;
    GpuSurface &operator=(const GpuSurface &) = delete;
    ~GpuSurface()
    {
        if (context) OH_Drawing_GpuContextDestroy(context);
        if (library) dlclose(library);
    }
    bool Init()
    {
        library = dlopen("libnative_drawing.so", RTLD_NOW | RTLD_LOCAL);
        if (!library) return false;
        auto create = reinterpret_cast<decltype(&OH_Drawing_GpuContextCreate)>(dlsym(library, "OH_Drawing_GpuContextCreate"));
        open = reinterpret_cast<decltype(open)>(dlsym(library, "OH_Drawing_SurfaceCreateOnScreen"));
        flush = reinterpret_cast<decltype(flush)>(dlsym(library, "OH_Drawing_SurfaceFlush"));
        if (!create || !open || !flush) return false;
        context = create();
        return context != nullptr;
    }
    bool Present(OHNativeWindow *window, Viewport size, const Frame &frame, int unit, int offset, const TextLayer &layer)
    {
        // Vulkan acquires one window buffer at surface creation. Flush submits it without acquiring the next one.
        OH_Drawing_Image_Info info{size.width, size.height, COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_OPAQUE};
        std::unique_ptr<OH_Drawing_Surface, decltype(&OH_Drawing_SurfaceDestroy)> surface(
            open(context, info, window), OH_Drawing_SurfaceDestroy);
        if (!surface) return false;
        auto canvas = OH_Drawing_SurfaceGetCanvas(surface.get());
        return canvas && PaintText(canvas, unit, frame, offset, layer) &&
            PaintCursor(canvas, unit, frame, offset) && flush(surface.get()) == OH_DRAWING_SUCCESS;
    }
private:
    void *library = nullptr;
    OH_Drawing_GpuContext *context = nullptr;
    decltype(&OH_Drawing_SurfaceCreateOnScreen) open = nullptr;
    decltype(&OH_Drawing_SurfaceFlush) flush = nullptr;
};

bool Paint(OH_NativeBuffer *buffer, const Frame &frame, const Grid &grid, int offset, const TextLayer &layer, bool reuse)
{
    OH_NativeBuffer_Config cfg{};
    OH_NativeBuffer_GetConfig(buffer, &cfg);
    if (cfg.format != NATIVEBUFFER_PIXEL_FMT_RGBA_8888 || cfg.width <= 0 || cfg.height <= 0 ||
        cfg.stride < 4 * cfg.width) return false;
    void *pixels = nullptr;
    if (OH_NativeBuffer_Map(buffer, &pixels) != 0) return false;
    const int band = std::min(cfg.height, (grid.rows + 1) * 2 * grid.unit);
    thread_local std::vector<uint32_t> raster;
    thread_local int rasterWidth = 0;
    const auto pixelsNeeded = static_cast<size_t>(band) * cfg.width;
    reuse = reuse && rasterWidth == cfg.width && raster.size() == pixelsNeeded;
    rasterWidth = cfg.width;
    raster.resize(pixelsNeeded);
    OH_Drawing_Image_Info info{cfg.width, band, COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_OPAQUE};
    auto bitmap = OH_Drawing_BitmapCreateFromPixels(&info, raster.data(), cfg.width * 4);
    auto canvas = OH_Drawing_CanvasCreate();
    bool ok = bitmap && canvas;
    if (ok && !reuse) {
        OH_Drawing_CanvasBind(canvas, bitmap);
        ok = PaintText(canvas, grid.unit, frame, offset, layer);
    }
    if (ok) {
        OH_Drawing_Image_Info output{cfg.width, cfg.height, COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_OPAQUE};
        auto windowBitmap = OH_Drawing_BitmapCreateFromPixels(&output, pixels, cfg.stride);
        auto surface = OH_Drawing_CanvasCreate();
        ok = windowBitmap && surface;
        if (ok) {
            OH_Drawing_CanvasBind(surface, windowBitmap);
            if (band < cfg.height) OH_Drawing_CanvasClear(surface, 0xff101924);
            OH_Drawing_CanvasDrawBitmap(surface, bitmap, 0, 0);
            ok = PaintCursor(surface, grid.unit, frame, offset);
        }
        if (surface) OH_Drawing_CanvasDestroy(surface);
        if (windowBitmap) OH_Drawing_BitmapDestroy(windowBitmap);
    }
    if (canvas) OH_Drawing_CanvasDestroy(canvas);
    if (bitmap) OH_Drawing_BitmapDestroy(bitmap);
    return OH_NativeBuffer_Unmap(buffer) == 0 && ok;
}

bool Draw(OHNativeWindow *window, const Frame &frame, const Grid &grid, int offset, const TextLayer &layer, bool reuse)
{
    OHNativeWindowBuffer *slot = nullptr;
    int fence = -1;
    if (OH_NativeWindow_NativeWindowRequestBuffer(window, &slot, &fence) != 0) return false;
    bool ready = true;
    if (fence >= 0) {
        pollfd fd{fence, POLLIN, 0};
        ready = poll(&fd, 1, 100) == 1 && (fd.revents & POLLIN);
        close(fence);
    }
    OH_NativeBuffer *buffer = nullptr;
    if (!ready || OH_NativeBuffer_FromNativeWindowBuffer(slot, &buffer) != 0 || !Paint(buffer, frame, grid, offset, layer, reuse)) {
        OH_NativeWindow_NativeWindowAbortBuffer(window, slot);
        return false;
    }
    return OH_NativeWindow_NativeWindowFlushBuffer(window, slot, -1, Region{}) == 0;
}

// Owned by the render thread. A failed target must never tear down the VT or its source.
class RenderTarget {
public:
    explicit RenderTarget(OHNativeWindow *window) : window(window), useGpu(OH_GetSdkApiVersion() >= 16) {}

    void ClearSession()
    {
        last = {};
        layer.clear();
        lastUnit = 0;
        reused = false;
    }

    bool Present(Viewport size, const Frame &frame, const Grid &grid, double offset)
    {
        const int shift = int(std::round(offset));
        reused = lastUnit == grid.unit && last.rows == frame.rows && last.columns == frame.columns &&
            last.topRow == frame.topRow && last.lines == frame.lines;
        const bool reuseRaster = reused && lastShift == shift && active.width == size.width && active.height == size.height;
        if ((!reused && !PrepareText(layer, grid.unit, frame)) || !Submit(size, frame, grid, shift, reuseRaster)) {
            last.lines.clear();
            return false;
        }
        active = size;
        lastUnit = grid.unit;
        lastShift = shift;
        if (!reused) last = frame;
        return true;
    }
    bool ReusedText() const { return reused; }
private:
    bool Submit(Viewport size, const Frame &frame, const Grid &grid, int offset, bool reuseRaster)
    {
        if (useGpu) {
            for (int attempt = 0; attempt < 2; ++attempt) {
                const bool resize = !gpu || size.width != active.width || size.height != active.height;
                if (!gpu) {
                    gpu = std::make_unique<GpuSurface>();
                    if (!gpu->Init()) gpu.reset();
                }
                if (gpu && gpu->Present(window, size, frame, grid.unit, offset, layer)) {
                    if (resize) OH_LOG_INFO(LOG_APP, "GPU target ready attempt=%{public}d", attempt + 1);
                    return true;
                }
                gpu.reset();
                OH_LOG_ERROR(LOG_APP, "GPU target failed attempt=%{public}d", attempt + 1);
            }
            useGpu = false;
            OH_LOG_WARN(LOG_APP, "Switching to CPU for this surface");
        }
        reuseRaster = cpuReady && reuseRaster;
        if (!cpuReady) {
            if (OH_NativeWindow_NativeWindowHandleOpt(window, SET_FORMAT, NATIVEBUFFER_PIXEL_FMT_RGBA_8888) ||
                OH_NativeWindow_NativeWindowHandleOpt(window, SET_USAGE, uint64_t(NATIVEBUFFER_USAGE_CPU_WRITE |
                    NATIVEBUFFER_USAGE_MEM_DMA | NATIVEBUFFER_USAGE_HW_TEXTURE)) ||
                OH_NativeWindow_NativeWindowHandleOpt(window, SET_TIMEOUT, 100)) return false;
            cpuReady = true;
        }
        if (Draw(window, frame, grid, offset, layer, reuseRaster)) return true;
        cpuReady = false;
        return false;
    }
    TextLayer layer;
    Frame last;
    int lastUnit = 0, lastShift = 0;
    bool reused = false;
    OHNativeWindow *window;
    bool useGpu;
    bool cpuReady = false;
    Viewport active{};
    std::unique_ptr<GpuSurface> gpu;
};

#ifndef NDEBUG
long long PerfUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
struct FeedTiming {
    long long begin = 0, parsed = 0;
    unsigned chunks = 0;
};
#endif
struct ViewportEvents;
struct Gate {
    Gate(TerminalCore &owner, ViewportEvents &events) : core(owner), session(owner.vt), events(events) {}
#ifndef NDEBUG
    FeedTiming timing;
#endif
    bool contentChanged = true;
    bool quickEcho = false;
    std::chrono::steady_clock::time_point lastOutput{};
    double scrollTop = -1;
    bool follow = false;
    Viewport size;
    int viewportHeight = 0;
    // The renderer browses a private history while Feed continues on the live VT.
    int selectionRequest = 0;
    Frame frozen;
    int frozenUnit = 0, frozenShift = 0;
    SelectionSpan selection;
    bool browsed = false;
    TerminalCore &core;
    VtSession &session;
    ViewportEvents &events;
    std::mutex mutex;
    std::condition_variable cv;
    bool tick = false;
    bool stopped = false;
    bool dirty = false;
};

struct ScrollMetrics {
    std::weak_ptr<void> epoch;
    bool following;
    double extent;
    double top;
    int rowHeight;
    int selectionRequest;
};

struct ViewportEvents {
    napi_threadsafe_function listener = nullptr;
    std::shared_ptr<void> epoch;

    // Only replace the listener after draining this surface's worker. Queued
    // notifications must not keep either a view or a new binding alive.
    void Reset()
    {
        epoch.reset();
        if (listener) napi_release_threadsafe_function(listener, napi_tsfn_abort);
        listener = nullptr;
    }

    bool Notify(bool following, double extent = 0, double top = 0, int rowHeight = 0, int request = 0)
    {
        if (!listener) return false;
        auto metrics = new ScrollMetrics{epoch, following, extent, top, rowHeight, request};
        const auto status = napi_call_threadsafe_function(listener, metrics, napi_tsfn_nonblocking);
        if (status != napi_ok) delete metrics;
        if (status == napi_closing) listener = nullptr;
        else if (status != napi_ok) OH_LOG_ERROR(LOG_APP, "Viewport notification failed");
        return status == napi_ok;
    }
};

// Native callbacks supply only a component or an opaque VSync ticket. Routes
// never own render resources and their locks never cover a render or a drain.
template<class Key, class Value>
class Routes {
public:
    void Add(Key key, const std::shared_ptr<Value> &value)
    {
        std::lock_guard lock(mutex);
        entries[key] = value;
    }

    std::shared_ptr<Value> Find(Key key)
    {
        std::lock_guard lock(mutex);
        auto it = entries.find(key);
        return it == entries.end() ? nullptr : it->second.lock();
    }

    void Remove(Key key, Value *owner)
    {
        std::lock_guard lock(mutex);
        auto it = entries.find(key);
        if (it == entries.end()) return;
        auto active = it->second.lock();
        if (!active || active.get() == owner) entries.erase(it);
    }

private:
    std::mutex mutex;
    std::unordered_map<Key, std::weak_ptr<Value>> entries;
};

Routes<void *, Gate> ticks;

void Tick(long long, void *data)
{
    if (auto gate = ticks.Find(data)) {
        std::lock_guard lock(gate->mutex);
        gate->tick = true;
        gate->cv.notify_all();
    }
}

void Invalidate(void *context, size_t size, [[maybe_unused]] long long begin)
{
    auto &gate = *static_cast<Gate *>(context);
#ifndef NDEBUG
    const auto parsed = PerfUs();
#endif
    std::lock_guard lock(gate.mutex);
#ifndef NDEBUG
    if (!gate.timing.chunks++) gate.timing.begin = begin;
    gate.timing.parsed += parsed - begin;
#endif
    // Only bypass the frame clock for an isolated, small update. A burst
    // falls back to coalescing, even if its packets are individually tiny.
    const auto now = std::chrono::steady_clock::now();
    gate.quickEcho = !gate.contentChanged && size <= 256 &&
        now - gate.lastOutput >= std::chrono::milliseconds(20);
    gate.lastOutput = now;
    gate.contentChanged = true;
    gate.dirty = true;
    gate.cv.notify_one();
}

void Render(RenderTarget &output, const std::shared_ptr<Gate> &gate)
{
    unsigned failures = 0;
    auto vsync = OH_NativeVSync_Create("TermKit", 7);
    bool clockFailed = false;
    static std::atomic<uintptr_t> nextTicket{1};
    auto ticket = reinterpret_cast<void *>(nextTicket.fetch_add(1, std::memory_order_relaxed));
    ticks.Add(ticket, gate);
    Viewport active{};
    int activeHeight = 0;
    bool following = true;
    double remainder = 0;
    double extent = -1;
    bool refresh = true;
    Grid grid{};
    Frame frame;
    std::unique_ptr<VtSession> history;
#ifndef NDEBUG
    unsigned frameId = 0;
#endif
    for (;;) {
        std::unique_lock lock(gate->mutex);
        gate->cv.wait(lock, [&]{
            return gate->stopped || (gate->size.width > 0 && (gate->frozen.lines.empty() ?
                (gate->dirty || gate->selectionRequest) : gate->scrollTop >= 0));
        });
        if (gate->stopped) break;
        if (history && gate->frozen.lines.empty()) {
            lock.unlock();
            history.reset();
            continue;
        }
        const auto size = gate->size;
        const int visible = gate->viewportHeight ? std::min(size.height, gate->viewportHeight) : size.height;
        const bool surfaceChanged = size.width != active.width || size.height != active.height;
        if (surfaceChanged || visible != activeHeight) {
            lock.unlock();
            Grid next{};
#ifndef NDEBUG
            const auto resizeStart = PerfUs();
#endif
            if (!ComputeGrid({size.width, visible}, next)) { OH_LOG_ERROR(LOG_APP, "Invalid display metrics"); break; }
            if (!gate->core.Resize(next.columns, next.rows, next.unit)) {
                OH_LOG_ERROR(LOG_APP, "VT resize failed");
                break;
            }
            active = size;
            activeHeight = visible;
            refresh = true;
            remainder = 0;
            extent = -1;
            grid = next;
#ifndef NDEBUG
            OH_LOG_INFO(LOG_APP, "TKPerf resizeUs=%{public}lld surfaceChanged=%{public}d rows=%{public}d", PerfUs() - resizeStart, surfaceChanged, grid.rows);
#endif
            continue;
        }
        if (gate->selectionRequest && !refresh && !failures && !frame.lines.empty() && !gate->follow &&
            (!gate->frozen.lines.empty() || gate->scrollTop < 0)) {
            const int request = gate->selectionRequest;
            const bool first = gate->frozen.lines.empty();
            const int height = 2 * grid.unit;
            const double top = first ? double(frame.topRow) * height - remainder : gate->scrollTop;
            gate->scrollTop = -1;
            lock.unlock();
            Frame view;
            double shift = remainder;
            bool ok = true;
            if (first && frame.historyRows) {
                history = std::make_unique<VtSession>();
                ok = gate->session.CloneForSelection(*history);
            }
            if (history) {
                ok = ok && history->ScrollTo(top, height, shift) && history->Snapshot(view, true) &&
                    view.columns == frame.columns && view.rows == frame.rows &&
                    output.Present(active, view, grid, shift);
            } else {
                view = frame;
            }
            lock.lock();
            if (gate->selectionRequest != request) continue;
            if (ok) {
                gate->frozen = std::move(view);
                gate->frozenUnit = grid.unit;
                gate->frozenShift = int(std::round(shift));
                gate->browsed = !first;
            }
            const double position = double(gate->frozen.topRow) * height - gate->frozenShift;
            const double limit = double(gate->frozen.historyRows) * height;
            lock.unlock();
            const bool sent = gate->events.Notify(following, limit, position, height, ok ? request : -request);
            lock.lock();
            if ((!ok || !sent) && gate->selectionRequest == request) {
                gate->selectionRequest = 0;
                gate->frozen = {};
                gate->selection = {};
                gate->dirty = true;
            }
            continue;
        }
        // The first frame replaces the previous session. Submit it immediately,
        // just like a drag already sampled by ArkUI during layout.
        if (!frame.lines.empty() && gate->scrollTop < 0 && !gate->quickEcho) {
            lock.unlock();
            const bool requested = vsync && OH_NativeVSync_RequestFrame(vsync, Tick, ticket) == 0;
            lock.lock();
            const bool ticked = gate->cv.wait_for(lock, std::chrono::milliseconds(requested && !clockFailed ? 50 : 16),
                [&]{ return gate->stopped || gate->tick; });
            if (gate->stopped) break;
            if (!ticked && !clockFailed) OH_LOG_WARN(LOG_APP, "VSync unavailable, using timed frames");
            clockFailed = !ticked;
            gate->tick = false;
        }
        refresh |= gate->contentChanged;
        gate->contentChanged = false;
        gate->quickEcho = false;
        if (gate->size.width != active.width || gate->size.height != active.height ||
            (gate->viewportHeight && std::min(active.height, gate->viewportHeight) != activeHeight)) continue;
        gate->dirty = false;
        const bool follow = gate->follow;
        gate->follow = false;
        const double top = gate->scrollTop;
        gate->scrollTop = -1;
        const int height = 2 * grid.unit;
#ifndef NDEBUG
        const auto timing = gate->timing;
        gate->timing = {};
        const auto snapshotStart = PerfUs();
#endif
        lock.unlock();
        if (follow) remainder = 0;
        const bool moved = top >= 0 && std::floor(top / height) != frame.topRow;
        if ((follow && !gate->session.Follow()) ||
            (top >= 0 && !gate->session.ScrollTo(top, height, remainder))) {
            OH_LOG_ERROR(LOG_APP, "VT viewport update failed");
            break;
        }
        const bool snapshot = refresh || moved || follow;
        if (snapshot && !gate->session.Snapshot(frame, true)) {
            OH_LOG_ERROR(LOG_APP, "VT snapshot failed"); break;
        }
        if (frame.following) remainder = 0;
        refresh = false;
#ifndef NDEBUG
        const auto paintStart = PerfUs();
#endif
        if (!output.Present(active, frame, grid, remainder)) {
            if (!failures) OH_LOG_ERROR(LOG_APP, "CPU submission failed, retrying with session attached");
            const auto delay = std::chrono::milliseconds(32 << std::min(failures, 5u));
            ++failures;
            lock.lock();
            gate->dirty = true;
            gate->cv.wait_for(lock, delay, [&]{
                return gate->stopped || gate->size.width != active.width || gate->size.height != active.height;
            });
            continue;
        }
        if (failures) OH_LOG_INFO(LOG_APP, "CPU submission recovered");
        failures = 0;
#ifndef NDEBUG
        const auto submitted = PerfUs();
        ++frameId;
        if (timing.chunks || snapshot || submitted - snapshotStart > 16000) {
            OH_LOG_INFO(LOG_APP, "TKPerf frame=%{public}u submitUs=%{public}lld rebuilt=%{public}d rows=%{public}zu feedUs=%{public}lld chunks=%{public}u parseUs=%{public}lld preSnapshotUs=%{public}lld snapshotUs=%{public}lld paintFlushUs=%{public}lld reuseText=%{public}d",
                frameId, submitted, snapshot ? frame.rebuiltRows : 0, frame.lines.size(), timing.begin, timing.chunks, timing.parsed, timing.chunks ? snapshotStart - timing.begin : 0,
                paintStart - snapshotStart, submitted - paintStart, output.ReusedText());
        }
#endif
        const double maxTop = double(frame.historyRows) * height;
        if (following != frame.following || extent != maxTop || follow) {
            following = frame.following;
            extent = maxTop;
            gate->events.Notify(following, extent, double(frame.topRow) * height - remainder, height);
        }
    }
    {
        std::lock_guard lock(gate->mutex);
        gate->stopped = true;
        gate->cv.notify_all();
    }
    ticks.Remove(ticket, gate.get());
    if (vsync) OH_NativeVSync_Destroy(vsync);
}

class Surface;
struct SessionHandle : TerminalPort {
    Surface *view = nullptr;
    std::unique_ptr<TerminalCore> core = std::make_unique<TerminalCore>();
};

using Component = OH_NativeXComponent;
Routes<Component *, Surface> surfaces;

// A physical window owns one thread and target, even between bindings. Only
// the worker clears job, after Render has released all references to the VT.
class WindowWorker {
public:
    explicit WindowWorker(void *window) : window(window), thread(&WindowWorker::Run, this) {}

    ~WindowWorker()
    {
        Drain();
        {
            std::lock_guard lock(mutex);
            closing = true;
            cv.notify_one();
        }
        thread.join();
    }

    void Submit(const std::shared_ptr<Gate> &gate)
    {
        std::lock_guard lock(mutex);
        job = gate;
        cv.notify_one();
    }

    void Drain()
    {
        std::unique_lock lock(mutex);
        if (!job) return;
        {
            std::lock_guard guard(job->mutex);
            job->stopped = true;
            job->cv.notify_one();
        }
        cv.wait(lock, [&]{ return !job; });
    }

    void *const window;

private:
    void Run()
    {
        RenderTarget output(static_cast<OHNativeWindow *>(window));
        std::unique_lock lock(mutex);
        for (;;) {
            cv.wait(lock, [&]{ return closing || job; });
            if (closing) return;
            lock.unlock();
            Render(output, job);
            output.ClearSession();
            lock.lock();
            job.reset();
            cv.notify_one();
        }
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::shared_ptr<Gate> job;
    bool closing = false;
    std::thread thread;
};
// One per XComponent, controlled by its UI thread. The VT may outlive the
// view, and SurfaceCreated may precede onLoad or repeat after SurfaceDestroyed.
class Surface {
public:
    explicit Surface(Component *component) : component(component) {}
    ~Surface() { Detach(); }

    void Start(void *window);
    void Change(void *window);
    void Stop(void *window);
    void Detach();
    napi_value BindSession(napi_env, napi_callback_info);
    napi_value UnbindSession(napi_env, napi_callback_info);
    napi_value ScrollTo(napi_env, napi_callback_info);
    napi_value SetViewportHeight(napi_env, napi_callback_info);
    napi_value FollowLatest(napi_env, napi_callback_info);
    napi_value FreezeSelection(napi_env, napi_callback_info);
    napi_value SelectAt(napi_env, napi_callback_info);
    napi_value SelectedText(napi_env, napi_callback_info);
    napi_value EncodePaste(napi_env, napi_callback_info);
    napi_value ObserveViewport(napi_env, napi_callback_info);

private:
    void StartRendering();
    void StopRendering();
    Component *const component;
    void *window = nullptr;
    SessionHandle *bound = nullptr;
    int visibleHeight = 0;
    ViewportEvents events;
    std::shared_ptr<Gate> current;
    std::unique_ptr<WindowWorker> worker;
};

void Surface::StopRendering()
{
    if (!current) return;
    current->core.SetView(nullptr, nullptr);
    worker->Drain();
    current.reset();
    events.epoch.reset();
}

void Surface::Change(void *changed)
{
    if (!current || changed != window) return;
    uint64_t width = 0, height = 0;
    if (OH_NativeXComponent_GetXComponentSize(component, window, &width, &height) != 0 ||
        !width || !height || width > INT32_MAX || height > INT32_MAX) {
        OH_LOG_ERROR(LOG_APP, "Invalid XComponent size");
        return;
    }
    std::lock_guard lock(current->mutex);
    current->size = {int(width), int(height)};
    current->dirty = true;
    current->cv.notify_one();
}

void Surface::StartRendering()
{
    if (!bound || current || !window || !events.listener) return;
    events.epoch = std::make_shared<char>();
    current = std::make_shared<Gate>(*bound->core, events);
    current->viewportHeight = visibleHeight;
    current->core.SetView(current.get(), Invalidate);
    Change(window);
    if (!worker) worker = std::make_unique<WindowWorker>(window);
    worker->Submit(current);
}

void Surface::Start(void *created)
{
    if (window != created) {
        StopRendering();
        worker.reset();
        window = created;
    }
    if (current) Change(window);
    else StartRendering();
}

void Surface::Stop(void *destroyed)
{
    if (window != destroyed) return;
    StopRendering();
    worker.reset();
    window = nullptr;
    if (bound) {
        events.epoch = std::make_shared<char>();
        events.Notify(true);
    }
}

void Surface::Detach()
{
    StopRendering();
    events.Reset();
    if (bound) bound->view = nullptr;
    bound = nullptr;
    visibleHeight = 0;
}

constexpr napi_type_tag SessionTag{0x302649b30b2f45a7ULL, 0x936164b60b732669ULL};

SessionHandle *GetSession(napi_env env, napi_value value)
{
    bool matches = false;
    napi_value external;
    void *ptr = nullptr;
    if (napi_check_object_type_tag(env, value, &SessionTag, &matches) != napi_ok || !matches ||
        napi_get_named_property(env, value, "terminalPort", &external) != napi_ok ||
        napi_get_value_external(env, external, &ptr) != napi_ok) return nullptr;
    return static_cast<SessionHandle *>(static_cast<TerminalPort *>(ptr));
}

void Close(SessionHandle *handle)
{
    if (handle->view) handle->view->Detach();
    handle->core.reset();
}

napi_value DisposeSession(napi_env env, napi_callback_info info)
{
    napi_value self;
    if (napi_get_cb_info(env, info, nullptr, nullptr, &self, nullptr) != napi_ok) return nullptr;
    if (auto handle = GetSession(env, self)) Close(handle);
    else napi_throw_type_error(env, nullptr, "Invalid terminal session");
    return nullptr;
}

napi_value CreateSession(napi_env env, napi_callback_info)
{
    auto handle = std::make_unique<SessionHandle>();
    handle->version = 4;
    handle->attach = [](TerminalPort *port, TerminalSource source) {
        const auto &core = static_cast<SessionHandle *>(port)->core;
        return core && core->Attach(source);
    };
    auto finalize = [](napi_env, void *ptr, void *) {
        auto *session = static_cast<SessionHandle *>(static_cast<TerminalPort *>(ptr));
        Close(session);
        delete session;
    };
    napi_value wrapper, external;
    if (!handle->core->vt.Init() || napi_create_object(env, &wrapper) != napi_ok ||
        napi_type_tag_object(env, wrapper, &SessionTag) != napi_ok ||
        napi_create_external(env, static_cast<TerminalPort *>(handle.get()), finalize, nullptr, &external) != napi_ok) {
        napi_throw_error(env, nullptr, "Failed to create terminal session");
        return nullptr;
    }
    handle.release();
    napi_property_descriptor members[] = {
        {"terminalPort", nullptr, nullptr, nullptr, nullptr, external, napi_default, nullptr},
        {"dispose", nullptr, DisposeSession, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    if (napi_define_properties(env, wrapper, 2, members) != napi_ok) {
        napi_throw_error(env, nullptr, "Failed to export terminal session");
        return nullptr;
    }
    return wrapper;
}

napi_value Surface::BindSession(napi_env env, napi_callback_info info)
{
    size_t count = 1;
    napi_value value;
    if (napi_get_cb_info(env, info, &count, &value, nullptr, nullptr) != napi_ok || count != 1) {
        napi_throw_type_error(env, nullptr, "Expected terminal session");
        return nullptr;
    }
    auto *handle = GetSession(env, value);
    if (!handle || !handle->core || bound || handle->view) {
        napi_throw_error(env, nullptr, "Invalid, closed or already bound terminal");
        return nullptr;
    }
    handle->view = this;
    bound = handle;
    return nullptr;
}

napi_value Surface::UnbindSession(napi_env, napi_callback_info)
{
    Detach();
    return nullptr;
}

napi_value Surface::ScrollTo(napi_env env, napi_callback_info info)
{
    size_t count = 1;
    napi_value arg;
    double top;
    if (napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) != napi_ok || count != 1 ||
        napi_get_value_double(env, arg, &top) != napi_ok || !std::isfinite(top) || top < 0) {
        napi_throw_type_error(env, nullptr, "Expected nonnegative scroll position");
        return nullptr;
    }
    if (current) {
        std::lock_guard lock(current->mutex);
        current->scrollTop = top;
        current->follow = false;
        current->dirty = true;
        current->cv.notify_one();
    }
    return nullptr;
}

napi_value Surface::SetViewportHeight(napi_env env, napi_callback_info info)
{
    size_t count = 1;
    napi_value arg;
    int32_t px;
    if (napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) != napi_ok || count != 1 ||
        napi_get_value_int32(env, arg, &px) != napi_ok || px <= 0) {
        napi_throw_type_error(env, nullptr, "Expected positive viewport height");
        return nullptr;
    }
    visibleHeight = px;
    if (current) {
        std::lock_guard lock(current->mutex);
        current->viewportHeight = px;
        current->dirty = true;
        current->cv.notify_one();
    }
    return nullptr;
}

napi_value Surface::FollowLatest(napi_env, napi_callback_info)
{
    if (current) {
        std::lock_guard lock(current->mutex);
        current->scrollTop = -1;
        current->follow = current->dirty = true;
        current->cv.notify_one();
    }
    return nullptr;
}

napi_value Surface::FreezeSelection(napi_env env, napi_callback_info info)
{
    napi_value arg;
    size_t count = 1;
    int32_t request;
    if (napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) != napi_ok || count != 1 ||
        napi_get_value_int32(env, arg, &request) != napi_ok || request < 0) {
        napi_throw_type_error(env, nullptr, "Expected a selection request identifier");
        return nullptr;
    }
    if (current) {
        std::lock_guard lock(current->mutex);
        if (!request && current->selectionRequest) {
            // Return to the position the user browsed, or resume following live output at the bottom.
            if (current->browsed && !current->frozen.lines.empty() && current->scrollTop < 0) {
                const auto &view = current->frozen;
                if (view.topRow == view.historyRows) current->follow = true;
                else current->scrollTop = double(view.topRow) * 2 * current->frozenUnit - current->frozenShift;
            }
            current->dirty = true;
        }
        current->selectionRequest = request;
        current->selection = {};
        current->browsed = false;
        current->frozen = {};
        current->cv.notify_one();
    }
    return nullptr;
}

napi_value Surface::SelectAt(napi_env env, napi_callback_info info)
{
    napi_value args[3];
    size_t count = 3;
    int32_t handle, x, y;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != 3 ||
        napi_get_value_int32(env, args[0], &handle) != napi_ok || handle < 0 || handle > 2 ||
        napi_get_value_int32(env, args[1], &x) != napi_ok || napi_get_value_int32(env, args[2], &y) != napi_ok) {
        napi_throw_type_error(env, nullptr, "Expected selection handle and pixel coordinates");
        return nullptr;
    }
    if (!current) return nullptr;
    int bounds[6];
    {
        std::lock_guard lock(current->mutex);
        const auto &frame = current->frozen;
        if (frame.lines.empty()) return nullptr;
        const int unit = current->frozenUnit, shift = current->frozenShift;
        const int column = std::clamp(x / unit - 1, 0, frame.columns - 1);
        const int pixel = std::clamp(y - unit, 0, int(frame.rows) * 2 * unit - 1);
        const int row = std::min((pixel - shift) / (2 * unit), int(frame.lines.size()) - 1);
        auto &selected = current->selection;
        const int index = row * frame.columns + column;
        if (handle == 0) {
            if (!selected.Word(frame, index)) return nullptr;
        } else {
            selected.Move(frame, handle == 1, index);
        }
        bounds[0] = selected.start;
        bounds[1] = selected.end;
        bounds[2] = frame.columns;
        bounds[3] = frame.rows;
        bounds[4] = unit;
        bounds[5] = shift - int(frame.topRow) * 2 * unit;
    }
    napi_value result, value;
    if (napi_create_array_with_length(env, 6, &result) != napi_ok) return nullptr;
    for (uint32_t i = 0; i < 6; ++i) {
        if (napi_create_int32(env, bounds[i], &value) != napi_ok ||
            napi_set_element(env, result, i, value) != napi_ok) return nullptr;
    }
    return result;
}

napi_value Surface::SelectedText(napi_env env, napi_callback_info)
{
    if (!current) return nullptr;
    std::string text;
    {
        std::lock_guard lock(current->mutex);
        if (current->frozen.lines.empty()) return nullptr;
        text = current->selection.Text();
    }
    napi_value value;
    return napi_create_string_utf8(env, text.data(), text.size(), &value) == napi_ok ? value : nullptr;
}

napi_value Surface::EncodePaste(napi_env env, napi_callback_info info)
{
    napi_value arg, result;
    size_t count = 1, length, copied;
    if (napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) != napi_ok || count != 1 ||
        napi_get_value_string_utf8(env, arg, nullptr, 0, &length) != napi_ok) {
        napi_throw_type_error(env, nullptr, "Expected clipboard text");
        return nullptr;
    }
    constexpr size_t maxInput = 1024 * 1024;
    if (!current || !length || length > maxInput) return nullptr;
    std::string text(length, '\0'), encoded;
    // The live application can change its input mode while the preview is open.
    if (napi_get_value_string_utf8(env, arg, text.data(), length + 1, &copied) != napi_ok || copied != length ||
        !current->session.EncodePaste(std::move(text), encoded) || encoded.size() > maxInput) return nullptr;
    return napi_create_string_utf8(env, encoded.data(), encoded.size(), &result) == napi_ok ? result : nullptr;
}

void DeliverViewport(napi_env env, napi_value callback, void *, void *data)
{
    std::unique_ptr<ScrollMetrics> metrics(static_cast<ScrollMetrics *>(data));
    if (!env || !callback || metrics->epoch.expired()) return;
    napi_value receiver, args[5];
    if (napi_get_undefined(env, &receiver) != napi_ok || napi_get_boolean(env, metrics->following, args) != napi_ok ||
        napi_create_double(env, metrics->extent, args + 1) != napi_ok ||
        napi_create_double(env, metrics->top, args + 2) != napi_ok ||
        napi_create_int32(env, metrics->rowHeight, args + 3) != napi_ok ||
        napi_create_int32(env, metrics->selectionRequest, args + 4) != napi_ok ||
        napi_call_function(env, receiver, callback, 5, args, nullptr) != napi_ok)
        OH_LOG_ERROR(LOG_APP, "Viewport callback failed");
}

napi_value Surface::ObserveViewport(napi_env env, napi_callback_info info)
{
    size_t count = 1;
    napi_value callback, name;
    if (napi_get_cb_info(env, info, &count, &callback, nullptr, nullptr) != napi_ok) return nullptr;
    StopRendering();
    events.Reset();
    if (count && (napi_create_string_utf8(env, "TermKitViewport", NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_threadsafe_function(env, callback, nullptr, name, 0, 1, nullptr, nullptr, nullptr,
            DeliverViewport, &events.listener) != napi_ok)) {
        napi_throw_error(env, nullptr, "Viewport listener registration failed");
        return nullptr;
    }
    StartRendering();
    return nullptr;
}

constexpr napi_type_tag SurfaceTag{0x3b6af2c6d64749b0ULL, 0x9212c08866ab19c3ULL};

template<napi_value (Surface::*Method)(napi_env, napi_callback_info)>
napi_value ViewCall(napi_env env, napi_callback_info info)
{
    napi_value self;
    void *ptr = nullptr;
    bool valid = false;
    if (napi_get_cb_info(env, info, nullptr, nullptr, &self, nullptr) != napi_ok ||
        napi_check_object_type_tag(env, self, &SurfaceTag, &valid) != napi_ok || !valid ||
        napi_unwrap(env, self, &ptr) != napi_ok || !ptr) {
        napi_throw_type_error(env, nullptr, "Invalid terminal surface");
        return nullptr;
    }
    auto &view = *static_cast<std::shared_ptr<Surface> *>(ptr);
    return ((*view).*Method)(env, info);
}

template<void (Surface::*Method)(void *)>
void WindowCall(Component *component, void *window)
{
    if (auto view = surfaces.Find(component)) ((*view).*Method)(window);
}

napi_value Init(napi_env env, napi_value exports)
{
    napi_value value;
    void *native = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &value) != napi_ok ||
        napi_unwrap(env, value, &native) != napi_ok || !native) {
        napi_throw_error(env, nullptr, "TermKit requires an XComponent");
        return nullptr;
    }
    auto component = static_cast<Component *>(native);
    auto view = std::make_unique<std::shared_ptr<Surface>>(std::make_shared<Surface>(component));
    auto finalize = [](napi_env, void *ptr, void *hint) {
        std::unique_ptr<std::shared_ptr<Surface>> owner(static_cast<std::shared_ptr<Surface> *>(ptr));
        surfaces.Remove(static_cast<Component *>(hint), owner->get());
    };
    if (napi_type_tag_object(env, exports, &SurfaceTag) != napi_ok ||
        napi_wrap(env, exports, view.get(), finalize, component, nullptr) != napi_ok) {
        napi_throw_error(env, nullptr, "Failed to initialize terminal surface");
        return nullptr;
    }
    surfaces.Add(component, *view.release());
    static OH_NativeXComponent_Callback callbacks{WindowCall<&Surface::Start>, WindowCall<&Surface::Change>,
        WindowCall<&Surface::Stop>, nullptr};
    napi_property_descriptor controls[] = {
        {"createSession", nullptr, CreateSession, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"bindSession", nullptr, ViewCall<&Surface::BindSession>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"unbindSession", nullptr, ViewCall<&Surface::UnbindSession>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setViewportHeight", nullptr, ViewCall<&Surface::SetViewportHeight>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"scrollTo", nullptr, ViewCall<&Surface::ScrollTo>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"followLatest", nullptr, ViewCall<&Surface::FollowLatest>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"observeViewport", nullptr, ViewCall<&Surface::ObserveViewport>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"freezeSelection", nullptr, ViewCall<&Surface::FreezeSelection>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"selectAt", nullptr, ViewCall<&Surface::SelectAt>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"selectedText", nullptr, ViewCall<&Surface::SelectedText>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"encodePaste", nullptr, ViewCall<&Surface::EncodePaste>, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    if (napi_define_properties(env, exports, sizeof(controls) / sizeof(controls[0]), controls) != napi_ok ||
        OH_NativeXComponent_RegisterCallback(static_cast<OH_NativeXComponent *>(native), &callbacks) != 0) {
        napi_throw_error(env, nullptr, "TermKit XComponent registration failed");
    }
    return exports;
}
} // namespace

extern "C" __attribute__((constructor)) void RegisterTermKit()
{
    static napi_module module{1, 0, nullptr, Init, "termkit", nullptr, {nullptr}};
    napi_module_register(&module);
}
