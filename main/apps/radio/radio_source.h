#pragma once
#include "esp_http_client.h"
#include "simple_dec/esp_audio_simple_dec.h"
#include <cstddef>
#include <cstdint>

// All HTTP ownership remains in one session; the reader is joined before close.
class RadioSource {
public:
    using Cancelled = bool (*)(void *);
    static constexpr size_t kHlsWorkspaceBytes = 6000;
    RadioSource(Cancelled cancelled, void *context, void *workspace = nullptr, size_t workspace_bytes = 0)
        : cancelled_(cancelled), context_(context), workspace_(workspace), workspace_bytes_(workspace_bytes) {}
    ~RadioSource();
    // Optional client identity and request buffer for long signed URLs (the
    // NetEase CDN); call before open(). Radio keeps the 512 B default.
    void set_client(const char *agent, const char *referer, int tx_bytes) {
        agent_ = agent; referer_ = referer; tx_bytes_ = tx_bytes;
    }
    // offset > 0 asks for "Range: bytes=offset-"; check status() for 206.
    bool open(const char *url, uint32_t offset = 0);
    // A music file can be mislabeled by the CDN. A ranged response can start
    // inside a frame, so its decoder comes from the same track's first open.
    bool open_music(const char *url, uint32_t offset = 0,
                    esp_audio_simple_dec_type_t previous_type = ESP_AUDIO_SIMPLE_DEC_TYPE_NONE);
    int read(uint8_t *data, size_t size);
    bool complete() const { return finished_; }
    bool oom() const { return oom_; }
    uint32_t icy_interval() const { return icy_interval_; }
    esp_audio_simple_dec_type_t type() const { return type_; }
    const char *content_type() const { return mime_; }
    // Original response prefix for diagnostics, including a skipped ID3 tag.
    const uint8_t *prefix_data() const { return skipped_id3_ ? id3_head_ : prefix_; }
    size_t prefix_size() const { return skipped_id3_ ? sizeof(id3_head_) : prefix_size_; }
    uint32_t id3_payload_offset() const;
    // read() starts this many bytes into the body if a large ID3 tag was skipped.
    uint32_t skipped_id3_bytes() const { return skipped_id3_; }
    // Body length of the final response (after redirects); 0 when unknown.
    uint32_t content_length() const { return content_length_; }
    int status() const { return status_; }
private:
    struct Hls;
    Hls *hls_{};
    esp_http_client_handle_t client_{};
    Cancelled cancelled_;
    void *context_;
    void *workspace_{};
    size_t workspace_bytes_{};
    bool finished_{}, oom_{};
    uint32_t icy_interval_{};
    uint32_t range_start_{};
    const char *agent_ = "AI-Passport-Radio/0.2.0-rc.54";
    const char *referer_ = nullptr;
    int tx_bytes_ = 512;
    uint32_t content_length_{};
    int status_{};
    char mime_[80]{};
    uint8_t prefix_[564]{};
    size_t prefix_size_{}, prefix_pos_{};
    uint32_t skipped_id3_{};
    uint8_t id3_head_[16]{};
    esp_audio_simple_dec_type_t type_{ESP_AUDIO_SIMPLE_DEC_TYPE_MP3};
    bool cancelled() const { return cancelled_(context_); }
    static esp_err_t event(esp_http_client_event_t *event);
    bool request(const char *url);
    bool open_impl(const char *url, uint32_t offset, bool music, esp_audio_simple_dec_type_t previous_type);
    bool read_prefix();
    bool skip_id3(uint32_t size);
    int read_http(uint8_t *data, size_t size);
    void close_http();
    bool playlist(bool initial, bool already_open = false);
    bool next_segment();
};
