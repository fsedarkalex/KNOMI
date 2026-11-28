#ifndef CAMSTREAM_H
#define CAMSTREAM_H

#include <Arduino.h>

// Dedicated MJPEG stream server port (separate from the async web UI server)
#define CAMSTREAM_PORT 8080
// Maximum number of simultaneous stream clients on CAMSTREAM_PORT
#define CAMSTREAM_MAX_CLIENTS 4

// A JPEG frame shared between all consumers. Obtain with camstream_acquire_*,
// hand back with camstream_release once the data has been sent.
typedef struct {
    uint8_t *buf;
    size_t len;
    uint32_t seq;
    uint32_t timestamp_ms;
} camstream_frame_t;

// Starts the capture task and the stream server. Call once, after WiFi is set up.
void camstream_begin(void);

// Serialize camera (re-)initialization against the capture task.
void camstream_camera_lock(void);
void camstream_camera_unlock(void);

// Returns a frame that is at most max_age_ms old, waiting up to timeout_ms for the
// capture task to produce one. Returns NULL on timeout. Never returns a frame older
// than max_age_ms, so snapshots are always fresh.
const camstream_frame_t *camstream_acquire_fresh(uint32_t max_age_ms, uint32_t timeout_ms);
void camstream_release(const camstream_frame_t *frame);

#endif
