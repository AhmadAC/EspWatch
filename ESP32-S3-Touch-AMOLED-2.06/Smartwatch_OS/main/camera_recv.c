// File: Smartwatch_OS/main/camera_recv.c
//
// Camera video receiver for the watch. Three interchangeable transports feed
// the same JPEG reassembler / decoder:
//
//   * Wi-Fi raw   - 802.11 data frames sniffed in promiscuous mode
//                   (legacy "CAM" header, "robot" 0xCAFEBABE header, or "CV" v2)
//   * ESP-NOW     - "CV" v2 packets, plus the pyCAR/ROBOT discovery handshakes
//   * BLE         - "CV" v2 packets as GATT notifications (see camera_ble.c)
//
// All radio work happens in ONE worker task so the UI thread never blocks.
#include "camera_recv.h"
#include "camera_reasm.h"
#include "camera_ble.h"
#include "wifi_app.h"

#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

static const char *TAG = "CAMERA_RECV";

// Chunk sizes of the two legacy raw-Wi-Fi protocols (payload bytes per frame).
#define CAM_LEGACY_CHUNK  1300    // "CAM" + idx,total,len
#define CAM_ROBOT_CHUNK   1000    // 0xCAFEBABE header
#define CAM_ROBOT_MAGIC   0xCAFEBABEu

#define CAM_DEBUG_DUMP    1       // hexdump (1/s) of frames for us that match no protocol
#define CAM_LINK_TIMEOUT_MS 3000

// ---- legacy globals ---------------------------------------------------------
uint8_t *canvas_buffer = NULL;
volatile bool new_frame_ready = false;
uint8_t *latest_frame_buffer = NULL;
uint32_t latest_frame_len = 0;

// ---- state ------------------------------------------------------------------
enum { XI_RAW = 0, XI_NOW = 1, XI_BLE = 2, XI_COUNT = 3 };

typedef struct {
    cam_reasm_t r;
    volatile uint32_t pkts;      // chunks that matched this transport's protocol
    volatile uint32_t frames;    // complete frames delivered
} xport_t;

static xport_t   s_x[XI_COUNT];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static uint8_t  *s_ready_buf = NULL;       // newest complete frame
static uint8_t  *s_decode_buf = NULL;      // frame being decoded / saved by the UI
static uint32_t  s_ready_len = 0;

static volatile uint32_t s_last_frame_ms = 0;
static volatile uint32_t s_frames_total = 0;
static volatile uint32_t s_raw_seen = 0;   // every data frame the radio heard
static uint32_t s_decode_err = 0;

static TaskHandle_t s_task = NULL;
static volatile bool    s_want_run = false;
static volatile uint8_t s_want_mask = CAM_XPORT_ALL;

static bool s_radio = false, s_raw_on = false, s_now_on = false, s_ble_on = false;

static uint8_t s_watch_mac[6];
static const uint8_t BROADCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// handshake mailbox (written by the ESP-NOW callback, consumed by the worker)
#define HS_LEGACY_ACK 0x01
#define HS_ROBOT_REQ  0x02
static struct { uint8_t flags; uint8_t legacy_mac[6]; uint8_t robot_mac[6]; } s_hs;
static uint8_t s_cam_mac[6];
static bool    s_cam_known = false;
static uint32_t s_hs_legacy_cnt = 0, s_hs_robot_cnt = 0;
static uint8_t  s_xp_sent = 0xFF;      // last transport mask announced to the camera (0xFF = none yet)

typedef struct {
    char    message[16];
    uint8_t mac_addr[6];
} __attribute__((packed)) pairing_packet_t;

static inline uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static inline uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

bool is_camera_connected(void)
{
    uint32_t t = s_last_frame_ms;
    return s_want_run && t != 0 && (now_ms() - t) < CAM_LINK_TIMEOUT_MS;
}

// =============================================================================
// JPEG decode (UI thread only)
// =============================================================================
unsigned int jpg_input_func(JDEC *jd, uint8_t *buf, unsigned int num)
{
    jpeg_decode_t *dec = (jpeg_decode_t *)jd->device;
    if (dec->offset + num > dec->len) num = dec->len - dec->offset;
    if (buf) memcpy(buf, dec->data + dec->offset, num);
    dec->offset += num;
    return num;
}

unsigned int jpg_output_func(JDEC *jd, void *bitmap, JRECT *rect)
{
    jpeg_decode_t *dec = (jpeg_decode_t *)jd->device;
    const uint16_t *in = (const uint16_t *)bitmap;
    int w = rect->right - rect->left + 1;
    int h = rect->bottom - rect->top + 1;
    for (int y = 0; y < h; y++) {
        uint32_t oy = dec->y_off + rect->top + y;
        if (oy >= dec->out_height) break;                 // clip bottom (old code overflowed here)
        for (int x = 0; x < w; x++) {
            uint32_t ox = dec->x_off + rect->left + x;
            if (ox >= dec->out_width) break;              // clip right
            uint16_t px = in[y * w + x];
#if CAM_SWAP_BYTES
            px = (uint16_t)((px << 8) | (px >> 8));
#endif
            dec->out_buf[oy * dec->out_width + ox] = px;
        }
    }
    return 1;
}

static uint8_t s_jd_work[4096] __attribute__((aligned(4)));
static uint32_t s_last_w = 0, s_last_h = 0;

bool camera_render_frame(void)
{
    if (!new_frame_ready || !canvas_buffer || !s_decode_buf) return false;

    uint32_t len;
    portENTER_CRITICAL(&s_mux);
    if (!new_frame_ready) { portEXIT_CRITICAL(&s_mux); return false; }
    uint8_t *t = s_decode_buf; s_decode_buf = s_ready_buf; s_ready_buf = t;
    len = s_ready_len;
    new_frame_ready = false;
    portEXIT_CRITICAL(&s_mux);

    latest_frame_buffer = s_decode_buf;      // stays valid until the next render
    latest_frame_len = len;

    JDEC jd;
    jpeg_decode_t dec = {
        .data = s_decode_buf, .len = len, .offset = 0,
        .out_buf = (uint16_t *)canvas_buffer,
        .out_width = CAM_WIDTH, .out_height = CAM_HEIGHT,
    };

    uint8_t scale = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        dec.offset = 0;
        JRESULT rc = jd_prepare(&jd, jpg_input_func, s_jd_work, sizeof(s_jd_work), &dec);
        if (rc != JDR_OK) { s_decode_err++; ESP_LOGW(TAG, "jd_prepare failed (%d), len=%u", (int)rc, (unsigned)len); return false; }

        if (attempt == 0) {            // shrink big pictures (640x480 -> 1/2, ...) to fit the canvas
            while (scale < 3 && (((uint32_t)jd.width >> scale) > CAM_WIDTH || ((uint32_t)jd.height >> scale) > CAM_HEIGHT)) scale++;
        } else {
            scale = 0;                 // fallback: scaling unsupported, clip instead
        }
        uint32_t w = (uint32_t)jd.width >> scale, h = (uint32_t)jd.height >> scale;
        dec.x_off = (w < CAM_WIDTH)  ? (CAM_WIDTH  - w) / 2 : 0;
        dec.y_off = (h < CAM_HEIGHT) ? (CAM_HEIGHT - h) / 2 : 0;
        if (w != s_last_w || h != s_last_h) {      // size changed: clear the letterbox
            memset(canvas_buffer, 0, CAM_WIDTH * CAM_HEIGHT * 2);
            s_last_w = w; s_last_h = h;
        }
        rc = jd_decomp(&jd, jpg_output_func, scale);
        if (rc == JDR_OK) return true;
        if (rc == JDR_PAR && scale > 0) continue;
        s_decode_err++;
        ESP_LOGW(TAG, "jd_decomp failed (%d)", (int)rc);
        return false;
    }
    return false;
}

void save_photo_to_sd(void)
{
    if (latest_frame_buffer == NULL || latest_frame_len == 0) {
        ESP_LOGE(TAG, "No frame to save");
        return;
    }
    char filepath[64];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    snprintf(filepath, sizeof(filepath), "/sdcard/photo_%lld.jpg", (long long)tv.tv_sec);
    FILE *f = fopen(filepath, "wb");
    if (f == NULL) { ESP_LOGE(TAG, "Failed to open file for writing: %s", filepath); return; }
    fwrite(latest_frame_buffer, 1, latest_frame_len, f);
    fclose(f);
    ESP_LOGI(TAG, "Saved photo to: %s", filepath);
}

// =============================================================================
// Frame hand-off (any transport -> UI): pointer swaps only, no copying
// =============================================================================
static void frame_complete(int xi, uint32_t len)
{
    cam_reasm_t *r = &s_x[xi].r;
    portENTER_CRITICAL(&s_mux);
    uint8_t *t = s_ready_buf; s_ready_buf = r->buf; r->buf = t;   // r gets a spare buffer
    s_ready_len = len;
    new_frame_ready = true;
    portEXIT_CRITICAL(&s_mux);
    s_x[xi].frames++;
    s_frames_total++;
    s_last_frame_ms = now_ms();
}

static void feed_chunk(int xi, bool has_id, uint32_t id, uint16_t idx, uint16_t total,
                       uint16_t chunk_size, const uint8_t *data, uint16_t len)
{
    s_x[xi].pkts++;
    uint32_t out = 0;
    cam_reasm_result_t res = cam_reasm_push(&s_x[xi].r, has_id, id, idx, total, chunk_size, data, len, &out);
    if (res == CAM_REASM_FRAME_DONE) {
        frame_complete(xi, out);
    } else if (res == CAM_REASM_REJECTED) {
        uint32_t bad = s_x[xi].r.chunks_bad;
        if (bad == 1 || (bad % 500) == 0) {
            ESP_LOGW(TAG, "xport %d rejected chunk idx=%u total=%u len=%u (expected chunk=%u) [%u bad]",
                     xi, idx, total, len, chunk_size, (unsigned)bad);
        }
    }
}

// "CV" v2:  'C' 'V' ver(=2) flags | frame_id u16 | idx u16 | total u16 | chunk_size u16 | payload
static void handle_v2(int xi, const uint8_t *d, uint32_t n)
{
    if (n <= 12 || d[0] != 'C' || d[1] != 'V' || d[2] != 2) return;
    feed_chunk(xi, true, rd16(d + 4), rd16(d + 6), rd16(d + 8), rd16(d + 10), d + 12, (uint16_t)(n - 12));
}

void camera_rx_v2_packet(cam_transport_t xport, const uint8_t *data, uint16_t len)
{
    int xi = (xport == CAM_XPORT_WIFI_RAW) ? XI_RAW : (xport == CAM_XPORT_ESPNOW) ? XI_NOW : XI_BLE;
    handle_v2(xi, data, len);
}

// =============================================================================
// Transport 1: Wi-Fi raw (promiscuous)
// =============================================================================
static void wifi_promiscuous_rx_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (type != WIFI_PKT_DATA) return;
    const wifi_promiscuous_pkt_t *pkt = (const wifi_promiscuous_pkt_t *)buf;
    const uint8_t *p = pkt->payload;
    uint32_t len = pkt->rx_ctrl.sig_len;
    s_raw_seen++;

    if (len < 24 + 9) return;
    if (((p[0] >> 2) & 0x03) != 2) return;                       // not a data frame

    const uint8_t *dst = p + 4;                                   // address 1
    if (memcmp(dst, s_watch_mac, 6) != 0 && memcmp(dst, BROADCAST_MAC, 6) != 0) return;

    uint32_t hdr = 24;
    if (p[0] & 0x80) hdr += 2;                                    // QoS data
    if ((p[1] & 0x03) == 0x03) hdr += 6;                          // 4-address frame
    if (len <= hdr + 9) return;
    const uint8_t *c = p + hdr;
    uint32_t cl = len - hdr;

    if (c[0] == 'C' && c[1] == 'A' && c[2] == 'M') {              // legacy: no frame counter
        uint16_t chunk_len = rd16(c + 7);
        if (9u + chunk_len > cl) return;
        feed_chunk(XI_RAW, false, 0, rd16(c + 3), rd16(c + 5), CAM_LEGACY_CHUNK, c + 9, chunk_len);
        return;
    }
    if (cl >= 12 && rd32(c) == CAM_ROBOT_MAGIC) {                 // robot protocol
        uint16_t chunk_len = rd16(c + 10);
        if (12u + chunk_len > cl) return;
        feed_chunk(XI_RAW, true, rd16(c + 4), rd16(c + 6), rd16(c + 8), CAM_ROBOT_CHUNK, c + 12, chunk_len);
        return;
    }
    if (c[0] == 'C' && c[1] == 'V') {                             // v2
        s_x[XI_RAW].pkts++;
        handle_v2(XI_RAW, c, cl);
        return;
    }
#if CAM_DEBUG_DUMP
    static uint32_t last_dump = 0;
    uint32_t t = now_ms();
    if (t - last_dump > 1000) {
        last_dump = t;
        ESP_LOGI(TAG, "raw frame for us, unknown payload (len=%u): first bytes:", (unsigned)cl);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, c, cl > 24 ? 24 : cl, ESP_LOG_INFO);
    }
#endif
}

static void raw_enable(void)
{
    esp_wifi_get_mac(WIFI_IF_STA, s_watch_mac);
    wifi_promiscuous_filter_t filter = { .filter_mask = WIFI_PROMIS_FILTER_MASK_DATA };
    esp_wifi_set_promiscuous_filter(&filter);
    esp_wifi_set_promiscuous_rx_cb(wifi_promiscuous_rx_cb);
    esp_err_t e = esp_wifi_set_promiscuous(true);
    if (e != ESP_OK) { ESP_LOGE(TAG, "promiscuous enable failed: %s", esp_err_to_name(e)); return; }
    s_raw_on = true;
    ESP_LOGI(TAG, "Wi-Fi raw ON (ch %d, mac %02x:%02x:%02x:%02x:%02x:%02x)", CAM_WIFI_CHANNEL,
             s_watch_mac[0], s_watch_mac[1], s_watch_mac[2], s_watch_mac[3], s_watch_mac[4], s_watch_mac[5]);
}

static void raw_disable(void)
{
    esp_wifi_set_promiscuous(false);
    s_raw_on = false;
}

// =============================================================================
// Transport 2: ESP-NOW
// =============================================================================
static void esp_now_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    (void)info;
    if (len <= 0) return;
    if (len > 12 && data[0] == 'C' && data[1] == 'V') {
        if (!s_x[XI_NOW].r.buf) return;          // ESP-NOW video not selected
        s_x[XI_NOW].pkts++;
        handle_v2(XI_NOW, data, (uint32_t)len);
        return;
    }
    if (len >= 9 && memcmp(data, "pyCAM_ACK", 9) == 0) {
        portENTER_CRITICAL(&s_mux);
        s_hs.flags |= HS_LEGACY_ACK;
        memcpy(s_hs.legacy_mac, info->src_addr, 6);
        portEXIT_CRITICAL(&s_mux);
        if (s_task) xTaskNotifyGive(s_task);
        return;
    }
    if (len == (int)sizeof(pairing_packet_t) && strncmp((const char *)data, "ROBOT_PAIR_REQ", 16) == 0) {
        const pairing_packet_t *pp = (const pairing_packet_t *)data;
        portENTER_CRITICAL(&s_mux);
        s_hs.flags |= HS_ROBOT_REQ;
        memcpy(s_hs.robot_mac, pp->mac_addr, 6);
        portEXIT_CRITICAL(&s_mux);
        if (s_task) xTaskNotifyGive(s_task);
    }
}

static void ensure_peer(const uint8_t *mac)
{
    if (esp_now_is_peer_exist(mac)) return;
    esp_now_peer_info_t pi = {0};
    memcpy(pi.peer_addr, mac, 6);
    pi.channel = 0;                      // 0 = whatever channel the radio is on
    pi.ifidx = WIFI_IF_STA;
    pi.encrypt = false;
    esp_err_t e = esp_now_add_peer(&pi);
    if (e != ESP_OK) ESP_LOGW(TAG, "esp_now_add_peer failed: %s", esp_err_to_name(e));
}

static void now_enable(void)
{
    esp_err_t e = esp_now_init();
    if (e != ESP_OK) { ESP_LOGE(TAG, "esp_now_init failed: %s", esp_err_to_name(e)); return; }
    esp_now_register_recv_cb(esp_now_recv_cb);
    ensure_peer(BROADCAST_MAC);
    s_now_on = true;
    ESP_LOGI(TAG, "ESP-NOW ON");
}

static void now_disable(void)
{
    if (s_cam_known) {
        const char *stop = "pyCAM_STR_0";
        esp_now_send(s_cam_mac, (const uint8_t *)stop, strlen(stop));
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    esp_now_unregister_recv_cb();
    esp_now_deinit();
    s_cam_known = false;
    s_xp_sent = 0xFF;
    s_now_on = false;
}

static void service_handshakes(void)
{
    if (!s_now_on) return;
    uint8_t flags, lm[6], rm[6];
    portENTER_CRITICAL(&s_mux);
    flags = s_hs.flags; s_hs.flags = 0;
    memcpy(lm, s_hs.legacy_mac, 6); memcpy(rm, s_hs.robot_mac, 6);
    portEXIT_CRITICAL(&s_mux);

    if (flags & HS_LEGACY_ACK) {
        ESP_LOGI(TAG, "camera answered (pyCAM_ACK); requesting stream");
        ensure_peer(lm);
        memcpy(s_cam_mac, lm, 6); s_cam_known = true; s_hs_legacy_cnt++;
        s_xp_sent = 0xFF;                // announce the transport mask on the next tick
        const char *start = "pyCAM_STR_1";
        esp_now_send(lm, (const uint8_t *)start, strlen(start));
    }
    if (flags & HS_ROBOT_REQ) {
        ESP_LOGI(TAG, "robot pairing request; replying");
        ensure_peer(rm);
        pairing_packet_t reply;
        memset(&reply, 0, sizeof(reply));
        strcpy(reply.message, "WATCH_PAIR_ACK");
        esp_read_mac(reply.mac_addr, ESP_MAC_WIFI_STA);
        esp_now_send(rm, (const uint8_t *)&reply, sizeof(reply));
        s_hs_robot_cnt++;
    }
}

// Tell the camera which transports to stream on: "pyCAM_XP_<mask>", mask 1=raw 2=ESP-NOW 4=BLE.
// (BLE needs no announcement: the camera streams while the watch is subscribed.)
static void send_transport_request(void)
{
    if (!s_now_on || !s_cam_known) return;
    char msg[16];
    uint8_t m = s_want_mask & CAM_XPORT_ALL;
    int n = snprintf(msg, sizeof(msg), "pyCAM_XP_%u", (unsigned)m);
    if (esp_now_send(s_cam_mac, (const uint8_t *)msg, (size_t)n) == ESP_OK) s_xp_sent = m;
}

static void send_discovery(void)
{
    static bool toggle = false;
    if (!s_now_on) return;
    toggle = !toggle;
    const char *msg = toggle ? "pyCAR_DISCOVER" : "CV_HELLO";
    esp_now_send(BROADCAST_MAC, (const uint8_t *)msg, strlen(msg));
}

// =============================================================================
// Worker task: reconciles the radio state with what the UI asked for
// =============================================================================
static bool alloc_xport_buf(int xi)
{
    if (s_x[xi].r.buf) return true;
    uint8_t *b = heap_caps_malloc(CAM_MAX_JPEG_BYTES, MALLOC_CAP_SPIRAM);
    if (!b) { ESP_LOGE(TAG, "PSRAM alloc failed for transport %d", xi); return false; }
    cam_reasm_init(&s_x[xi].r, b, CAM_MAX_JPEG_BYTES);
    return true;
}

static bool alloc_shared_bufs(void)
{
    if (!s_ready_buf)  s_ready_buf  = heap_caps_malloc(CAM_MAX_JPEG_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_decode_buf) s_decode_buf = heap_caps_malloc(CAM_MAX_JPEG_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_ready_buf || !s_decode_buf) { ESP_LOGE(TAG, "PSRAM alloc failed (frame buffers)"); return false; }
    return true;
}

static void reconcile(uint8_t mask)
{
    if (mask && !alloc_shared_bufs()) mask = 0;

    bool want_raw = (mask & CAM_XPORT_WIFI_RAW) && alloc_xport_buf(XI_RAW);
    bool want_now_video = (mask & CAM_XPORT_ESPNOW) && alloc_xport_buf(XI_NOW);
    // ESP-NOW also carries the discovery/start handshake the camera needs before it
    // streams raw Wi-Fi frames, so it stays on whenever raw OR ESP-NOW is selected.
    bool want_now = want_raw || want_now_video;
    bool want_ble = (mask & CAM_XPORT_BLE) && camera_ble_available() && alloc_xport_buf(XI_BLE);

    // tear down what is no longer wanted
    if (s_raw_on && !want_raw) raw_disable();
    if (s_now_on && !want_now) now_disable();
    if (s_ble_on && !want_ble) { camera_ble_stop(); s_ble_on = false; }

    // the Wi-Fi radio is only claimed while raw or ESP-NOW is in use
    bool need_radio = want_raw || want_now;
    if (need_radio && !s_radio) {
        if (wifi_app_radio_acquire(CAM_WIFI_CHANNEL) == ESP_OK) s_radio = true;
        else { want_raw = false; want_now = false; }
    }
    if (s_radio && !need_radio) { wifi_app_radio_release(); s_radio = false; }

    if (s_radio && want_raw && !s_raw_on) raw_enable();
    if (s_radio && want_now && !s_now_on) now_enable();
    if (want_ble && !s_ble_on) { camera_ble_start(); s_ble_on = true; }
}

static void cam_task(void *arg)
{
    (void)arg;
    bool running = false;
    uint32_t tick = 0, last_log = 0;

    for (;;) {
        ulTaskNotifyTake(pdTRUE, running ? pdMS_TO_TICKS(500) : portMAX_DELAY);

        bool want = s_want_run;
        if (want && !running) {
            running = true;
            s_last_frame_ms = 0; s_frames_total = 0; s_raw_seen = 0; s_decode_err = 0;
            for (int i = 0; i < XI_COUNT; i++) { s_x[i].pkts = 0; s_x[i].frames = 0; }
            new_frame_ready = false;
            ESP_LOGI(TAG, "stream start, transports=%s", camera_transports_name(s_want_mask));
        }

        reconcile(want ? s_want_mask : 0);

        if (!want) {
            if (running) { running = false; ESP_LOGI(TAG, "stream stopped"); }
            continue;
        }

        service_handshakes();

        // look for a camera until frames flow; also re-handshake if the link died
        tick++;
        if ((tick & 1) == 0 && !is_camera_connected()) send_discovery();
        if (s_cam_known && s_xp_sent != (s_want_mask & CAM_XPORT_ALL)) send_transport_request();

        uint32_t t = now_ms();
        if (t - last_log > 5000) {
            last_log = t;
            s_xp_sent = 0xFF;            // refresh the camera's transport mask every 5 s in case it was missed
            ESP_LOGI(TAG, "raw seen=%u pkts=%u fr=%u | now pkts=%u fr=%u | ble pkts=%u fr=%u | decode_err=%u",
                     (unsigned)s_raw_seen, (unsigned)s_x[XI_RAW].pkts, (unsigned)s_x[XI_RAW].frames,
                     (unsigned)s_x[XI_NOW].pkts, (unsigned)s_x[XI_NOW].frames,
                     (unsigned)s_x[XI_BLE].pkts, (unsigned)s_x[XI_BLE].frames, (unsigned)s_decode_err);
        }
    }
}

static void ensure_task(void)
{
    if (s_task) return;
    if (xTaskCreate(cam_task, "cam_task", 8192, NULL, 5, &s_task) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "failed to create camera task");
    }
}

// =============================================================================
// Public control API
// =============================================================================
void start_camera_stream(void)
{
    ensure_task();
    s_want_run = true;
    if (s_task) xTaskNotifyGive(s_task);
}

void stop_camera_stream(void)
{
    if (!s_want_run) return;                 // cheap no-op (UI calls this on every "home")
    s_want_run = false;
    if (s_task) xTaskNotifyGive(s_task);
}

void camera_set_transports(uint8_t mask)
{
    mask &= CAM_XPORT_ALL;
    if (mask == 0) mask = CAM_XPORT_ALL;
    s_want_mask = mask;
    if (s_task) xTaskNotifyGive(s_task);
}

uint8_t camera_get_transports(void) { return s_want_mask; }

uint8_t camera_cycle_transports(void)
{
    static const uint8_t order[] = { CAM_XPORT_ALL, CAM_XPORT_WIFI_RAW, CAM_XPORT_ESPNOW, CAM_XPORT_BLE };
    uint8_t cur = s_want_mask, next = CAM_XPORT_ALL;
    for (unsigned i = 0; i < sizeof(order); i++) {
        if (order[i] == cur) {
            for (unsigned k = 1; k <= sizeof(order); k++) {
                uint8_t cand = order[(i + k) % sizeof(order)];
                if (cand == CAM_XPORT_BLE && !camera_ble_available()) continue;
                next = cand; break;
            }
            break;
        }
    }
    camera_set_transports(next);
    return next;
}

const char *camera_transports_name(uint8_t mask)
{
    switch (mask & CAM_XPORT_ALL) {
        case CAM_XPORT_ALL:      return "ALL";
        case CAM_XPORT_WIFI_RAW: return "Wi-Fi raw";
        case CAM_XPORT_ESPNOW:   return "ESP-NOW";
        case CAM_XPORT_BLE:      return "BLE";
        case CAM_XPORT_WIFI_RAW | CAM_XPORT_ESPNOW: return "Wi-Fi raw+ESP-NOW";
        case CAM_XPORT_WIFI_RAW | CAM_XPORT_BLE:    return "Wi-Fi raw+BLE";
        case CAM_XPORT_ESPNOW   | CAM_XPORT_BLE:    return "ESP-NOW+BLE";
        default: return "none";
    }
}

const char *camera_diag_text(void)
{
    static char b[384];
    uint8_t m = s_want_mask;
    int n = snprintf(b, sizeof(b), "Mode: %s\n", camera_transports_name(m));
    if (m & CAM_XPORT_WIFI_RAW)
        n += snprintf(b + n, sizeof(b) - n, "Wi-Fi raw: heard %u, ours %u, frames %u\n",
                      (unsigned)s_raw_seen, (unsigned)s_x[XI_RAW].pkts, (unsigned)s_x[XI_RAW].frames);
    if (m & (CAM_XPORT_ESPNOW | CAM_XPORT_WIFI_RAW))
        n += snprintf(b + n, sizeof(b) - n, "ESP-NOW: pkts %u, frames %u, hs %u/%u\n",
                      (unsigned)s_x[XI_NOW].pkts, (unsigned)s_x[XI_NOW].frames,
                      (unsigned)s_hs_legacy_cnt, (unsigned)s_hs_robot_cnt);
    if (m & CAM_XPORT_BLE)
        n += snprintf(b + n, sizeof(b) - n, "BLE: %s, pkts %u, frames %u\n",
                      camera_ble_state(), (unsigned)s_x[XI_BLE].pkts, (unsigned)s_x[XI_BLE].frames);
    if (s_decode_err) snprintf(b + n, sizeof(b) - n, "decode errors: %u\n", (unsigned)s_decode_err);
    return b;
}
