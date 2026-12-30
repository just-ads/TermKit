#pragma once

#include "VtSession.h"
#include <native_drawing/drawing_font.h>
#include <native_drawing/drawing_font_collection.h>
#include <native_drawing/drawing_text_blob.h>
#include <native_drawing/drawing_text_typography.h>
#include <cmath>
#include <list>
#include <map>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>

// One instance per render thread. Paint borrowed results before the next lookup.
class RunCache {
    template<class T, auto Destroy>
    class Lru {
        // The current text layer can outlive an entry's LRU residency.
        using Handle = std::shared_ptr<T>;
        using Key = std::tuple<float, uint32_t, bool, bool, std::string_view>;
        struct Entry {
            std::string text;
            Handle value;
            Key key;
        };
        std::list<Entry> entries;
        std::map<Key, typename std::list<Entry>::iterator> index;

    public:
        template<class Build>
        Handle Get(const Run &run, float unit, uint32_t color, Build build)
        {
            if (run.text.empty() || !std::isfinite(unit) || unit <= 0) return nullptr;
            if (run.text.size() > 256) return Handle(build(), Destroy);
            Key key{unit, color, run.bold, run.italic, run.text};
            auto hit = index.find(key);
            if (hit != index.end()) {
                entries.splice(entries.begin(), entries, hit->second);
                return entries.front().value;
            }
            Handle value(build(), Destroy);
            if (!value) return nullptr;
            entries.push_front({run.text, std::move(value), key});
            // Only list-owned text may back an indexed view; splice keeps it stable.
            auto &entry = entries.front();
            std::get<4>(entry.key) = entry.text;
            index.emplace(entry.key, entries.begin());
            if (entries.size() > 256) {
                index.erase(entries.back().key);
                entries.pop_back();
            }
            return entry.value;
        }
    };

    std::unique_ptr<OH_Drawing_FontCollection, decltype(&OH_Drawing_DestroyFontCollection)> fonts{
        nullptr, OH_Drawing_DestroyFontCollection};
    Lru<OH_Drawing_Typography, OH_Drawing_DestroyTypography> lines;
    Lru<OH_Drawing_TextBlob, OH_Drawing_TextBlobDestroy> blobs;

public:
    std::shared_ptr<OH_Drawing_Typography> Grapheme(const Run &run, float unit)
    {
        // Grid span and centering are applied at paint time, not during layout.
        return lines.Get(run, unit, run.color, [&]() -> OH_Drawing_Typography * {
            if (!fonts) fonts.reset(OH_Drawing_CreateSharedFontCollection());
            std::unique_ptr<OH_Drawing_TypographyStyle, decltype(&OH_Drawing_DestroyTypographyStyle)> paragraph(
                OH_Drawing_CreateTypographyStyle(), OH_Drawing_DestroyTypographyStyle);
            std::unique_ptr<OH_Drawing_TextStyle, decltype(&OH_Drawing_DestroyTextStyle)> style(
                OH_Drawing_CreateTextStyle(), OH_Drawing_DestroyTextStyle);
            if (!fonts || !paragraph || !style) return nullptr;
            OH_Drawing_SetTextStyleFontSize(style.get(), unit * 1.6f);
            OH_Drawing_SetTextStyleColor(style.get(), run.color);
            if (run.bold) OH_Drawing_SetTextStyleFontWeight(style.get(), FONT_WEIGHT_700);
            if (run.italic) OH_Drawing_SetTextStyleFontStyle(style.get(), FONT_STYLE_ITALIC);
            std::unique_ptr<OH_Drawing_TypographyCreate, decltype(&OH_Drawing_DestroyTypographyHandler)> builder(
                OH_Drawing_CreateTypographyHandler(paragraph.get(), fonts.get()), OH_Drawing_DestroyTypographyHandler);
            if (!builder) return nullptr;
            OH_Drawing_TypographyHandlerPushTextStyle(builder.get(), style.get());
            OH_Drawing_TypographyHandlerAddText(builder.get(), run.text.c_str());
            OH_Drawing_TypographyHandlerPopTextStyle(builder.get());
            auto line = OH_Drawing_CreateTypography(builder.get());
            if (line) OH_Drawing_TypographyLayout(line, 65536);
            return line;
        });
    }

    std::shared_ptr<OH_Drawing_TextBlob> Ascii(const Run &run, OH_Drawing_Font *font, float unit)
    {
        if (!font || run.columns <= 0 || run.text.size() != static_cast<std::size_t>(run.columns)) return nullptr;
        // Fixed monospace face: unit determines size and scale. Brush supplies color.
        return blobs.Get(run, unit, 0, [&]() -> OH_Drawing_TextBlob * {
            std::unique_ptr<OH_Drawing_TextBlobBuilder, decltype(&OH_Drawing_TextBlobBuilderDestroy)> builder(
                OH_Drawing_TextBlobBuilderCreate(), OH_Drawing_TextBlobBuilderDestroy);
            if (!builder) return nullptr;
            const auto buffer = OH_Drawing_TextBlobBuilderAllocRunPos(builder.get(), font, run.columns, nullptr);
            if (!buffer || !buffer->glyphs || !buffer->pos || OH_Drawing_FontTextToGlyphs(font, run.text.data(),
                run.text.size(), TEXT_ENCODING_UTF8, buffer->glyphs, run.columns) != run.columns) return nullptr;
            for (std::size_t i = 0; i < run.text.size(); ++i) {
                buffer->pos[2 * i] = unit * i;
                buffer->pos[2 * i + 1] = 0;
            }
            return OH_Drawing_TextBlobBuilderMake(builder.get());
        });
    }
};
