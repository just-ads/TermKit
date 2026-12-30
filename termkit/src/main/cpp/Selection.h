#pragma once
#include "VtSession.h"

#include <algorithm>
#include <climits>
#include <string_view>

class Selection {
    struct Glyph {
        int first, last;
        std::string_view text;

        bool IsWord() const
        {
            // Keep path separators, URL schemes, query strings and fragments together.
            constexpr std::string_view delimiters = " \t\r\n\"'`<>[](){}|;,";
            return !text.empty() && delimiters.find(text.front()) == std::string_view::npos;
        }
    };

    static Glyph At(const Frame &frame, int index)
    {
        const int x = index % frame.columns;
        const auto &line = *frame.lines[index / frame.columns];
        auto run = std::lower_bound(line.begin(), line.end(), x,
            [](const Run &r, int col) { return r.x + r.columns <= col; });
        if (run == line.end() || x < run->x) return {index, index, {}};
        std::string_view text = run->text;
        if (text.size() == size_t(run->columns) && static_cast<unsigned char>(text.front()) < 128)
            return {index, index, text.substr(x - run->x, 1)};
        const int first = index - x + run->x;
        return {first, first + run->columns - 1, text};
    }

    static bool Wrapped(const Frame &frame, int y)
    {
        return size_t(y) < frame.wrapped.size() && frame.wrapped[y];
    }

    // A wide glyph that didn't fit leaves a spacer at the previous row's right edge.
    static bool Spacer(const Frame &frame, const Glyph &glyph)
    {
        const int next = glyph.last + 1;
        return glyph.text.empty() && next % frame.columns == 0 && size_t(next / frame.columns) < frame.lines.size() &&
            Wrapped(frame, glyph.last / frame.columns) && At(frame, next).last > next;
    }

public:
    int start = 0, end = 0;

    bool Word(const Frame &frame, int index)
    {
        const int count = static_cast<int>(frame.lines.size() * frame.columns);
        if (index < 0 || index >= count) return false;
        const auto hit = At(frame, index);
        start = hit.first;
        end = hit.last;
        if (!hit.IsWord()) return true;
        while (start > 0 && (start % frame.columns || Wrapped(frame, start / frame.columns - 1))) {
            auto prev = At(frame, start - 1);
            if (Spacer(frame, prev) && prev.first > 0) prev = At(frame, prev.first - 1);
            if (!prev.IsWord()) break;
            start = prev.first;
        }
        while (end + 1 < count && ((end + 1) % frame.columns || Wrapped(frame, end / frame.columns))) {
            auto next = At(frame, end + 1);
            if (Spacer(frame, next)) next = At(frame, next.last + 1);
            if (!next.IsWord()) break;
            end = next.last;
        }
        return true;
    }

    void Move(const Frame &frame, bool first, int index)
    {
        if (first) start = At(frame, std::min(index, end)).first;
        else end = At(frame, std::max(index, start)).last;
    }

    std::string Text(const Frame &frame) const
    {
        std::string result;
        int spaces = 0;
        for (int i = start; i <= end;) {
            const auto glyph = At(frame, i);
            if (glyph.text.empty() || glyph.text == " ") {
                if (!Spacer(frame, glyph)) ++spaces;
            } else {
                result.append(spaces, ' ');
                spaces = 0;
                result.append(glyph.text);
            }
            i = glyph.last + 1;
            if (i <= end && i % frame.columns == 0 && !Wrapped(frame, i / frame.columns - 1)) {
                result += '\n';
                spaces = 0;
            }
        }
        return result;
    }
};

class SelectionSpan : private Selection {
    Frame saved;

    static bool Valid(const Frame &view, int index)
    {
        if (!view.columns || index < 0 || size_t(index / view.columns) >= view.lines.size()) return false;
        const size_t limit = INT_MAX / view.columns;
        return view.topRow <= limit && view.lines.size() <= limit - view.topRow;
    }

    // Absolute row slots before the selection stay empty. Only retain [begin, finish).
    void Capture(const Frame &view, size_t begin, size_t finish)
    {
        if (saved.lines.size() < finish) {
            saved.lines.resize(finish);
            saved.wrapped.resize(finish);
        }
        for (size_t row = begin; row < finish; ++row) {
            const size_t y = row - view.topRow;
            saved.lines[row] = view.lines[y];
            saved.wrapped[row] = y < view.wrapped.size() && view.wrapped[y];
        }
    }

public:
    using Selection::start;
    using Selection::end;

    bool Word(const Frame &view, int localIndex)
    {
        if (!Valid(view, localIndex) || !Selection::Word(view, localIndex)) return false;
        saved = Frame{};
        saved.columns = view.columns;
        const int offset = static_cast<int>(view.topRow * view.columns);
        start += offset;
        end += offset;
        Capture(view, start / view.columns, end / view.columns + 1);
        return true;
    }

    void Move(const Frame &view, bool first, int localIndex)
    {
        if (saved.lines.empty() || view.columns != saved.columns || !Valid(view, localIndex)) return;
        const size_t begin = start / view.columns, finish = saved.lines.size();
        const size_t row = view.topRow + localIndex / view.columns;
        // An extension must supply every intervening row, even after a scroll jump.
        if (first && row < begin) {
            if (view.topRow + view.lines.size() < begin) return;
            Capture(view, row, begin);
        } else if (!first && row >= finish) {
            if (view.topRow > finish) return;
            Capture(view, finish, row + 1);
        }
        Selection::Move(saved, first, int(view.topRow * view.columns) + localIndex);
        for (size_t y = begin; y < size_t(start / view.columns); ++y) {
            saved.lines[y].reset();
            saved.wrapped[y] = false;
        }
        saved.lines.resize(end / view.columns + 1);
        saved.wrapped.resize(saved.lines.size());
    }

    std::string Text() const
    {
        return saved.lines.empty() ? std::string{} : Selection::Text(saved);
    }
};
