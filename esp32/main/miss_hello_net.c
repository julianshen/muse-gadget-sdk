/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// See miss_hello_net.h. Downloads are https with the certificate bundle,
// into PSRAM, size-capped; nothing is written to flash until the bytes
// are complete and validated.

#include "miss_hello_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "miss_hello_display.h"
#include "rom/tjpgd.h"

static const char *TAG = "mh_net";

#define MH_COVER_MAX_BYTES  (512 * 1024)   // Spotify covers are ~10-100 KB
#define MH_GIF_MAX_BYTES    (2 * 1024 * 1024)
#define MH_FONT_MAX_BYTES   (6 * 1024 * 1024)
#define MH_ASSETS_MAX       16
#define MH_QUEUE_LEN        4

// --- Download --------------------------------------------------------------

// GET url into a fresh PSRAM buffer (caller frees). NULL on any failure:
// non-https, non-200, missing/oversized Content-Length, short read.
static uint8_t *mh_fetch(const char *url, size_t max_bytes, size_t *out_len) {
    *out_len = 0;
    if (!url || strncmp(url, "https://", 8) != 0) {
        ESP_LOGW(TAG, "refusing non-https URL");
        return NULL;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 20000,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return NULL;
    uint8_t *buf = NULL;
    if (esp_http_client_open(http, 0) == ESP_OK &&
        esp_http_client_fetch_headers(http) >= 0 &&
        esp_http_client_get_status_code(http) == 200) {
        int len = esp_http_client_get_content_length(http);
        if (len > 0 && (size_t)len <= max_bytes) {
            buf = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM);
            if (buf && esp_http_client_read_response(http, (char *)buf, len) == len) {
                *out_len = (size_t)len;
            } else {
                free(buf);
                buf = NULL;
            }
        } else {
            ESP_LOGW(TAG, "size %d out of range (max %u)", len, (unsigned)max_bytes);
        }
    } else {
        ESP_LOGW(TAG, "fetch failed: %s", url);
    }
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    return buf;
}

// --- Spotify cover: baseline JPEG via the ROM TJpgDec ----------------------

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
    uint16_t *pixels;  // w x h RGB565, high byte first
    int w;
    int h;
} jpeg_ctx_t;

static UINT mh_jpeg_in(JDEC *jd, BYTE *buf, UINT len) {
    jpeg_ctx_t *c = jd->device;
    size_t avail = c->len - c->pos;
    if ((size_t)len > avail) len = (UINT)avail;
    if (buf && len) memcpy(buf, c->data + c->pos, len);
    c->pos += len;
    return len;
}

static UINT mh_jpeg_out(JDEC *jd, void *bitmap, JRECT *rect) {
    jpeg_ctx_t *c = jd->device;
    const uint8_t *rgb = bitmap;  // RGB888, as image_fetch.c relies on
    for (int y = rect->top; y <= rect->bottom; y++) {
        for (int x = rect->left; x <= rect->right; x++, rgb += 3) {
            if (x < 0 || x >= c->w || y < 0 || y >= c->h) continue;
            uint16_t px = (uint16_t)(((rgb[0] & 0xF8) << 8) |
                                     ((rgb[1] & 0xFC) << 3) | (rgb[2] >> 3));
            c->pixels[y * c->w + x] = (uint16_t)((px >> 8) | (px << 8));
        }
    }
    return 1;
}

// Decode a JPEG scaled by a power of two to fit the 172x214 face area.
// Returns PSRAM pixels (caller frees) or NULL (progressive JPEG, corrupt,
// too large even at 1/8).
static uint16_t *mh_decode_cover(const uint8_t *data, size_t len,
                                 int *out_w, int *out_h) {
    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) return NULL;
    void *pool = malloc(3100);  // the ROM decoder's documented work pool
    if (!pool) return NULL;
    jpeg_ctx_t ctx = {.data = data, .len = len};
    JDEC jd = {0};  // the ROM decoder does not clear this (image_fetch.c)
    uint16_t *pixels = NULL;
    if (jd_prepare(&jd, mh_jpeg_in, pool, 3100, &ctx) == JDR_OK) {
        uint8_t scale = 0;
        while (scale < 3 && ((int)(jd.width >> scale) > 172 ||
                             (int)(jd.height >> scale) > 214)) {
            scale++;
        }
        int w = (int)(jd.width >> scale), h = (int)(jd.height >> scale);
        if (w > 0 && h > 0 && w <= 172 && h <= 214) {
            pixels = heap_caps_calloc((size_t)w * h, sizeof(uint16_t),
                                      MALLOC_CAP_SPIRAM);
            if (pixels) {
                ctx.pixels = pixels;
                ctx.w = w;
                ctx.h = h;
                // jd_decomp continues where jd_prepare stopped reading;
                // ctx.pos stays where prepare left it.
                if (jd_decomp(&jd, mh_jpeg_out, scale) == JDR_OK) {
                    *out_w = w;
                    *out_h = h;
                } else {
                    free(pixels);
                    pixels = NULL;
                }
            }
        }
    }
    free(pool);
    return pixels;
}

// --- Spotify -----------------------------------------------------------------

// The last cover downloaded, so a refresh of the same track (the agent
// pushes every poll or two) does not download it again.
static char s_cover_url[512] = "";
static char s_cover_title[128] = "";

typedef struct {
    char title[128];
    char artist[128];
    char cover_url[512];
    bool playing;
    int ttl_s;
} spotify_job_t;

static void mh_run_spotify(const spotify_job_t *job, mh_net_result_t *r) {
    if (!job->playing && !job->title[0]) {
        mh_display_clear_spotify();
        s_cover_url[0] = s_cover_title[0] = '\0';
        r->ok = true;
        return;
    }
    uint16_t *cover = NULL;
    int cover_w = 0, cover_h = 0;
    bool cover_keep = false;
    if (job->cover_url[0] && strcmp(job->cover_url, s_cover_url) != 0) {
        size_t len = 0;
        uint8_t *jpeg = mh_fetch(job->cover_url, MH_COVER_MAX_BYTES, &len);
        if (jpeg) {
            cover = mh_decode_cover(jpeg, len, &cover_w, &cover_h);
            r->bytes = (int)len;
            free(jpeg);
        }
        if (cover) {
            snprintf(s_cover_url, sizeof(s_cover_url), "%s", job->cover_url);
            snprintf(s_cover_title, sizeof(s_cover_title), "%s", job->title);
        } else {
            // A bad cover must not hide the track: music face instead,
            // and forget the URL so a later push retries the download.
            ESP_LOGW(TAG, "cover failed; showing the music expression");
            s_cover_url[0] = s_cover_title[0] = '\0';
        }
    } else if (strcmp(job->title, s_cover_title) == 0 && s_cover_url[0]) {
        cover_keep = true;  // same track: the cover on show stays
    } else {
        s_cover_url[0] = s_cover_title[0] = '\0';  // new track, no cover
    }
    mh_display_set_spotify(job->title, job->artist, job->playing, job->ttl_s,
                           cover, cover_w, cover_h, cover_keep);
    r->cover = cover != NULL || cover_keep;
    r->ok = true;
    free(cover);
}

// --- Asset update --------------------------------------------------------------

static const char *const MH_FACE_NAMES[] = {
    "wink", "sleep", "happy", "wave", "think", "work", "shy",
    "surprise", "worried", "proud", "kiss", "coffee", "rain", "music",
};

// name -> path in the assets partition; false for an unknown name (the
// whitelist is also what keeps a name from escaping the directory).
static bool mh_asset_path(const char *name, char *path, size_t cap,
                          bool *is_font) {
    *is_font = false;
    if (strcmp(name, "font16") == 0) {
        *is_font = true;
        snprintf(path, cap, "/assets/font16.vlw");
        return true;
    }
    for (size_t i = 0; i < sizeof(MH_FACE_NAMES) / sizeof(MH_FACE_NAMES[0]); i++) {
        if (strcmp(name, MH_FACE_NAMES[i]) == 0) {
            snprintf(path, cap, "/assets/face-%s.gif", name);
            return true;
        }
    }
    return false;
}

static bool mh_sha256_hex(const uint8_t *data, size_t len, char out[65]) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t hash[32];
    if (!md || mbedtls_md(md, data, len, hash) != 0) return false;
    for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", hash[i]);
    out[64] = '\0';
    return true;
}

// Format checks before anything is overwritten: a GIF expression is
// exactly the panel's 172x320 with a trailer; the font is a VLW v11 with
// a sane glyph count (miss_hello_display.c parses the same header).
static bool mh_asset_valid(const uint8_t *data, size_t len, bool is_font) {
    if (is_font) {
        if (len < 24) return false;
        int32_t count = (int32_t)(((uint32_t)data[0] << 24) |
                                  ((uint32_t)data[1] << 16) |
                                  ((uint32_t)data[2] << 8) | data[3]);
        int32_t version = (int32_t)(((uint32_t)data[4] << 24) |
                                    ((uint32_t)data[5] << 16) |
                                    ((uint32_t)data[6] << 8) | data[7]);
        return count > 0 && count <= 100000 && version == 11;
    }
    if (len < 1024) return false;
    if (memcmp(data, "GIF87a", 6) != 0 && memcmp(data, "GIF89a", 6) != 0) {
        return false;
    }
    int w = data[6] | (data[7] << 8);
    int h = data[8] | (data[9] << 8);
    return w == 172 && h == 320 && data[len - 1] == 0x3B;
}

// Replace one asset. The download and every check happen before the file
// is opened, so any failure here leaves the old asset untouched. The
// write itself is in place (the assets partition is nearly full; a
// temp copy of a GIF, let alone the 4 MB font, does not fit beside the
// old one), under the display's file lock so the tick never reads a
// half-written file. A power cut mid-write can corrupt this one asset;
// the display degrades to blue for it and the update can be re-pushed.
static bool mh_update_one(const mh_asset_req_t *req, mh_net_result_t *r) {
    char path[64];
    bool is_font = false;
    if (!mh_asset_path(req->name, path, sizeof(path), &is_font)) {
        snprintf(r->code, sizeof(r->code), "invalid_params");
        snprintf(r->message, sizeof(r->message),
                 "%s: name must be an expression or font16", req->name);
        return false;
    }
    size_t len = 0;
    uint8_t *data = mh_fetch(req->url,
                             is_font ? MH_FONT_MAX_BYTES : MH_GIF_MAX_BYTES,
                             &len);
    if (!data) {
        snprintf(r->code, sizeof(r->code), "download_failed");
        snprintf(r->message, sizeof(r->message), "%s: download failed",
                 req->name);
        return false;
    }
    bool ok = mh_asset_valid(data, len, is_font);
    if (!ok) {
        snprintf(r->code, sizeof(r->code), "invalid_asset");
        snprintf(r->message, sizeof(r->message),
                 "%s: not a valid %s; old asset kept", req->name,
                 is_font ? "VLW v11 font" : "172x320 GIF");
    }
    if (ok && req->sha256[0]) {
        char hex[65];
        ok = mh_sha256_hex(data, len, hex) &&
             strcasecmp(hex, req->sha256) == 0;
        if (!ok) {
            snprintf(r->code, sizeof(r->code), "sha256_mismatch");
            snprintf(r->message, sizeof(r->message),
                     "%s: sha256 mismatch; old asset kept", req->name);
        }
    }
    if (ok && !mh_display_ensure_assets()) {
        ok = false;
        snprintf(r->code, sizeof(r->code), "assets_unmounted");
        snprintf(r->message, sizeof(r->message),
                 "assets partition not mounted");
    }
    if (ok) {
        // In place: the new file must fit in the old one's space plus
        // whatever the partition has free.
        struct stat st;
        size_t old_len = stat(path, &st) == 0 ? (size_t)st.st_size : 0;
        size_t total = 0, used = 0;
        size_t free_bytes = 0;
        if (esp_littlefs_info("assets", &total, &used) == ESP_OK &&
            total > used) {
            free_bytes = total - used;
        }
        if (len > old_len + free_bytes) {
            ok = false;
            snprintf(r->code, sizeof(r->code), "no_space");
            snprintf(r->message, sizeof(r->message),
                     "%s: %u bytes does not fit (old %u + free %u); "
                     "old asset kept",
                     req->name, (unsigned)len, (unsigned)old_len,
                     (unsigned)free_bytes);
        }
    }
    if (ok) {
        mh_display_assets_lock();
        FILE *f = fopen(path, "wb");
        ok = f && fwrite(data, 1, len, f) == len && fflush(f) == 0 &&
             fsync(fileno(f)) == 0;
        if (f && fclose(f) != 0) ok = false;
        mh_display_assets_unlock();
        if (!ok) {
            snprintf(r->code, sizeof(r->code), "write_failed");
            snprintf(r->message, sizeof(r->message),
                     "%s: write failed", req->name);
        }
    }
    if (ok) {
        r->bytes += (int)len;
        mh_display_asset_updated(is_font);
        ESP_LOGI(TAG, "asset updated: %s (%u bytes)", path, (unsigned)len);
    }
    free(data);
    return ok;
}

typedef struct {
    mh_asset_req_t reqs[MH_ASSETS_MAX];
    int count;
} assets_job_t;

static void mh_run_assets(const assets_job_t *job, mh_net_result_t *r) {
    for (int i = 0; i < job->count; i++) {
        if (mh_update_one(&job->reqs[i], r)) {
            r->updated++;
        } else {
            r->failed++;
        }
    }
    r->ok = r->failed == 0;
    if (!r->ok && r->updated > 0) {
        // Keep the first failure's code; say how much did land.
        char detail[192];
        snprintf(detail, sizeof(detail), "%.128s (updated %d of %d)",
                 r->message, r->updated, job->count);
        snprintf(r->message, sizeof(r->message), "%s", detail);
    }
}

// --- Worker --------------------------------------------------------------------

typedef struct {
    bool is_spotify;
    union {
        spotify_job_t spotify;
        assets_job_t assets;
    };
    mh_net_done_cb_t done;
    void *ctx;
} mh_job_t;

static QueueHandle_t s_queue = NULL;

static void mh_worker(void *arg) {
    (void)arg;
    mh_job_t *job;
    for (;;) {
        if (xQueueReceive(s_queue, &job, portMAX_DELAY) != pdTRUE) continue;
        mh_net_result_t result = {0};
        if (job->is_spotify) {
            mh_run_spotify(&job->spotify, &result);
        } else {
            mh_run_assets(&job->assets, &result);
        }
        if (job->done) job->done(job->ctx, &result);
        free(job);
    }
}

static bool mh_enqueue(mh_job_t *job) {
    if (!s_queue) {
        s_queue = xQueueCreate(MH_QUEUE_LEN, sizeof(mh_job_t *));
        if (!s_queue) return false;
        // Internal stack: this task writes flash (littlefs), which the
        // session task's PSRAM stack must not do.
        if (xTaskCreate(mh_worker, "mh_net", 12288, NULL, 4, NULL) != pdPASS) {
            return false;
        }
    }
    if (xQueueSend(s_queue, &job, 0) != pdTRUE) return false;
    return true;
}

bool mh_net_set_spotify(const char *title, const char *artist,
                        const char *cover_url, bool playing, int ttl_s,
                        mh_net_done_cb_t done, void *ctx) {
    mh_job_t *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM);
    if (!job) return false;
    job->is_spotify = true;
    snprintf(job->spotify.title, sizeof(job->spotify.title), "%s",
             title ? title : "");
    snprintf(job->spotify.artist, sizeof(job->spotify.artist), "%s",
             artist ? artist : "");
    snprintf(job->spotify.cover_url, sizeof(job->spotify.cover_url), "%s",
             cover_url ? cover_url : "");
    job->spotify.playing = playing;
    job->spotify.ttl_s = ttl_s;
    job->done = done;
    job->ctx = ctx;
    if (!mh_enqueue(job)) {
        free(job);
        return false;
    }
    return true;
}

bool mh_net_update_assets(const mh_asset_req_t *reqs, int count,
                          mh_net_done_cb_t done, void *ctx) {
    if (!reqs || count <= 0 || count > MH_ASSETS_MAX) return false;
    mh_job_t *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM);
    if (!job) return false;
    job->is_spotify = false;
    memcpy(job->assets.reqs, reqs, (size_t)count * sizeof(mh_asset_req_t));
    job->assets.count = count;
    job->done = done;
    job->ctx = ctx;
    if (!mh_enqueue(job)) {
        free(job);
        return false;
    }
    return true;
}
