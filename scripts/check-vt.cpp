#include "Selection.h"
#include "TerminalCore.h"
#include "VtSession.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>

static void Check(bool ok, const char* message)
{
    if (!ok) {
        std::cerr << "VT check failed: " << message << '\n';
        std::exit(1);
    }
}

static const Run& At(const Frame& frame, int x, int y)
{
    for (const auto& run : *frame.lines.at(y)) {
        if (run.x == x) {
            return run;
        }
    }
    std::cerr << "Missing run at (" << x << ", " << y << ")\n";
    std::exit(1);
}

static void CheckPaste()
{
    VtSession session;
    std::string out;
    Check(!session.EncodePaste("x", out), "paste before Init");
    Check(session.Init() && session.SetReply(nullptr, [](void *, const char*, size_t) {
        Check(false, "paste must not write to the PTY");
    }), "paste init");
    Check(session.EncodePaste("中文🙂\t", out) && out == "中文🙂\t", "single-line UTF-8 paste");
    const std::string lines = "a\r\nb\rc\nd";
    Check(session.EncodePaste(lines, out) && out == "a\rb\rc\rd", "plain paste line endings");
    session.Feed("\x1b[?2004h", 8);
    Check(session.EncodePaste(lines, out) && out == "\x1b[200~a\nb\nc\nd\x1b[201~", "bracketed paste");
    Check(!session.EncodePaste("", out) && out.empty() && !session.EncodePaste(std::string("a\0b", 3), out) &&
          !session.EncodePaste("\x1b[201~", out) && !session.EncodePaste("\x7f", out) &&
          !session.EncodePaste("\xc2\x9b", out) && out.empty(), "reject empty paste and controls");
    session.Feed("\x1b[?2004l", 8);
    Check(session.EncodePaste("x\n", out) && out == "x\r", "disable bracketed paste");
}

static void CheckResize()
{
    VtSession session;
    Frame frame;
    Check(!session.Resize(12, 4, 8, 16), "resize before Init");
    Check(session.Init() && session.Resize(12, 4, 8, 16), "shrink grid");
    const std::string lines = "first\r\nsecond\r\nthird\r\nfourth\r\nfifth";
    session.Feed(lines.data(), lines.size());
    Check(session.Snapshot(frame) && frame.columns == 12 && frame.rows == 4, "small viewport");
    Check(At(frame, 0, 0).text.find("second") == 0 && frame.cursorX == 5 && frame.cursorY == 3,
          "small viewport scroll");
    Check(!session.Resize(0, 4, 8, 16) && !session.Resize(12, 0, 8, 16) &&
          !session.Resize(12, 4, 0, 16) && !session.Resize(12, 4, 8, 0), "reject empty dimensions");
    Check(session.Resize(12, 5, 8, 16) && session.Snapshot(frame), "restore scrollback");
    Check(frame.rows == 5 && At(frame, 0, 0).text.find("first") == 0 && frame.cursorY == 4,
          "history retained on growth");
    Check(session.Resize(100, 5, 10, 20), "widen grid");
    session.Feed("!", 1);
    Check(session.Snapshot(frame) && frame.columns == 100 && frame.rows == 5 &&
          At(frame, 0, 4).text.find("fifth!") == 0 && frame.cursorX == 6 && frame.cursorY == 4,
          "continue at retained cursor");
}

static void CheckScrollTo()
{
    VtSession session;
    Frame frame;
    double offset = 1;
    const auto scroll = [&](double top) { return session.ScrollTo(top, 48, offset); };
    Check(!scroll(1), "pixel scroll before Init");
    Check(session.Init() && session.Resize(80, 4, 8, 48), "pixel scroll grid");
    Check(!session.ScrollTo(1, 0, offset) && !scroll(std::numeric_limits<double>::infinity()), "invalid scroll");
    Check(scroll(12) && offset == 0 && session.Snapshot(frame, true) && frame.historyRows == 0 &&
          frame.topRow == 0 && frame.following, "no history to scroll");

    const std::string lines = "first\r\nsecond\r\nthird\r\nfourth\r\nfifth\r\nsixth";
    session.Feed(lines.data(), lines.size());
    const auto top = [&](size_t row, const char* text, bool extra = false) {
        return session.Snapshot(frame, extra) && frame.rows == 4 && frame.historyRows == 2 &&
            frame.topRow == row && At(frame, 0, 0).text.find(text) == 0;
    };
    Check(scroll(-12) && offset == 0 && top(0, "first") && !frame.following, "clamp at oldest row");
    Check(scroll(47.5) && offset == -47.5 && top(0, "first", true) &&
          At(frame, 0, frame.rows).text.find("fifth") == 0, "fractional first row with bottom fill");
    const Frame oldest = frame;
    Check(scroll(48) && offset == 0 && top(1, "second", true), "exact row boundary");
    Check(frame.rebuiltRows == 1 && frame.lines.front() == oldest.lines[1] &&
          At(frame, 0, 4).text == "sixth" && At(oldest, 0, 0).text == "first", "reuse overlapping history");
    Check(scroll(0) && top(0, "first", true) && frame.rebuiltRows == 1, "reverse scroll reuse");
    Check(scroll(48) && top(1, "second"), "drop overscan");
    Check(scroll(95.5) && offset == -47.5 && top(1, "second", true) && !frame.following &&
          At(frame, 0, 1).text.find("third") == 0 && At(frame, 0, frame.rows).text.find("sixth") == 0,
          "last fraction before live output includes final row");
    Check(top(1, "second") && !frame.following && frame.cursorY == -1 && frame.lines.size() == 4 &&
          At(frame, 0, 3).text == "fifth",
          "ordinary snapshot keeps viewport and excludes extra row");
    Check(scroll(96) && offset == 0 && top(2, "third") && frame.following, "follow at exact bottom");
    Check(scroll(10000) && offset == 0 && top(2, "third", true) && frame.following && frame.cursorY == 3,
          "clamp at live output without shifting");
    session.Feed("!", 1);
    Check(scroll(48) && top(1, "second", true) && At(frame, 0, 4).text == "sixth!",
          "concurrent output invalidates shifted rows");
}

static void CheckScrollback()
{
    VtSession session;
    Frame frame;
    bool following = false;
    Check(!session.Scroll(-1) && !session.Follow() && !session.IsFollowing(following), "scroll before Init");
    Check(session.Init() && session.Resize(80, 4, 8, 16), "scrollback grid");
    const auto feed = [&](const std::string& s) { session.Feed(s.data(), s.size()); };
    feed("first\r\nsecond\r\nthird\r\nfourth\r\nfifth\r\nsixth");
    Check(session.IsFollowing(following) && following && session.Snapshot(frame) && frame.following &&
          At(frame, 0, 0).text.find("third") == 0, "initial live viewport");
    Check(session.Scroll(-2) && session.IsFollowing(following) && !following &&
          session.Snapshot(frame) && !frame.following && At(frame, 0, 0).text.find("first") == 0,
          "scroll into history");
    Check(session.Scroll(1) && session.Snapshot(frame) && !frame.following &&
          At(frame, 0, 0).text.find("second") == 0, "scroll toward live output");
    Check(session.Scroll(1) && session.IsFollowing(following) && following, "scroll back to live output");
    Check(session.Scroll(-1), "resume reading history");

    std::string chunk;
    for (int i = 0; i < 256; ++i) chunk += "\r\nbulk";
    for (int i = 0; i < 4; ++i) {
        feed(chunk);
        Check(session.Snapshot(frame) && !frame.following && At(frame, 0, 0).text.find("second") == 0,
              "new output preserves the reading position across pages");
    }
    // Exceed the byte budget without assuming an exact number of rows per page.
    for (int i = 0; i < 128; ++i) feed(chunk);
    feed("\r\nlatest");
    Check(session.Snapshot(frame) && !frame.following && At(frame, 0, 0).text.find("bulk") == 0,
          "eviction keeps the viewport in retained history");
    Check(session.Scroll(-100000) && session.Snapshot(frame) && At(frame, 0, 0).text.find("bulk") == 0,
          "oldest page was evicted");
    Check(session.Follow() && session.IsFollowing(following) && following && session.Snapshot(frame) &&
          frame.following && At(frame, 0, 3).text.find("latest") == 0, "follow after eviction");
    feed("\r\nnext");
    Check(session.Snapshot(frame) && frame.following && At(frame, 0, 3).text.find("next") == 0,
          "keep following subsequent output");
}

static void CheckSelectionHistoryClone()
{
    VtSession live, clone;
    Frame frame;
    double offset;
    Check(live.Init() && live.Resize(12, 4, 8, 16), "clone grid");
    const std::string lines = "first\r\nsecond\r\nthird\r\nfourth\r\nfifth\r\nsixth\r\nseventh\r\neighth\xe4";
    live.Feed(lines.data(), lines.size());
    Check(live.Scroll(-1) && live.CloneForSelection(clone) && clone.Snapshot(frame) &&
          frame.columns == 12 && frame.rows == 4 && frame.historyRows == 4 && frame.topRow == 3 &&
          At(frame, 0, 0).text == "fourth", "clone scrolled viewport during split UTF-8");
    SelectionSpan span;
    Check(span.Word(frame, 1) && span.Text() == "fourth", "absolute word in history");
    span.Move(frame, false, 40);
    Check(clone.ScrollTo(0, 16, offset) && clone.Snapshot(frame) && At(frame, 0, 0).text == "first" &&
          live.Snapshot(frame) && frame.topRow == 3, "scroll cloned history independently");
    Check(clone.Snapshot(frame, true) && span.Text() == "fourth\nfifth\nsixth\nseven", "browse retains endpoints");
    span.Move(frame, true, 0);
    Check(span.Text() == "first\nsecond\nthird\nfourth\nfifth\nsixth\nseven", "extend above visible screen");
    const std::string tail = "\xb8\xad\r\nninth";
    live.Feed(tail.data(), tail.size());
    Check(live.Follow() && live.Snapshot(frame) && frame.historyRows == 5 &&
          At(frame, 6, 2).text == u8"中" && At(frame, 0, 3).text == "ninth", "live UTF-8 continues after clone");
    Check(clone.Follow() && clone.Snapshot(frame) && frame.following && frame.historyRows == 4 &&
          At(frame, 0, 0).text == "fifth" && frame.lines[3]->size() == 1 && At(frame, 0, 3).text == "eighth",
          "clone follows its own frozen history");
    span.Move(frame, false, 41);
    Check(span.Text() == "first\nsecond\nthird\nfourth\nfifth\nsixth\nseventh\neighth", "extend below visible screen");
    span.Move(frame, true, 14);
    Check(span.Text() == "xth\nseventh\neighth", "shrink across screens");
}

static void CheckGraphemes()
{
    VtSession session;
    Frame frame;
    Check(session.Init() && session.Resize(12, 4, 8, 16), "grapheme viewport");
    const auto feed = [&](const std::string& s) { session.Feed(s.data(), s.size()); };
    feed("abe");
    feed(u8"\u0301👩\u200d");
    feed(u8"💻XY");
    Check(session.Snapshot(frame) && frame.lines[0]->size() == 4 && frame.cursorX == 7, "cluster layout");
    Check(At(frame, 0, 0).text == "ab" && At(frame, 0, 0).columns == 2 &&
          At(frame, 5, 0).text == "XY" && At(frame, 5, 0).columns == 2, "merge contiguous ASCII only");
    Check(At(frame, 2, 0).text == u8"e\u0301" && At(frame, 2, 0).columns == 1, "combining mark");
    Check(At(frame, 3, 0).text == u8"👩\u200d💻" && At(frame, 3, 0).columns == 2, "ZWJ emoji");

    feed(u8"\x1b[12G中!");
    Check(session.Snapshot(frame) && frame.lines[0]->size() + frame.lines[1]->size() == 6 && At(frame, 0, 1).text == u8"中" &&
          At(frame, 0, 1).columns == 2 && At(frame, 2, 1).text == "!", "skip wrap and wide spacers");
    Selection selection;
    Check(selection.Word(frame, 13), "select wide tail after wrap");
    selection.Move(frame, true, 6);
    Check(selection.Text(frame) == u8"Y    中!", "omit wide spacer but keep internal gaps");
}

static void CheckSelection()
{
    VtSession session;
    Frame frame;
    Check(session.Init() && session.Resize(12, 4, 8, 16), "selection viewport");
    const std::string url = "https://a/b?x=1&y=2";
    const std::string glyphs = u8"中e\u0301👩\u200d💻";
    const std::string input = "> " + url + "  \r\n" + glyphs + "\x1b[8mX\x1b[0m\x1b[9G!";
    session.Feed(input.data(), input.size());
    Check(session.Snapshot(frame), "selection snapshot");
    Selection s;
    Check(s.Word(frame, 14) && s.start == 2 && s.end == 20 && s.Text(frame) == url, "wrapped URL");
    s.Move(frame, false, 27);
    Check(s.end == 28 && s.Text(frame) == url + "\n" + glyphs, "hard break and whole emoji");
    s.Move(frame, true, 25);
    s.Move(frame, false, 35);
    Check(s.start == 24 && s.Text(frame) == glyphs + "   !", "wide start, concealment and trimming");
    s.Move(frame, false, 0);
    s.Move(frame, true, 35);
    Check(s.start == 24 && s.end == 25 && s.Text(frame) == u8"中", "handles cannot cross");
    Check(s.Word(frame, 30) && s.start == 30 && s.end == 30 && s.Text(frame).empty(), "blank cell");
}

static void CheckDirtyRows()
{
    VtSession session;
    Frame first, next;
    Check(session.Init() && session.Resize(48, 25, 24, 48), "dirty viewport");
    const auto feed = [&](const std::string& s) { session.Feed(s.data(), s.size()); };
    feed("keep\r\nabc");
    Check(session.Snapshot(first, true) && first.rebuiltRows == 25, "initial full snapshot");
    feed("d");
    Check(session.Snapshot(next, true) && next.rebuiltRows == 1 && next.lines[0] == first.lines[0] &&
          At(next, 0, 1).text == "abcd" && At(first, 0, 1).text == "abc", "single dirty row");
    Check(session.Snapshot(first, true) && first.rebuiltRows == 0 && At(first, 0, 1).text == "abcd", "reuse latest rows");
    feed("\r\x1b[2K");
    Check(session.Snapshot(next, true) && next.lines[1]->empty() && At(next, 0, 0).text == "keep", "erase dirty row");
    feed("\x1b[1;1H\x1b[31mkeep\x1b[0m");
    Check(session.Snapshot(next, true) && At(next, 0, 0).color != At(first, 0, 0).color, "style-only update");
}

static void CheckCursorRows()
{
    VtSession session;
    Frame first, next;
    Check(session.Init() && session.Resize(12, 4, 8, 16), "cursor viewport");
    const auto snapshot = [&](const std::string& s, Frame& frame) {
        session.Feed(s.data(), s.size());
        return session.Snapshot(frame, true);
    };
    Check(snapshot("A\r\nabc", first) && first.cursorX == 3 && first.cursorY == 1, "initial cursor");
    Check(snapshot("\x1b[3D", next) && next.lines == first.lines && next.cursorX == 0 && next.cursorY == 1,
          "horizontal cursor move reuses rows");
    Check(snapshot("\x1b[A", first) && first.lines == next.lines && first.cursorX == 0 && first.cursorY == 0,
          "vertical cursor move reuses rows");
    Check(snapshot("\x1b[?25l", next) && next.lines == first.lines && next.cursorX == -1 && next.cursorY == -1,
          "hide cursor reuses rows");
    Check(snapshot("\x1b[?25h", first) && first.lines == next.lines && first.cursorX == 0 && first.cursorY == 0,
          "show cursor reuses rows");
    Check(snapshot("B\r", next) && next.lines[0] != first.lines[0] && At(next, 0, 0).text == "B",
          "text change at stationary cursor");
    Check(snapshot("\x1b[31mB\r", first) && first.lines[0] != next.lines[0] && At(first, 0, 0).text == "B" &&
          At(first, 0, 0).color != At(next, 0, 0).color, "style change at stationary cursor");
}

static void CheckStyles()
{
    VtSession session;
    Frame frame;
    Check(session.Init() && session.Resize(12, 4, 8, 16), "style viewport");
    const auto feed = [&](const std::string& s) { session.Feed(s.data(), s.size()); };
    feed("N\x1b[1;3;4;9;53mAB\x1b[0mC\x1b[38;2;200;100;60;48;2;20;40;80mD\x1b[7mE\x1b[27;2mF");
    feed("\x1b[0m\r\n\x1b[48;2;20;40;80m\x1b[3X\x1b[5G\x1b[4;8mhide\x1b[0m!");
    Check(session.Snapshot(frame), "style snapshot");
    const auto& styled = At(frame, 1, 0);
    const auto& reset = At(frame, 3, 0);
    Check(styled.text == "AB" && styled.columns == 2 && styled.bold && styled.italic && styled.underline &&
          styled.strike && styled.overline, "merge matching decorations");
    Check(reset.text == "C" && !reset.bold && !reset.italic && !reset.underline && !reset.strike && !reset.overline &&
          reset.color == 0xffc6d4e4 && reset.background == 0xff101924, "reset decorations and colors");
    Check(At(frame, 4, 0).color == 0xffc8643c && At(frame, 4, 0).background == 0xff142850, "RGB colors");
    Check(At(frame, 5, 0).color == 0xff142850 && At(frame, 5, 0).background == 0xffc8643c, "inverse colors");
    Check(At(frame, 6, 0).color == 0xff6e4646 && At(frame, 6, 0).background == 0xff142850, "faint foreground");
    const auto& erased = At(frame, 0, 1);
    const auto& hidden = At(frame, 4, 1);
    Check(erased.text == "   " && erased.columns == 3 && erased.background == 0xff142850, "erased background");
    Check(hidden.text == "    " && hidden.columns == 4 && !hidden.underline && hidden.background == 0xff142850 &&
          At(frame, 8, 1).text == "!", "conceal glyphs and decorations but retain background");
}

static void CheckAlternateScreen()
{
    VtSession session;
    Frame frame;
    Check(session.Init() && session.Resize(24, 4, 8, 16), "alternate grid");
    static std::string reply;
    Check(session.SetReply(nullptr, [](void *, const char *bytes, size_t size) { reply.append(bytes, size); }), "PTY reply hook");
    session.Feed("\x1b[6", 3);
    Check(reply.empty(), "incomplete cursor query");
    session.Feed("n", 1);
    Check(reply == "\x1b[1;1R", "cursor reply to PTY");
    const auto feed = [&](const std::string& s) { session.Feed(s.data(), s.size()); };
    feed("history\r\nmain\r\nsecond\r\nthird\r\n$ ");
    Check(session.Snapshot(frame, true) && frame.historyRows == 1 && frame.cursorX == 2 && frame.cursorY == 3,
          "primary prompt");
    feed("\x1b[?104");
    feed("9h\x1b[2J\x1b[H\x1b[1mvi\x1b[0m\x1b[2;1Hlong line\x1b[2;1Hedit\x1b[K");
    Check(session.Snapshot(frame, true) && frame.historyRows == 0 && frame.following && At(frame, 0, 0).bold &&
          At(frame, 0, 1).text == "edit" && frame.cursorX == 4 && frame.cursorY == 1, "vi edit and erase");
    Check(session.Resize(24, 3, 8, 16) && session.Snapshot(frame) && frame.rows == 3 && frame.historyRows == 0,
          "alternate keyboard resize");
    Check(session.Resize(24, 4, 8, 16), "alternate restore size");
    feed("\x1b[?25l\x1b[2J\x1b[Htop");
    for (int i = 0; i < 100; ++i) {
        feed("\x1b[2;1H\x1b[2K\x1b[38;2;10;20;30mCPU " + std::to_string(i) + "\x1b[0m");
    }
    Check(session.Snapshot(frame, true) && frame.historyRows == 0 && frame.cursorY == -1 &&
          At(frame, 0, 0).text == "top" && At(frame, 0, 1).text == "CPU 99" &&
          At(frame, 0, 1).color == 0xff0a141e, "top redraw without scrollback");
    feed("\x1b[?25h\x1b[?1049l");
    Check(session.Snapshot(frame, true) && frame.historyRows == 1 && frame.following &&
          At(frame, 0, 0).text == "main" && frame.cursorX == 2 && frame.cursorY == 3, "restore primary prompt");
    Check(session.Scroll(-1) && session.Snapshot(frame) && At(frame, 0, 0).text == "history",
          "restore primary history");
}

struct ProbeSource {
    TerminalSink sink{};
    int starts = 0, stops = 0, sizes = 0, draws = 0;
    std::string replies;

    TerminalSource Source()
    {
        return {this, [](void *p, TerminalSink sink) {
            auto &self = *static_cast<ProbeSource *>(p);
            Check(self.sizes == 1, "PTY size before first byte");
            ++self.starts;
            self.sink = sink;
        }, [](void *p) { ++static_cast<ProbeSource *>(p)->stops; },
        [](void *p, uint16_t, uint16_t) { ++static_cast<ProbeSource *>(p)->sizes; },
        [](void *p, const char *bytes, size_t n) { static_cast<ProbeSource *>(p)->replies.append(bytes, n); }};
    }
    void Feed(const std::string &data) { sink.write(sink.context, data.data(), data.size()); }
    static void Dirty(void *p, size_t, long long) { ++static_cast<ProbeSource *>(p)->draws; }
};

static void CheckSessionLifetime()
{
    ProbeSource a, b, pending;
    {
        TerminalCore first, second, unopened;
        Check(first.vt.Init() && second.vt.Init() && unopened.vt.Init(), "independent VTs");
        Check(unopened.Attach(pending.Source()) && !pending.starts, "wait for valid layout");
        Check(first.Attach(a.Source()) && !first.Attach(b.Source()) && first.Resize(24, 4, 8), "source first");
        Check(second.Resize(24, 4, 8) && second.Attach(b.Source()), "layout first");
        first.SetView(&a, ProbeSource::Dirty);
        a.Feed("history\r\nmain\r\n2\r\n3\r\n4");
        Frame frame;
        Check(first.vt.Scroll(-1) && first.vt.Snapshot(frame) && !frame.following, "reading before detach");
        first.SetView(nullptr, nullptr);
        a.Feed("\r\n5\x1b[6n");
        b.Feed("\x1b[?1049hother\x1b[6n");
        Check(a.draws == 1 && !b.draws && a.replies == "\x1b[4;2R" && b.replies == "\x1b[1;6R",
              "hidden sessions answer own PTY without scheduling frames");
        first.SetView(&a, ProbeSource::Dirty);
        Check(first.Resize(24, 4, 8) && a.sizes == 1 && a.starts == 1 && !a.stops, "reattach without replay");
        Check(first.vt.Snapshot(frame) && !frame.following && At(frame, 0, 0).text == "history", "reading row survives");
        Check(first.vt.Follow() && first.vt.Snapshot(frame) && At(frame, 0, 3).text == "5", "latest hidden output");
        Check(second.vt.Snapshot(frame) && At(frame, 0, 0).text == "other", "independent alternate screen");
        Check(first.Resize(24, 6, 8) && a.sizes == 2 && b.sizes == 1, "resize only bound PTY");
        first.SetView(nullptr, nullptr);
    }
    Check(a.stops == 1 && b.stops == 1 && pending.stops == 1, "stop once even before layout");
}

int main()
{
    CheckSessionLifetime();
    CheckPaste();
    CheckAlternateScreen();
    CheckResize();
    CheckScrollback();
    CheckScrollTo();
    CheckSelectionHistoryClone();
    CheckGraphemes();
    CheckSelection();
    CheckDirtyRows();
    CheckCursorRows();
    CheckStyles();
    VtSession session;
    Check(session.Init(), "Init");
    const auto feed = [&](const std::string& s) { session.Feed(s.data(), s.size()); };
    feed("A\x1b[31mR\x1b[32mG\x1b[0mZ\r\n\xe4");
    feed("\xb8\xad\xe6\x96");
    feed("\x87!");

    Frame frame;
    Check(session.Snapshot(frame), "Snapshot");
    const auto& normal = At(frame, 0, 0);
    const auto& red = At(frame, 1, 0);
    const auto& green = At(frame, 2, 0);
    const auto& reset = At(frame, 3, 0);
    Check(normal.text == "A" && red.text == "R" && green.text == "G" &&
          reset.text.find('Z') == 0, "ANSI text boundaries");
    Check(red.color != green.color && red.color != normal.color &&
          green.color != normal.color && reset.color == normal.color, "ANSI foreground/reset");
    Check(At(frame, 0, 1).text == u8"中" && At(frame, 0, 1).columns == 2 &&
          At(frame, 2, 1).text == u8"文" && At(frame, 2, 1).columns == 2 &&
          At(frame, 4, 1).text == "!" && At(frame, 4, 1).columns == 1, "CRLF and fragmented UTF-8");
    Check(frame.cursorX == 5 && frame.cursorY == 1, "wide character cursor");

    feed("\r\n");
    const std::string line(62, 'x');
    std::string chunk;
    for (int i = 0; i < 64; ++i) {
        chunk += line + "\r\n";
    }
    constexpr size_t bytes = 10 * 1024 * 1024;
    const auto start = std::chrono::steady_clock::now();
    for (size_t sent = 0; sent < bytes; sent += chunk.size()) {
        feed(chunk);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    Frame scrolled;
    Check(session.Snapshot(scrolled), "Snapshot after scrolling");
    Check(scrolled.cursorX == 0 && scrolled.cursorY == scrolled.rows - 1, "scroll cursor");
    Check(At(scrolled, 0, scrolled.rows - 2).text.find(line) == 0, "last output line");
    std::cout << "VT checks passed; 10 MiB Feed: "
              << std::chrono::duration<double, std::milli>(elapsed).count() << " ms\n";
}
