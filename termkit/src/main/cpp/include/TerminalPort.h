#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Borrowed until stop returns. Writes synchronously consume the entire span.
struct TerminalSink {
    void *context;
    void (*write)(void *context, const char *data, size_t size);
};

// One source per session. resize may precede start. Keep both nonblocking.
// stop runs once on session disposal, even if no grid was available for start.
// It must drain all writers before releasing context. reply runs inside write.
struct TerminalSource {
    void *context;
    void (*start)(void *context, struct TerminalSink sink);
    void (*stop)(void *context);
    void (*resize)(void *context, uint16_t columns, uint16_t rows);
    void (*reply)(void *context, const char *data, size_t size);
};

// Borrowed during onReady only. Successful attach transfers the source to the session.
struct TerminalPort {
    uint32_t version;
    bool (*attach)(struct TerminalPort *self, struct TerminalSource source);
};
