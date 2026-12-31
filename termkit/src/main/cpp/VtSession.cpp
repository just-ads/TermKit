#include "VtSession.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
bool ReadColor(GhosttyRenderStateRowCells cells, GhosttyRenderStateRowCellsData key, uint32_t &color)
{
    GhosttyColorRgb rgb{};
    const auto result = ghostty_render_state_row_cells_get(cells, key, &rgb);
    if (result == GHOSTTY_NO_VALUE) return true;
    if (result != GHOSTTY_SUCCESS) return false;
    color = 0xff000000u | (rgb.r << 16) | (rgb.g << 8) | rgb.b;
    return true;
}

bool ReadStyle(GhosttyRenderStateRowCells cells, Run &run, bool &hidden)
{
    GhosttyStyle style{};
    if (ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &style) != GHOSTTY_SUCCESS ||
        !ReadColor(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR, run.color) ||
        !ReadColor(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR, run.background)) return false;

    if (style.flags & GHOSTTY_STYLE_FLAG_INVERSE) std::swap(run.color, run.background);
    hidden = style.flags & GHOSTTY_STYLE_FLAG_INVISIBLE;
    if (hidden) return true;
    if (style.flags & GHOSTTY_STYLE_FLAG_FAINT) {
        // Average each channel with its effective background, without cross-channel carries.
        run.color = (run.color & run.background) + (((run.color ^ run.background) & 0xfefefefeu) >> 1);
    }
    run.bold = style.flags & GHOSTTY_STYLE_FLAG_BOLD;
    run.italic = style.flags & GHOSTTY_STYLE_FLAG_ITALIC;
    run.underline = GHOSTTY_STYLE_UNDERLINE(style) != 0;
    run.strike = style.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH;
    run.overline = style.flags & GHOSTTY_STYLE_FLAG_OVERLINE;
    return true;
}

bool SameStyle(const Run &a, const Run &b)
{
    return a.color == b.color && a.background == b.background && a.bold == b.bold && a.italic == b.italic &&
        a.underline == b.underline && a.strike == b.strike && a.overline == b.overline;
}

bool SameRun(const Run &a, const Run &b)
{
    return a.x == b.x && a.columns == b.columns && a.text == b.text && SameStyle(a, b);
}
} // namespace

bool VtSession::Init()
{
    // Ghostty retains history in memory and evicts whole pages, so this is approximate.
    size_t scrollbackBytes = 8 * 1024 * 1024;
    // Allow snapshots between writes that split a UTF-8 codepoint or escape sequence.
    size_t continuationBytes = 64 * 1024;
    GhosttyTerminalModeConfig graphemes{GHOSTTY_MODE_GRAPHEME_CLUSTER, true};
    return !terminal && ghostty_terminal_new(nullptr, &terminal, 80, 24) == GHOSTTY_SUCCESS &&
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &scrollbackBytes) == GHOSTTY_SUCCESS &&
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_CONTINUATION_MAX_BYTES, &continuationBytes) == GHOSTTY_SUCCESS &&
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_MODE_DEFAULT, &graphemes) == GHOSTTY_SUCCESS &&
        InitRenderState();
}

bool VtSession::InitRenderState()
{
    return ghostty_render_state_new(nullptr, &state) == GHOSTTY_SUCCESS &&
        ghostty_render_state_row_iterator_new(nullptr, &rows) == GHOSTTY_SUCCESS &&
        ghostty_render_state_row_cells_new(nullptr, &cells) == GHOSTTY_SUCCESS;
}

bool VtSession::CloneForSelection(VtSession &dest)
{
    if (&dest == this || dest.terminal) return false;
    uint8_t *bytes = nullptr;
    size_t length = 0, historyRows, topRow;
    {
        std::lock_guard lock(mutex);
        if (!ViewportLocked(historyRows, topRow) ||
            ghostty_snapshot_encode_alloc(terminal, nullptr, &bytes, &length) != GHOSTTY_SUCCESS) return false;
    }

    GhosttySnapshotDecoder decoder = nullptr;
    const bool decoded = ghostty_snapshot_decoder_new_buf(nullptr, &decoder, bytes, length) == GHOSTTY_SUCCESS &&
        ghostty_snapshot_decoder_decode(decoder, &dest.terminal) == GHOSTTY_SUCCESS;
    ghostty_snapshot_decoder_free(decoder);
    ghostty_free(nullptr, bytes, length);
    if (!decoded) return false;

    // Ghostty restores the active area, not the source's scroll position.
    std::lock_guard lock(dest.mutex);
    size_t restoredHistory, restoredTop;
    if (!dest.ViewportLocked(restoredHistory, restoredTop) || restoredHistory != historyRows) return false;
    if (restoredTop != topRow) {
        GhosttyTerminalScrollViewport scroll{};
        scroll.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW;
        scroll.value.row = topRow;
        if (ghostty_terminal_scroll_viewport(dest.terminal, scroll) != GHOSTTY_SUCCESS) return false;
    }
    return dest.InitRenderState();
}

VtSession::~VtSession()
{
    if (cells) ghostty_render_state_row_cells_free(cells);
    if (rows) ghostty_render_state_row_iterator_free(rows);
    if (state) ghostty_render_state_free(state);
    if (terminal) ghostty_terminal_free(terminal);
}

bool VtSession::Resize(uint16_t columns, uint16_t rows, uint32_t cellWidth, uint32_t cellHeight)
{
    if (!columns || !rows || !cellWidth || !cellHeight ||
        cellWidth > UINT32_MAX / columns || cellHeight > UINT32_MAX / rows) return false;
    std::lock_guard lock(mutex);
    ++revision;
    return terminal && ghostty_terminal_resize(terminal, columns, rows, cellWidth, cellHeight) == GHOSTTY_SUCCESS;
}

bool VtSession::SetReply(void *context, void (*callback)(void *, const char *, size_t))
{
    // Installed before the first input batch. Ghostty calls back synchronously during Feed.
    std::lock_guard lock(mutex);
    replyContext = context;
    reply = callback;
    GhosttyTerminalWritePtyFn send = [](GhosttyTerminal, void *context, const uint8_t *bytes, size_t length) {
        auto *vt = static_cast<VtSession *>(context);
        vt->reply(vt->replyContext, reinterpret_cast<const char *>(bytes), length);
    };
    return ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_USERDATA, this) == GHOSTTY_SUCCESS &&
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_WRITE_PTY, reinterpret_cast<const void *>(send)) == GHOSTTY_SUCCESS;
}

void VtSession::Feed(const char *data, size_t size)
{
    std::lock_guard lock(mutex);
    ++revision;
    ghostty_terminal_vt_write(terminal, reinterpret_cast<const uint8_t *>(data), size);
}

bool VtSession::EncodePaste(std::string text, std::string &out)
{
    out.clear();
    if (text.empty()) return false;

    size_t length = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char byte = text[i];
        // Reject controls before Ghostty can substitute spaces. UTF-8 C1 is C2 80..9F.
        if ((byte < 0x20 && byte != '\t' && byte != '\r' && byte != '\n') || byte == 0x7f ||
            (byte == 0xc2 && i + 1 < text.size() && (text[i + 1] & 0xe0) == 0x80)) return false;
        if (byte == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            text[length++] = '\n';
        } else {
            text[length++] = text[i];
        }
    }

    GhosttyTerminalModeConfig mode{GHOSTTY_MODE_BRACKETED_PASTE, false};
    {
        std::lock_guard lock(mutex);
        if (!terminal || ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_MODE, &mode) != GHOSTTY_SUCCESS)
            return false;
    }
    size_t needed = 0;
    if (ghostty_paste_encode(text.data(), length, mode.value, nullptr, 0, &needed) != GHOSTTY_OUT_OF_SPACE)
        return false;
    out.resize(needed);
    size_t written = 0;
    if (ghostty_paste_encode(text.data(), length, mode.value, reinterpret_cast<uint8_t *>(out.data()),
            out.size(), &written) != GHOSTTY_SUCCESS || written != needed) {
        out.clear();
        return false;
    }
    return true;
}

bool VtSession::Scroll(int64_t delta)
{
    GhosttyTerminalScrollViewport scroll{};
    scroll.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA;
    // The ABI uses intptr_t; even on 32-bit targets this spans all retained rows.
    scroll.value.delta = static_cast<intptr_t>(std::clamp<int64_t>(delta, -INT32_MAX, INT32_MAX));
    std::lock_guard lock(mutex);
    return terminal && ghostty_terminal_scroll_viewport(terminal, scroll) == GHOSTTY_SUCCESS;
}

bool VtSession::ViewportLocked(size_t &historyRows, size_t &topRow)
{
    GhosttyTerminalScrollbar bar{};
    if (!terminal || ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &bar) != GHOSTTY_SUCCESS)
        return false;
    historyRows = bar.total > bar.len ? static_cast<size_t>(bar.total - bar.len) : 0;
    topRow = static_cast<size_t>(bar.offset);
    return true;
}

bool VtSession::ScrollTo(double topPx, int rowHeight, double &offsetPx)
{
    if (rowHeight <= 0 || !std::isfinite(topPx)) return false;
    std::lock_guard lock(mutex);
    size_t historyRows, topRow;
    if (!ViewportLocked(historyRows, topRow)) return false;
    const double bottom = static_cast<double>(historyRows) * rowHeight;
    const double target = std::clamp(topPx, 0.0, bottom);
    const size_t row = static_cast<size_t>(std::floor(target / rowHeight));
    if (row != topRow) {
        GhosttyTerminalScrollViewport scroll{};
        scroll.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW;
        scroll.value.row = row;
        if (ghostty_terminal_scroll_viewport(terminal, scroll) != GHOSTTY_SUCCESS) return false;
    }
    offsetPx = static_cast<double>(row) * rowHeight - target;
    return true;
}

bool VtSession::Follow()
{
    GhosttyTerminalScrollViewport scroll{};
    scroll.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM;
    std::lock_guard lock(mutex);
    return terminal && ghostty_terminal_scroll_viewport(terminal, scroll) == GHOSTTY_SUCCESS;
}

bool VtSession::IsFollowingLocked(bool &following)
{
    return terminal && ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_VIEWPORT_ACTIVE, &following) == GHOSTTY_SUCCESS;
}

bool VtSession::IsFollowing(bool &following)
{
    std::lock_guard lock(mutex);
    return IsFollowingLocked(following);
}

bool VtSession::Snapshot(Frame &frame, bool extraRow)
{
    // Serialize render-state reuse without blocking terminal writes during row traversal.
    std::lock_guard snapshotLock(snapshotMutex);
    // Overscan extends the row iterator without moving the viewport or resizing the terminal.
    GhosttyRenderStateOverscan overscan{};
    overscan.below = extraRow ? 1 : 0;
    if (ghostty_render_state_set(state, GHOSTTY_RENDER_STATE_OPT_OVERSCAN, &overscan) != GHOSTTY_SUCCESS)
        return false;
    uint64_t snapshotRevision;
    {
        std::lock_guard lock(mutex);
        snapshotRevision = revision;
        if (!ViewportLocked(frame.historyRows, frame.topRow) || !IsFollowingLocked(frame.following) ||
            ghostty_render_state_begin_update(state, terminal) != GHOSTTY_SUCCESS) return false;
    }
    if (ghostty_render_state_end_update(state) != GHOSTTY_SUCCESS) return false;
    auto get = [this](GhosttyRenderStateData key, void *out) {
        return ghostty_render_state_get(state, key, out) == GHOSTTY_SUCCESS;
    };
    bool visible, inView;
    if (!get(GHOSTTY_RENDER_STATE_DATA_COLS, &frame.columns) ||
        !get(GHOSTTY_RENDER_STATE_DATA_ROWS, &frame.rows) ||
        !get(GHOSTTY_RENDER_STATE_DATA_CURSOR_VISIBLE, &visible) ||
        !get(GHOSTTY_RENDER_STATE_DATA_CURSOR_VIEWPORT_HAS_VALUE, &inView) ||
        !get(GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &rows)) return false;
    GhosttyRenderStateDirty dirty;
    if (!get(GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty)) return false;
    frame.cursorX = frame.cursorY = -1;
    if (visible && inView) {
        uint16_t x, y;
        if (!get(GHOSTTY_RENDER_STATE_DATA_CURSOR_VIEWPORT_X, &x) ||
            !get(GHOSTTY_RENDER_STATE_DATA_CURSOR_VIEWPORT_Y, &y)) return false;
        frame.cursorX = x;
        frame.cursorY = y;
    }
    const int count = frame.rows + (extraRow && frame.topRow < frame.historyRows ? 1 : 0);
    // Dirty flags refer to the previous render state, not the caller's Frame.
    // Keep immutable rows so another snapshot cannot change an outstanding frame.
    const bool rebuild = dirty == GHOSTTY_RENDER_STATE_DIRTY_FULL || cached.columns != frame.columns ||
        cached.rows != frame.rows || cached.topRow != frame.topRow || cached.lines.size() != size_t(count);
    // History offsets identify the same text only until a write or reflow can recycle rows.
    const bool shifted = cached.topRow != frame.topRow && cachedRevision == snapshotRevision &&
        cached.historyRows == frame.historyRows && cached.columns == frame.columns && cached.rows == frame.rows;
    frame.lines.resize(count);
    frame.wrapped.resize(count);
    frame.rebuiltRows = 0;
    std::vector<uint8_t> bytes(32);
    for (int y = 0; y < count; ++y) {
        if (!ghostty_render_state_row_iterator_next(rows)) return false;
        const size_t row = frame.topRow + y;
        if (shifted && row >= cached.topRow && row - cached.topRow < cached.lines.size()) {
            frame.lines[y] = cached.lines[row - cached.topRow];
            frame.wrapped[y] = cached.wrapped[row - cached.topRow];
            continue;
        }
        if (!rebuild) {
            bool changed;
            if (ghostty_render_state_row_get(rows, GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY, &changed) != GHOSTTY_SUCCESS)
                return false;
            if (!changed) {
                frame.lines[y] = cached.lines[y];
                frame.wrapped[y] = cached.wrapped[y];
                continue;
            }
        }
        GhosttyRow raw;
        bool wrapped;
        if (ghostty_render_state_row_get(rows, GHOSTTY_RENDER_STATE_ROW_DATA_RAW, &raw) != GHOSTTY_SUCCESS ||
            ghostty_row_get(raw, GHOSTTY_ROW_DATA_WRAP, &wrapped) != GHOSTTY_SUCCESS) return false;
        frame.wrapped[y] = wrapped;
        auto line = std::make_shared<RowRuns>();
        ++frame.rebuiltRows;
        if (ghostty_render_state_row_get(rows, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &cells) != GHOSTTY_SUCCESS)
            return false;
        int x = -1;
        bool previousAscii = false;
        while (ghostty_render_state_row_cells_next(cells)) {
            ++x;
            GhosttyCell cell;
            GhosttyCellWide width;
            if (ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &cell) != GHOSTTY_SUCCESS ||
                ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &width) != GHOSTTY_SUCCESS) return false;
            if (width == GHOSTTY_CELL_WIDE_SPACER_TAIL || width == GHOSTTY_CELL_WIDE_SPACER_HEAD) continue;

            Run run{x, 0xffc6d4e4, {}};
            run.columns = width == GHOSTTY_CELL_WIDE_WIDE ? 2 : 1;
            bool hidden;
            if (!ReadStyle(cells, run, hidden)) return false;
            GhosttyBuffer buf{bytes.data(), bytes.size(), 0};
            auto result = ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8, &buf);
            if (result == GHOSTTY_OUT_OF_SPACE) {
                bytes.resize(buf.len);
                buf = {bytes.data(), bytes.size(), 0};
                result = ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8, &buf);
            }
            if (result != GHOSTTY_SUCCESS) return false;
            if (hidden || !buf.len) {
                if (run.background == Run::DefaultBackground && !run.underline && !run.strike && !run.overline) continue;
                run.text.assign(run.columns, ' ');
            } else {
                run.text.assign(reinterpret_cast<const char *>(buf.ptr), buf.len);
            }
            const bool ascii = run.columns == 1 && run.text.size() == 1 && static_cast<unsigned char>(run.text[0]) < 128;
            if (ascii && previousAscii) {
                auto &last = line->back();
                if (last.x + last.columns == x && SameStyle(last, run)) {
                    last.text += run.text;
                    ++last.columns;
                    continue;
                }
            }
            previousAscii = ascii;
            line->push_back(std::move(run));
        }
        // Ghostty can mark the old and new cursor rows dirty even when no glyph changed.
        if (!rebuild && std::equal(line->begin(), line->end(), cached.lines[y]->begin(),
            cached.lines[y]->end(), SameRun)) {
            frame.lines[y] = cached.lines[y];
        } else {
            frame.lines[y] = std::move(line);
        }
    }
    if (ghostty_render_state_clean(state) != GHOSTTY_SUCCESS) return false;
    cached = frame;
    cachedRevision = snapshotRevision;
    return true;
}
