#pragma once
#include <stddef.h>
#include <stdint.h>

// Borrowed until stop returns. Writes synchronously consume the entire span.
struct TerminalSink {
    void *context;
    void (*write)(void *context, const char *data, size_t size);
};

// One source per surface. start/stop run on the renderer. stop must join writers.
struct TerminalSource {
    void (*start)(struct TerminalSink sink);
    void (*stop)(void);
    void (*frameBegin)(void);
    void (*frameEnd)(void);
    // Render thread, after start and on grid changes. Queue PTY updates without blocking.
    void (*resize)(uint16_t columns, uint16_t rows);
    void (*reply)(const char *data, size_t size);
};

struct TerminalPort {
    uint32_t version;
    void (*attach)(struct TerminalSource source);
};
