#include "radio_source.h"
#include "radio_hls.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <new>
#include <strings.h>

namespace {
constexpr char kTag[] = "radio_hls";

esp_audio_simple_dec_type_t music_header(const uint8_t *p, size_t size) {
    if (size < 4) return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
    if (!std::memcmp(p, "fLaC", 4)) return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    if (size >= 377 && p[0] == 0x47 && p[188] == 0x47 && p[376] == 0x47) return ESP_AUDIO_SIMPLE_DEC_TYPE_TS;
    if (p[0] != 0xff) return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
    if ((p[1] & 0xf6) == 0xf0 && ((p[2] >> 2) & 15) < 13) return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    // MPEG audio sync, valid MPEG version, Layer III, bitrate and sample rate.
    if ((p[1] & 0xe6) == 0xe2 && (p[1] & 0x18) != 0x08 &&
        (p[2] & 0xf0) != 0xf0 && (p[2] & 0x0c) != 0x0c) return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
}
}
struct RadioSource::Hls {
    radio_hls::Playlist list;
    char url[radio_hls::kUrl]{};
    char line[1024]{};
    size_t index{};
    uint64_t next{};
    int64_t advanced_at{};
};
RadioSource::~RadioSource() {
    close_http();
    if (hls_ && workspace_) hls_->~Hls();
    else delete hls_;
}
void RadioSource::close_http() {
    if (client_) { esp_http_client_close(client_); esp_http_client_cleanup(client_); client_ = nullptr; }
}
esp_err_t RadioSource::event(esp_http_client_event_t *event) {
    if (event->event_id != HTTP_EVENT_ON_HEADER || !event->user_data || !event->header_key || !event->header_value) return ESP_OK;
    auto &self = *static_cast<RadioSource *>(event->user_data);
    if (!strcasecmp(event->header_key, "Content-Type")) std::snprintf(self.mime_, sizeof(self.mime_), "%s", event->header_value);
    if (!strcasecmp(event->header_key, "Content-Length")) self.content_length_ = std::strtoul(event->header_value, nullptr, 10);
    if (!strcasecmp(event->header_key, "icy-metaint")) {
        const unsigned long n = std::strtoul(event->header_value, nullptr, 10);
        if (n <= 16 * 1024 * 1024) self.icy_interval_ = n;
    }
    return ESP_OK;
}
bool RadioSource::request(const char *url) {
    close_http();
    if (cancelled() || (!radio_hls::starts(url, "http://") && !radio_hls::starts(url, "https://"))) return false;
    esp_http_client_config_t cfg{};
    cfg.url = url; cfg.timeout_ms = 6000; /* phone hotspot / 4G first byte */ cfg.buffer_size = 1024; cfg.buffer_size_tx = tx_bytes_;
    cfg.user_agent = agent_;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = event; cfg.user_data = this; cfg.keep_alive_enable = true;
    client_ = esp_http_client_init(&cfg);
    if (!client_) { oom_ = true; return false; }
    esp_http_client_set_header(client_, "Accept-Encoding", "identity");
    esp_http_client_set_header(client_, "Icy-MetaData", "0");
    if (referer_) esp_http_client_set_header(client_, "Referer", referer_);
    if (range_start_) {
        char range[32];
        std::snprintf(range, sizeof(range), "bytes=%lu-", static_cast<unsigned long>(range_start_));
        esp_http_client_set_header(client_, "Range", range);
    }
    for (unsigned redirects = 0; redirects <= 4 && !cancelled(); ++redirects) {
        mime_[0] = 0; icy_interval_ = 0; content_length_ = 0;
        if (esp_http_client_open(client_, 0) != ESP_OK || esp_http_client_fetch_headers(client_) < 0) return false;
        const int status = esp_http_client_get_status_code(client_);
        status_ = status;
        if (status >= 200 && status < 300) return true;
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
            ESP_LOGW(kTag, "HTTP status %d", status); return false;
        }
        if (esp_http_client_set_redirection(client_) != ESP_OK) return false;
        esp_http_client_close(client_);
    }
    return false;
}
bool RadioSource::playlist(bool initial, bool already_open) {
    for (unsigned depth = 0; depth < 3 && !cancelled(); ++depth) {
        if (!(depth == 0 && already_open) && !request(hls_->url)) return false;
        if (esp_http_client_get_url(client_, hls_->url, sizeof(hls_->url)) != ESP_OK) return false;
        hls_->list.reset(hls_->next, initial);
        size_t used = 0, total = 0;
        uint8_t chunk[256];
        bool done = false;
        const int64_t deadline = esp_timer_get_time() + 10000000;
        while (!cancelled() && esp_timer_get_time() < deadline) {
            const int n = read_http(chunk, sizeof(chunk));
            if (n < 0) return false;
            if (!n) { done = esp_http_client_is_complete_data_received(client_); break; }
            total += n;
            if (total > 48 * 1024) return false;
            for (int i = 0; i < n; ++i) {
                if (chunk[i] == '\n') {
                    hls_->line[used] = 0; hls_->list.line(hls_->line, hls_->url); used = 0;
                    if (hls_->list.failed) break;
                } else {
                    if (!chunk[i] || used + 1 >= sizeof(hls_->line)) return false;
                    hls_->line[used++] = char(chunk[i]);
                }
            }
            if (hls_->list.failed) break;
        }
        if (used) { hls_->line[used] = 0; hls_->list.line(hls_->line, hls_->url); }
        close_http();
        if (!done || !hls_->list.complete()) {
            ESP_LOGW(kTag, "Unsupported, incomplete or oversized HLS playlist"); return false;
        }
        if (hls_->list.master) {
            std::snprintf(hls_->url, sizeof(hls_->url), "%s", hls_->list.variant);
            continue;
        }
        hls_->index = initial && !hls_->list.ended && hls_->list.count > 3 ? hls_->list.count - 3 : 0;
        return true;
    }
    return false;
}
bool RadioSource::next_segment() {
    while (!cancelled()) {
        if (hls_->index < hls_->list.count) {
            const auto &segment = hls_->list.segments[hls_->index++];
            // A discontinuity needs a fresh demux/decoder, never concatenate
            // unrelated timestamp/configuration epochs into a live decoder.
            if (hls_->next && (segment.discontinuity || segment.sequence != hls_->next)) {
                ESP_LOGW(kTag, "HLS discontinuity/window gap: reconnecting decoder"); return false;
            }
            if (!request(segment.url)) return false;
            hls_->next = segment.sequence + 1;
            hls_->advanced_at = esp_timer_get_time();
            return true;
        }
        if (hls_->list.ended) { finished_ = true; return false; }
        if (esp_timer_get_time() - hls_->advanced_at > 90000000) return false;
        if (!playlist(false)) return false;
        // Refresh immediately when the queue drains. Only wait if the live
        // server has not published the next segment yet.
        if (!hls_->list.count && !hls_->list.ended) {
            for (unsigned i = 0; i < hls_->list.target * 5 && !cancelled(); ++i) vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    return false;
}
bool RadioSource::open(const char *url, uint32_t offset) {
    return open_impl(url, offset, false, ESP_AUDIO_SIMPLE_DEC_TYPE_NONE);
}
bool RadioSource::open_music(const char *url, uint32_t offset, esp_audio_simple_dec_type_t previous_type) {
    return open_impl(url, offset, true, previous_type);
}
uint32_t RadioSource::id3_payload_offset() const {
    if (skipped_id3_) return skipped_id3_;
    const auto *p = prefix_;
    if (prefix_size_ < 10 || std::memcmp(p, "ID3", 3) || p[3] < 2 || p[3] > 4) return 0;
    if ((p[6] | p[7] | p[8] | p[9]) & 0x80) return 0;
    const uint32_t size = (uint32_t(p[6]) << 21) | (uint32_t(p[7]) << 14) |
                          (uint32_t(p[8]) << 7) | p[9];
    return 10 + size + (p[3] == 4 && (p[5] & 0x10) ? 10 : 0);
}
bool RadioSource::read_prefix() {
    while (prefix_size_ < sizeof(prefix_) && !cancelled()) {
        const int n = esp_http_client_read(client_, reinterpret_cast<char *>(prefix_ + prefix_size_), sizeof(prefix_) - prefix_size_);
        if (n <= 0) break;
        prefix_size_ += n;
    }
    return prefix_size_ >= 4;
}
bool RadioSource::skip_id3(uint32_t size) {
    if (content_length_ && uint64_t(size) + 4 > content_length_) return false;
    if (prefix_size_ < sizeof(id3_head_)) return false;
    std::memcpy(id3_head_, prefix_, sizeof(id3_head_));
    const size_t buffered = std::min<size_t>(size, prefix_size_);
    prefix_size_ -= buffered;
    std::memmove(prefix_, prefix_ + buffered, prefix_size_);
    uint32_t remaining = size - buffered;
    while (remaining && !cancelled()) {
        const size_t chunk = std::min<size_t>(remaining, sizeof(prefix_));
        const int n = esp_http_client_read(client_, reinterpret_cast<char *>(prefix_), chunk);
        if (n <= 0) return false;
        remaining -= n;
    }
    if (remaining) return false;
    skipped_id3_ = size;
    return read_prefix();
}
bool RadioSource::open_impl(const char *url, uint32_t offset, bool music, esp_audio_simple_dec_type_t previous_type) {
    range_start_ = offset;
    if (!request(url)) return false;
    auto detected = ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
    bool is_playlist = std::strstr(url, ".m3u8") || strcasestr(mime_, "mpegurl");
    if (music) {
        if (!read_prefix()) return false;
        if (offset && status_ == 206) {
            detected = previous_type;
        } else {
            size_t skip = id3_payload_offset();
            // Cover art in ID3 can be much larger than the probe. Stream past
            // it once while retaining original byte positions for HTTP Range.
            if (skip && skip + 4 > prefix_size_) {
                if (!skip_id3(skip)) return false;
                skip = 0;
            }
            detected = music_header(prefix_ + skip, prefix_size_ - skip);
            if (prefix_size_ >= 7 && !std::memcmp(prefix_, "#EXTM3U", 7)) is_playlist = true;
        }
    }
    if (is_playlist && detected == ESP_AUDIO_SIMPLE_DEC_TYPE_NONE) {
        static_assert(sizeof(Hls) <= kHlsWorkspaceBytes);
        if (workspace_) {
            if (workspace_bytes_ < sizeof(Hls) || reinterpret_cast<uintptr_t>(workspace_) % alignof(Hls)) return false;
            hls_ = new (workspace_) Hls;
        } else hls_ = new (std::nothrow) Hls;
        if (!hls_) { oom_ = true; return false; }
        if (esp_http_client_get_url(client_, hls_->url, sizeof(hls_->url)) != ESP_OK) return false;
        if (!playlist(true, true) || !next_segment()) return false;
        prefix_size_ = prefix_pos_ = 0;
    }
    if ((!music || hls_) && !read_prefix()) return false;
    if (detected != ESP_AUDIO_SIMPLE_DEC_TYPE_NONE) type_ = detected;
    else if (prefix_size_ >= 377 && prefix_[0] == 0x47 && prefix_[188] == 0x47 && prefix_[376] == 0x47) type_ = ESP_AUDIO_SIMPLE_DEC_TYPE_TS;
    else if ((prefix_[0] == 0xff && (prefix_[1] & 0xf6) == 0xf0) || strcasestr(mime_, "aac")) type_ = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    else if (prefix_[0] == 0xff || std::memcmp(prefix_, "ID3", 3) == 0) {
        // Packed AAC can begin with ID3. HLS defaults to AAC in that case;
        // direct MP3 streams keep their existing ID3 path.
        type_ = hls_ && prefix_[0] == 'I' ? ESP_AUDIO_SIMPLE_DEC_TYPE_AAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    } else if (!hls_ && strcasestr(mime_, "audio/mpeg")) {
        // Icecast can attach mid-frame. Let the MP3 parser find the next sync
        // rather than rejecting a working stream because byte zero is payload.
        type_ = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    } else { ESP_LOGW(kTag, "Unsupported media bytes (%s)", mime_); return false; }
    ESP_LOGI(kTag, "Source transport=%s decoder=%d", hls_ ? "HLS" : "direct", int(type_));
    return true;
}
int RadioSource::read_http(uint8_t *data, size_t size) {
    if (prefix_pos_ < prefix_size_) {
        const size_t n = std::min(size, prefix_size_ - prefix_pos_);
        std::memcpy(data, prefix_ + prefix_pos_, n); prefix_pos_ += n; return int(n);
    }
    return esp_http_client_read(client_, reinterpret_cast<char *>(data), size);
}
int RadioSource::read(uint8_t *data, size_t size) {
    while (!cancelled()) {
        const int n = read_http(data, size);
        if (n != 0) return n;
        if (!esp_http_client_is_complete_data_received(client_)) return -1;
        if (!hls_) { finished_ = true; return 0; }
        if (!next_segment()) return finished_ ? 0 : -1;
    }
    return -1;
}
