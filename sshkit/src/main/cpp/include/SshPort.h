#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One borrowed sink per connection. unbind waits for in-flight output; call it
// outside output, before destroying context. write is safe from inside output.
struct SshPort {
    void (*bind)(void *context, void (*output)(void *, const uint8_t *, size_t));
    void (*resize)(uint16_t columns, uint16_t rows);
    void (*unbind)();
    bool (*write)(const char *data, size_t size);
};
