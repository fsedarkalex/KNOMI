// Camera streaming for multiple simultaneous clients.
//
// A capture task pulls frames from the camera as fast as the sensor delivers them and
// copies the newest JPEG into a small pool of shared, reference-counted buffers. The
// camera frame buffer is handed back immediately, so the sensor never stalls because
// a slow client still holds a frame.
//
// Stream clients are served by a plain socket server on CAMSTREAM_PORT with one task
// per client. Each client always sends the newest available frame and blocks only
// itself on its own TCP flow control - a slow consumer (e.g. a transcoder) can no
// longer throttle other viewers, unlike the shared async_tcp task of the web UI server.

#include "camstream.h"
#include "camstate.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define PART_BOUNDARY "123456789000000000000987654321"

// Pool size: every client may hold one frame while sending, plus the newest frame
// and one slot for the capture task to write into.
#define FRAME_SLOTS (CAMSTREAM_MAX_CLIENTS + 2)
// Keep capturing this long after the last snapshot request
#define CAPTURE_LINGER_MS 3000
// Close a stream if no new frame arrives for this long (camera failure)
#define STREAM_NO_FRAME_TIMEOUT_MS 10000

typedef struct {
    camstream_frame_t frame; // must stay the first member, see slot_of()
    size_t cap;
    int refs;
} frame_slot_t;

static frame_slot_t s_slots[FRAME_SLOTS];
static int s_latest = -1;
static uint32_t s_seq = 0;

static SemaphoreHandle_t s_lock = NULL;      // protects slots, waiters and client count
static SemaphoreHandle_t s_cam_lock = NULL;  // serializes camera access vs. re-init
static TaskHandle_t s_capture_task = NULL;
static TaskHandle_t s_waiters[CAMSTREAM_MAX_CLIENTS];
static int s_clients = 0;
static volatile uint32_t s_last_demand_ms = 0;
static bool s_started = false;

static void ensure_init(void) {
    if (s_lock == NULL) s_lock = xSemaphoreCreateMutex();
    if (s_cam_lock == NULL) s_cam_lock = xSemaphoreCreateMutex();
}

void camstream_camera_lock(void) {
    ensure_init();
    xSemaphoreTake(s_cam_lock, portMAX_DELAY);
}

void camstream_camera_unlock(void) {
    xSemaphoreGive(s_cam_lock);
}

static uint8_t *alloc_frame_buf(size_t size) {
    uint8_t *buf = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) buf = (uint8_t *)malloc(size);
    return buf;
}

static frame_slot_t *slot_of(const camstream_frame_t *frame) {
    return (frame_slot_t *)frame;
}

static void wake_capture_task(void) {
    s_last_demand_ms = millis();
    if (s_capture_task) xTaskNotifyGive(s_capture_task);
}

// Copies a JPEG into a free slot and publishes it as the newest frame.
static void publish_frame(const uint8_t *data, size_t len) {
    int idx = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < FRAME_SLOTS; i++) {
        if (i != s_latest && s_slots[i].refs == 0) {
            idx = i;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    if (idx < 0) return; // all slots busy, drop this frame

    // The chosen slot is neither the newest frame nor referenced, so readers cannot
    // acquire it until it is published below - safe to fill without the lock.
    frame_slot_t *slot = &s_slots[idx];
    if (slot->cap < len) {
        size_t cap = len + 8192; // headroom so slightly larger frames don't realloc
        uint8_t *buf = alloc_frame_buf(cap);
        if (buf == NULL) {
            log_e("camstream: out of memory for %u byte frame", len);
            return;
        }
        free(slot->frame.buf);
        slot->frame.buf = buf;
        slot->cap = cap;
    }
    memcpy(slot->frame.buf, data, len);
    slot->frame.len = len;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    slot->frame.seq = ++s_seq;
    slot->frame.timestamp_ms = millis();
    s_latest = idx;
    // Notify under the lock: a client unregisters (under the lock) before its task
    // is deleted, so every handle seen here is still valid.
    for (int i = 0; i < CAMSTREAM_MAX_CLIENTS; i++) {
        if (s_waiters[i]) xTaskNotifyGive(s_waiters[i]);
    }
    xSemaphoreGive(s_lock);
}

static void capture_task(void *parameter) {
    for (;;) {
        bool demand = s_clients > 0 || (millis() - s_last_demand_ms) < CAPTURE_LINGER_MS;
        if (!demand || cam_error != ESP_OK) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }

        camstream_camera_lock();
        camera_fb_t *fb = (cam_error == ESP_OK) ? esp_camera_fb_get() : NULL;
        if (fb) {
            if (fb->format == PIXFORMAT_JPEG && fb->len > 0) {
                publish_frame(fb->buf, fb->len);
            }
            esp_camera_fb_return(fb);
        }
        camstream_camera_unlock();

        if (fb == NULL) vTaskDelay(pdMS_TO_TICKS(20));
    }
}

// Returns the newest frame if it differs from last_seq, else NULL.
static const camstream_frame_t *acquire_newer(uint32_t last_seq) {
    const camstream_frame_t *frame = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_latest >= 0 && s_slots[s_latest].frame.seq != last_seq) {
        s_slots[s_latest].refs++;
        frame = &s_slots[s_latest].frame;
    }
    xSemaphoreGive(s_lock);
    return frame;
}

const camstream_frame_t *camstream_acquire_fresh(uint32_t max_age_ms, uint32_t timeout_ms) {
    if (!s_started) return NULL;
    uint32_t start = millis();
    for (;;) {
        wake_capture_task();
        const camstream_frame_t *frame = NULL;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_latest >= 0 && (millis() - s_slots[s_latest].frame.timestamp_ms) <= max_age_ms) {
            s_slots[s_latest].refs++;
            frame = &s_slots[s_latest].frame;
        }
        xSemaphoreGive(s_lock);
        if (frame) return frame;
        if (millis() - start >= timeout_ms) return NULL;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void camstream_release(const camstream_frame_t *frame) {
    if (frame == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    slot_of(frame)->refs--;
    xSemaphoreGive(s_lock);
}

// ---------------------------------------------------------------------------
// Socket stream server
// ---------------------------------------------------------------------------

static bool send_all(int sock, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0) {
        int r = send(sock, p, len, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += r;
        len -= r;
    }
    return true;
}

static bool send_str(int sock, const char *s) {
    return send_all(sock, s, strlen(s));
}

static void send_simple(int sock, const char *status, const char *body) {
    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.1 %s\r\n"
             "Content-Type: text/plain\r\n"
             "Content-Length: %u\r\n"
             "Access-Control-Allow-Origin: *\r\n"
             "Connection: close\r\n\r\n",
             status, (unsigned)strlen(body));
    if (send_str(sock, hdr)) send_str(sock, body);
}

static int register_client(void) {
    int slot = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < CAMSTREAM_MAX_CLIENTS; i++) {
        if (s_waiters[i] == NULL) {
            s_waiters[i] = xTaskGetCurrentTaskHandle();
            s_clients++;
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return slot;
}

static void unregister_client(int slot) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_waiters[slot] = NULL;
    s_clients--;
    xSemaphoreGive(s_lock);
}

static void serve_stream(int sock, uint32_t min_interval_ms) {
    int slot = register_client();
    if (slot < 0) {
        send_simple(sock, "503 Service Unavailable", "Too many stream clients");
        return;
    }
    wake_capture_task();

    if (send_str(sock,
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: multipart/x-mixed-replace; boundary=" PART_BOUNDARY "\r\n"
                 "Access-Control-Allow-Origin: *\r\n"
                 "Cache-Control: no-cache, no-store, must-revalidate\r\n"
                 "Pragma: no-cache\r\n"
                 "Connection: close\r\n\r\n")) {
        uint32_t last_seq = 0;
        uint32_t last_sent_ms = 0;
        uint32_t last_frame_ms = millis();
        for (;;) {
            if (min_interval_ms) {
                uint32_t since = millis() - last_sent_ms;
                if (since < min_interval_ms) vTaskDelay(pdMS_TO_TICKS(min_interval_ms - since));
            }

            const camstream_frame_t *frame = acquire_newer(last_seq);
            if (frame == NULL) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
                if (millis() - last_frame_ms > STREAM_NO_FRAME_TIMEOUT_MS) break;
                continue;
            }

            char part[160];
            int plen = snprintf(part, sizeof(part),
                                "\r\n--" PART_BOUNDARY "\r\n"
                                "Content-Type: image/jpeg\r\n"
                                "Content-Length: %u\r\n"
                                "X-Timestamp: %u.%03u\r\n\r\n",
                                (unsigned)frame->len,
                                (unsigned)(frame->timestamp_ms / 1000),
                                (unsigned)(frame->timestamp_ms % 1000));
            bool ok = send_all(sock, part, plen) && send_all(sock, frame->buf, frame->len);
            last_seq = frame->seq;
            camstream_release(frame);
            if (!ok) break;
            last_sent_ms = last_frame_ms = millis();
        }
    }
    unregister_client(slot);
}

static void serve_snapshot(int sock) {
    const camstream_frame_t *frame = camstream_acquire_fresh(200, 2000);
    if (frame == NULL) {
        send_simple(sock, "503 Service Unavailable", "No camera frame available");
        return;
    }
    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: image/jpeg\r\n"
             "Content-Length: %u\r\n"
             "Access-Control-Allow-Origin: *\r\n"
             "Cache-Control: no-cache, no-store, must-revalidate\r\n"
             "Connection: close\r\n\r\n",
             (unsigned)frame->len);
    if (send_str(sock, hdr)) send_all(sock, frame->buf, frame->len);
    camstream_release(frame);
}

static void client_task(void *parameter) {
    int sock = (int)(intptr_t)parameter;

    // Read the request head (we only care about the request line)
    char req[512];
    size_t n = 0;
    while (n < sizeof(req) - 1) {
        int r = recv(sock, req + n, sizeof(req) - 1 - n, 0);
        if (r <= 0) break;
        n += r;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    req[n] = 0;

    char *path = NULL;
    if (strncmp(req, "GET ", 4) == 0) {
        path = req + 4;
    } else if (strncmp(req, "OPTIONS ", 8) == 0) {
        send_str(sock,
                 "HTTP/1.1 204 No Content\r\n"
                 "Access-Control-Allow-Origin: *\r\n"
                 "Access-Control-Allow-Methods: GET, OPTIONS\r\n"
                 "Access-Control-Allow-Headers: *\r\n"
                 "Connection: close\r\n\r\n");
    } else if (n > 0) {
        send_simple(sock, "405 Method Not Allowed", "Only GET is supported");
    }

    if (path) {
        char *end = strchr(path, ' ');
        if (end) *end = 0;
        char *query = strchr(path, '?');
        if (query) *query++ = 0;

        uint32_t min_interval_ms = 0;
        if (query) {
            char *fps = strstr(query, "fps=");
            if (fps) {
                int v = atoi(fps + 4);
                if (v > 0) min_interval_ms = 1000 / (v > 60 ? 60 : v);
            }
        }

        bool is_stream = !strcmp(path, "/") || !strcmp(path, "/stream") || !strcmp(path, "/cam/stream");
        bool is_snapshot = !strcmp(path, "/snapshot") || !strcmp(path, "/cam/snapshot");

        if (!is_stream && !is_snapshot) {
            send_simple(sock, "404 Not Found", "Use /stream or /snapshot");
        } else if (cam_error != ESP_OK) {
            char body[80];
            snprintf(body, sizeof(body), "Camera module is not connected or defective. Error Code: 0x%x", cam_error);
            send_simple(sock, "503 Service Unavailable", body);
        } else if (is_stream) {
            serve_stream(sock, min_interval_ms);
        } else {
            serve_snapshot(sock);
        }
    }

    shutdown(sock, SHUT_RDWR);
    close(sock);
    vTaskDelete(NULL);
}

static void server_task(void *parameter) {
    int listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_sock < 0) {
        log_e("camstream: socket() failed: %d", errno);
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(CAMSTREAM_PORT);
    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_sock, 4) != 0) {
        log_e("camstream: bind/listen on port %d failed: %d", CAMSTREAM_PORT, errno);
        close(listen_sock);
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int sock = accept(listen_sock, (struct sockaddr *)&client_addr, &addr_len);
        if (sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        int nodelay = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        struct timeval rcv_to = {.tv_sec = 3, .tv_usec = 0};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_to, sizeof(rcv_to));
        struct timeval snd_to = {.tv_sec = 10, .tv_usec = 0};
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));

        if (xTaskCreate(client_task, "camstream_cli", 4096, (void *)(intptr_t)sock, 5, NULL) != pdPASS) {
            log_e("camstream: could not create client task");
            close(sock);
        }
    }
}

void camstream_begin(void) {
    if (s_started) return;
    ensure_init();
    memset(s_slots, 0, sizeof(s_slots));
    memset(s_waiters, 0, sizeof(s_waiters));
    xTaskCreate(capture_task, "camstream_cap", 4096, NULL, 6, &s_capture_task);
    xTaskCreate(server_task, "camstream_srv", 3072, NULL, 4, NULL);
    s_started = true;
}
