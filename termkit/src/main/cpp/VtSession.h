#pragma once
#include <ghostty/vt.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct Run {
    static constexpr uint32_t DefaultBackground = 0xff101924;
    int x;
    uint32_t color;
    std::string text;
    int columns = 0;
    uint32_t background = DefaultBackground;
    bool bold = false, italic = false, underline = false, strike = false, overline = false;
};

using RowRuns = std::vector<Run>;
struct Frame {
    std::vector<std::shared_ptr<const RowRuns>> lines;
    std::vector<bool> wrapped; // The following physical row continues this logical line.
    int rebuiltRows = 0;
    int cursorX = -1, cursorY = -1;
    uint16_t columns = 0, rows = 0;
    bool following = true;
    size_t historyRows = 0, topRow = 0;
};

// Initialize before use and destroy only after all callers have stopped.
class VtSession {
public:
    VtSession() = default;
    ~VtSession();
    bool Init();
    // Initialize a fresh, unshared destination with an independent viewport and history.
    bool CloneForSelection(VtSession &dest);
    bool SetReply(void *context, void (*reply)(void *, const char *, size_t));
    bool Resize(uint16_t columns, uint16_t rows, uint32_t cellWidth, uint32_t cellHeight);
    void Feed(const char *data, size_t size);
    bool EncodePaste(std::string text, std::string &out);
    bool Scroll(int64_t delta);
    // Absolute position from the oldest row. Draw the frame at offsetPx in (-rowHeight, 0].
    bool ScrollTo(double topPx, int rowHeight, double &offsetPx);
    bool Follow();
    bool IsFollowing(bool &following);
    // When scrolled back, extraRow includes the following row at y == frame.rows.
    bool Snapshot(Frame &frame, bool extraRow = false);
private:
    bool InitRenderState();
    bool ViewportLocked(size_t &historyRows, size_t &topRow);
    bool IsFollowingLocked(bool &following);
    std::mutex mutex;
    uint64_t revision = 0;
    std::mutex snapshotMutex;
    uint64_t cachedRevision = 0;
    Frame cached;
    GhosttyTerminal terminal = nullptr;
    void *replyContext = nullptr;
    void (*reply)(void *, const char *, size_t) = nullptr;
    GhosttyRenderState state = nullptr;
    GhosttyRenderStateRowIterator rows = nullptr;
    GhosttyRenderStateRowCells cells = nullptr;
};
