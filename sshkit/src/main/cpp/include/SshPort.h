#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// v3: retain, then claim one connection attempt exclusively. Only a successful
// claimant may resize, bind once and write. On success unbind even if bind never
// ran, then release. A retired port cannot claim again. On failure just release.
// unbind waits for in-flight output; call it outside output, before destroying
// the sink context. write is safe from inside output.
struct SshPort {
    uint32_t version;
    void (*retain)(const struct SshPort *self);
    void (*release)(const struct SshPort *self);
    bool (*claim)(const struct SshPort *self);
    void (*bind)(const struct SshPort *self, void *context, void (*output)(void *, const uint8_t *, size_t));
    void (*resize)(const struct SshPort *self, uint16_t columns, uint16_t rows);
    void (*unbind)(const struct SshPort *self);
    bool (*write)(const struct SshPort *self, const char *data, size_t size);
};
