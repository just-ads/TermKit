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
#include "include/TerminalPort.h"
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
        if (surface) OH_Drawing_SurfaceDestroy(surface);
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
    bool Resize(OHNativeWindow *window, int width, int height)
    {
        if (surface) OH_Drawing_SurfaceDestroy(surface);
        OH_Drawing_Image_Info info{width, height, COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_OPAQUE};
        surface = open(context, info, window);
        return surface != nullptr;
    }
    bool Present(const Frame &frame, int unit, int offset, const TextLayer &layer)
    {
        auto canvas = OH_Drawing_SurfaceGetCanvas(surface);
        return canvas && PaintText(canvas, unit, frame, offset, layer) &&
            PaintCursor(canvas, unit, frame, offset) && flush(surface) == OH_DRAWING_SUCCESS;
    }
private:
    void *library = nullptr;
    OH_Drawing_GpuContext *context = nullptr;
    OH_Drawing_Surface *surface = nullptr;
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
                if (gpu && (!resize || gpu->Resize(window, size.width, size.height)) &&
                    gpu->Present(frame, grid.unit, offset, layer)) {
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
struct Gate {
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
    VtSession session;
    TerminalSource source{};
    std::mutex mutex;
    std::condition_variable cv;
    bool tick = false;
    bool stopped = false;
    bool dirty = false;
};

// Single surface: keep no window pointer or heap ticket in the VSync callback.
std::mutex callbackMutex;
napi_threadsafe_function viewportListener = nullptr;

struct ScrollMetrics {
    bool following;
    double extent;
    double top;
    int rowHeight;
    int selectionRequest;
};

bool NotifyViewport(bool following, double extent = 0, double top = 0, int rowHeight = 0, int request = 0)
{
    std::lock_guard guard(callbackMutex);
    if (!viewportListener) return false;
    auto metrics = new ScrollMetrics{following, extent, top, rowHeight, request};
    const auto status = napi_call_threadsafe_function(viewportListener, metrics, napi_tsfn_nonblocking);
    if (status != napi_ok) delete metrics;
    if (status == napi_closing) viewportListener = nullptr;
    else if (status != napi_ok) OH_LOG_ERROR(LOG_APP, "Viewport notification failed");
    return status == napi_ok;
}
std::weak_ptr<Gate> target;
uintptr_t generation = 0;

void Tick(long long, void *data)
{
    std::lock_guard guard(callbackMutex);
    if (reinterpret_cast<uintptr_t>(data) != generation) return;
    if (auto gate = target.lock()) {
        std::lock_guard lock(gate->mutex);
        gate->tick = true;
        gate->cv.notify_all();
    }
}

void Write(void *context, const char *data, size_t size)
{
    auto &gate = *static_cast<Gate *>(context);
#ifndef NDEBUG
    const auto begin = PerfUs();
#endif
    gate.session.Feed(data, size);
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

void Render(OHNativeWindow *window, std::shared_ptr<Gate> gate)
{
    if (!gate->session.Init()) { OH_LOG_ERROR(LOG_APP, "VT init failed"); return; }
    RenderTarget output(window);
    unsigned failures = 0;
    auto vsync = OH_NativeVSync_Create("TermKit", 7);
    bool clockFailed = false;
    void *ticket;
    {
        std::lock_guard guard(callbackMutex);
        target = gate;
        ticket = reinterpret_cast<void *>(++generation);
    }
    TerminalSource source{};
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
                (gate->dirty || gate->selectionRequest || (!source.start && gate->source.start)) : gate->scrollTop >= 0));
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
            const bool changed = next.columns != grid.columns || next.rows != grid.rows;
            if ((changed || next.unit != grid.unit) &&
                !gate->session.Resize(next.columns, next.rows, next.unit, 2 * next.unit)) {
                OH_LOG_ERROR(LOG_APP, "VT resize failed");
                break;
            }
            active = size;
            activeHeight = visible;
            refresh = true;
            remainder = 0;
            extent = -1;
            grid = next;
            if (changed && source.resize) source.resize(grid.columns, grid.rows);
#ifndef NDEBUG
            OH_LOG_INFO(LOG_APP, "TKPerf resizeUs=%{public}lld surfaceChanged=%{public}d rows=%{public}d", PerfUs() - resizeStart, surfaceChanged, grid.rows);
#endif
            continue;
        }
        if (!source.start && gate->source.start) {
            source = gate->source;
            lock.unlock();
            if (source.reply && !gate->session.SetReply(source.reply)) {
                OH_LOG_ERROR(LOG_APP, "VT reply setup failed");
                break;
            }
            source.start({gate.get(), Write});
            if (source.resize) source.resize(grid.columns, grid.rows);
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
            const bool sent = NotifyViewport(following, limit, position, height, ok ? request : -request);
            lock.lock();
            if ((!ok || !sent) && gate->selectionRequest == request) {
                gate->selectionRequest = 0;
                gate->frozen = {};
                gate->selection = {};
                gate->dirty = true;
            }
            continue;
        }
        // ArkUI already sampled the drag during layout. Don't wait a second display cycle.
        if (gate->scrollTop < 0 && !gate->quickEcho) {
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
        if (source.frameBegin) source.frameBegin();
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
            if (source.frameEnd) source.frameEnd();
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
        if (source.frameEnd) source.frameEnd();
        const double maxTop = double(frame.historyRows) * height;
        if (following != frame.following || extent != maxTop || follow) {
            following = frame.following;
            extent = maxTop;
            NotifyViewport(following, extent, double(frame.topRow) * height - remainder, height);
        }
    }
    {
        std::lock_guard lock(gate->mutex);
        gate->stopped = true;
        gate->cv.notify_all();
    }
    if (source.stop) source.stop();
    if (vsync) OH_NativeVSync_Destroy(vsync);
}

std::shared_ptr<Gate> current;
TerminalSource attached{};
std::thread worker;
// XComponent onLoad and surface callbacks are serialized on the UI thread.
void Attach(TerminalSource source)
{
    attached = source;
    if (!current) return;
    std::lock_guard lock(current->mutex);
    current->source = source;
    current->cv.notify_one();
}
void Stop(OH_NativeXComponent *, void *)
{
    if (!current) return;
    {
        std::lock_guard lock(current->mutex);
        current->stopped = true;
        current->cv.notify_one();
    }
    worker.join();
    current.reset();
    NotifyViewport(true);
}

void Change(OH_NativeXComponent *component, void *window)
{
    if (!current) return;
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

void Start(OH_NativeXComponent *component, void *window)
{
    Stop(component, window);
    current = std::make_shared<Gate>();
    current->source = attached;
    Change(component, window);
    worker = std::thread(Render, static_cast<OHNativeWindow *>(window), current);
}

napi_value ScrollTo(napi_env env, napi_callback_info info)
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

napi_value SetViewportHeight(napi_env env, napi_callback_info info)
{
    size_t count = 1;
    napi_value arg;
    int32_t px;
    if (napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) != napi_ok || count != 1 ||
        napi_get_value_int32(env, arg, &px) != napi_ok || px <= 0) {
        napi_throw_type_error(env, nullptr, "Expected positive viewport height");
        return nullptr;
    }
    if (current) {
        std::lock_guard lock(current->mutex);
        current->viewportHeight = px;
        current->dirty = true;
        current->cv.notify_one();
    }
    return nullptr;
}

napi_value FollowLatest(napi_env, napi_callback_info)
{
    if (current) {
        std::lock_guard lock(current->mutex);
        current->scrollTop = -1;
        current->follow = current->dirty = true;
        current->cv.notify_one();
    }
    return nullptr;
}

napi_value FreezeSelection(napi_env env, napi_callback_info info)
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

napi_value SelectAt(napi_env env, napi_callback_info info)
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

napi_value SelectedText(napi_env env, napi_callback_info)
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

napi_value EncodePaste(napi_env env, napi_callback_info info)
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
    if (!env || !callback) return;
    napi_value receiver, args[5];
    if (napi_get_undefined(env, &receiver) != napi_ok || napi_get_boolean(env, metrics->following, args) != napi_ok ||
        napi_create_double(env, metrics->extent, args + 1) != napi_ok ||
        napi_create_double(env, metrics->top, args + 2) != napi_ok ||
        napi_create_int32(env, metrics->rowHeight, args + 3) != napi_ok ||
        napi_create_int32(env, metrics->selectionRequest, args + 4) != napi_ok ||
        napi_call_function(env, receiver, callback, 5, args, nullptr) != napi_ok)
        OH_LOG_ERROR(LOG_APP, "Viewport callback failed");
}

napi_value ObserveViewport(napi_env env, napi_callback_info info)
{
    size_t count = 1;
    napi_value callback, name;
    if (napi_get_cb_info(env, info, &count, &callback, nullptr, nullptr) != napi_ok) return nullptr;
    std::lock_guard guard(callbackMutex);
    if (viewportListener) {
        napi_release_threadsafe_function(viewportListener, napi_tsfn_abort);
        viewportListener = nullptr;
    }
    if (count && (napi_create_string_utf8(env, "TermKitViewport", NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_threadsafe_function(env, callback, nullptr, name, 0, 1, nullptr, nullptr, nullptr,
            DeliverViewport, &viewportListener) != napi_ok)) {
        napi_throw_error(env, nullptr, "Viewport listener registration failed");
    }
    return nullptr;
}

napi_value Init(napi_env env, napi_value exports)
{
    napi_value value, external;
    static TerminalPort port{3, Attach};
    attached = {};
    void *native = nullptr;
    static OH_NativeXComponent_Callback callbacks{Start, Change, Stop, nullptr};
    napi_property_descriptor controls[] = {
        {"setViewportHeight", nullptr, SetViewportHeight, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"scrollTo", nullptr, ScrollTo, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"followLatest", nullptr, FollowLatest, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"observeViewport", nullptr, ObserveViewport, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"freezeSelection", nullptr, FreezeSelection, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"selectAt", nullptr, SelectAt, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"selectedText", nullptr, SelectedText, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"encodePaste", nullptr, EncodePaste, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    if (napi_define_properties(env, exports, sizeof(controls) / sizeof(controls[0]), controls) != napi_ok ||
        napi_create_external(env, &port, nullptr, nullptr, &external) != napi_ok ||
        napi_set_named_property(env, exports, "terminalPort", external) != napi_ok ||
        napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &value) != napi_ok ||
        napi_unwrap(env, value, &native) != napi_ok || !native ||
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
