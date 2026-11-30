#include "apps/netease/netease_player.h"

#include "apps/netease/netease_api.h"
#include "apps/netease/foxenflac/foxen-flac.h"
#include "speaker_dsp.h"

#include "apps/radio/radio_source.h"
#include "apps/radio/radio_stream_buffer.h"
#include "audio_workspace.h"
#include "bsp_audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/esp_clk.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "decoder/esp_audio_dec_default.h"
#include "simple_dec/esp_audio_simple_dec.h"
#include "simple_dec/esp_audio_simple_dec_default.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace netease {

namespace {

constexpr char kTag[] = "netease_player";
constexpr size_t kProbeBytes = 16;

// Same realtime layout as Radio: [music task stack | input | PCM out | reader stack].
constexpr std::size_t kMusicStackBytes = 7168;
constexpr std::size_t kInputSize = 1024;
constexpr std::size_t kOutputSize = 8192;
constexpr std::size_t kReaderStackBytes = 6144;
static_assert(kMusicStackBytes + kInputSize + kOutputSize + kReaderStackBytes <= audio_workspace::kRealtimeBytes);
static_assert(sizeof(StaticTask_t) <= sizeof(PlayerTasks::reader_tcb));

std::atomic<uint32_t> s_elapsed_ms{0};
std::atomic<bool> s_buffering{false};
bool s_registered = false;
std::atomic<uint8_t> s_levels[kMeterBars]{};
void clear_levels() { for (auto &level : s_levels) level.store(0, std::memory_order_relaxed); }

struct Reader {
    radio_stream::Buffer buffer;
    RadioSource &source;
    const bool flac;
    std::atomic<bool> stop{false}, finished{false};
    std::atomic<uint32_t> reads{0};
    Reader(uint8_t *storage, std::size_t capacity, uint8_t *extra, RadioSource &http, bool is_flac)
        : buffer(storage, capacity, extra), source(http), flac(is_flac) {}
};

// FLAC uses one 32-bit prediction buffer per channel, then returns PCM in
// small slices. A 4608-sample stereo frame needs two separate 18 KiB blocks.
// The control state and output reuse the usual 8 KiB decoder scratch area.
class FlacDecoder {
public:
    ~FlacDecoder() {
        if (owns_output_) bsp_audio_deinit();
        for (auto *plane : planes_) std::free(plane);
    }

    esp_err_t open_output() {
        // The TX ring size is fixed at channel creation. Reserve the real
        // format's DMA buffers before borrowing heap for optional read-ahead.
        bsp_audio_deinit();
        esp_err_t err = bsp_audio_init_flac_playback();
        owns_output_ = err == ESP_OK;
        return owns_output_ ? bsp_audio_set_format(rate, 16, 1) : err;
    }

    esp_audio_err_t open(const uint8_t (&header)[42], uint8_t *scratch, bool resume) {
        if (std::memcmp(header, "fLaC", 4) || (header[4] & 0x7f) ||
            header[5] || header[6] || header[7] != 34) return ESP_AUDIO_ERR_FAIL;
        const uint16_t block = (uint16_t(header[10]) << 8) | header[11];
        rate = (uint32_t(header[18]) << 12) | (uint32_t(header[19]) << 4) | (header[20] >> 4);
        channels = 1 + ((header[20] >> 1) & 7);
        const unsigned bits = 1 + ((header[20] & 1) << 4) + (header[21] >> 4);
        total_samples = uint64_t(header[21] & 15) << 32 | uint32_t(header[22]) << 24 |
                        uint32_t(header[23]) << 16 | uint32_t(header[24]) << 8 | header[25];
        if (block < 16 || rate < 8000 || rate > 48000 || channels > 2 || bits < 4 || bits > 24)
            return ESP_AUDIO_ERR_NOT_SUPPORT;
        ESP_LOGI(kTag, "FLAC %" PRIu32 "Hz/%ubit/%uch block=%u", rate, bits, channels, block);
        for (unsigned i = 0; i < channels; ++i) {
            planes_[i] = std::malloc(size_t(block) * sizeof(int32_t) + 15);
            if (!planes_[i]) return ESP_AUDIO_ERR_MEM_LACK;
        }
        if (fx_flac_size(1, channels) > kControlBytes) return ESP_AUDIO_ERR_FAIL;
        handle_ = passport_flac_init_split(scratch + kOutputSize - kControlBytes, block, channels, planes_);
        if (!handle_) return ESP_AUDIO_ERR_FAIL;
        // A Range starts on an audio frame, so STREAMINFO is its last metadata block.
        uint8_t seed[sizeof(header)];
        std::memcpy(seed, header, sizeof(seed));
        if (resume) seed[4] |= 0x80;
        uint32_t size = sizeof(seed);
        state_ = fx_flac_process(handle_, seed, &size, nullptr, nullptr);
        return state_ != FLAC_ERR && size == sizeof(header) ? ESP_AUDIO_ERR_OK : ESP_AUDIO_ERR_FAIL;
    }

    esp_audio_err_t process(esp_audio_simple_dec_raw_t &raw, esp_audio_simple_dec_out_t &frame) {
        raw.consumed = raw.len;
        uint32_t count = (kOutputSize - kControlBytes) / sizeof(int32_t);
        auto *samples = reinterpret_cast<int32_t *>(frame.buffer);
        state_ = fx_flac_process(handle_, raw.buffer, &raw.consumed, samples, &count);
        if (state_ == FLAC_ERR) return ESP_AUDIO_ERR_FAIL;
        // libfoxenflac left-aligns its 4–24 bit samples in a signed 32-bit word.
        for (uint32_t i = 0; i < count; ++i) {
            const int16_t sample = static_cast<int16_t>(samples[i] >> 16);
            std::memcpy(frame.buffer + i * sizeof(sample), &sample, sizeof(sample));
        }
        frame.decoded_size = count * sizeof(int16_t);
        return ESP_AUDIO_ERR_OK;
    }

    bool draining() const { return state_ == FLAC_DECODED_FRAME; }
    bool frame_done() const { return state_ == FLAC_END_OF_FRAME; }
    uint32_t unread() const { return passport_flac_unread_bytes(handle_); }
    uint64_t total_samples{};
    uint32_t rate{};
    uint8_t channels{};
private:
    static constexpr uint32_t kControlBytes = 1024;
    void *planes_[2]{};
    fx_flac_t *handle_{};
    fx_flac_state_t state_{FLAC_INIT};
    bool owns_output_{};
};

int64_t flac_dma_us(uint32_t rate) {
    constexpr unsigned frames = BSP_AUDIO_FLAC_DMA_DESCRIPTORS * BSP_AUDIO_FLAC_DMA_FRAMES;
    return (int64_t(frames) * 1000000 + rate - 1) / rate;
}

// Keep empty-input waits and missed output deadlines observable beyond startup.
// Combine nearby events so logging does not itself interrupt the audio stream.
struct FlacStalls {
    FlacStalls(uint64_t song, uint32_t rate) : song_id(song), dma_us(rate ? flac_dma_us(rate) : 0) {}

    void refill(int64_t wait_us) {
        input_wait_us += wait_us;
        ++input_waits;
    }

    void wrote(uint32_t position_ms, int64_t gap_us, int64_t decode_us, int64_t now_us) {
        if (events && now_us >= report_at) flush();
        if (!input_waits && gap_us <= dma_us) return;

        if (!events) {
            first_ms = position_ms;
            report_at = now_us + 1000000;
        }
        if (!events || gap_us > peak_gap_us) {
            peak_ms = position_ms;
            peak_gap_us = gap_us;
            peak_wait_us = input_wait_us;
            peak_decode_us = decode_us;
        }
        last_ms = position_ms;
        ++events;
        wait_us_total += input_wait_us;
        waits += input_waits;
        input_wait_us = 0;
        input_waits = 0;
    }

    void flush() {
        if (!events) return;
        ESP_LOGI(kTag, "FLAC stall song=%" PRIu64 " from_ms=%" PRIu32 " to_ms=%" PRIu32
                 " events=%u peak_ms=%" PRIu32 " gap_ms=%u gap_refill_ms=%u gap_decode_ms=%u "
                 "refills=%u refill_ms=%u dma_ms=%u",
                 song_id, first_ms, last_ms, events, peak_ms, unsigned(peak_gap_us / 1000),
                 unsigned(peak_wait_us / 1000), unsigned(peak_decode_us / 1000),
                 waits, unsigned(wait_us_total / 1000), unsigned(dma_us / 1000));
        events = waits = 0;
        wait_us_total = 0;
    }

    // Lost connections and an interrupted HTTP wait may never produce another
    // write. Capture those waits without treating normal EOF as a dropout.
    void finish_input(uint32_t position_ms, int64_t open_wait_us, bool interrupted) {
        if (!input_waits && !open_wait_us) return;
        ESP_LOGI(kTag, "FLAC input ended song=%" PRIu64 " at_ms=%" PRIu32
                 " refill_ms=%u refills=%u open_wait_ms=%u interrupted=%d",
                 song_id, position_ms, unsigned((input_wait_us + open_wait_us) / 1000),
                 input_waits + unsigned(open_wait_us > 0), unsigned(open_wait_us / 1000), int(interrupted));
    }

    const uint64_t song_id;
    const int64_t dma_us;
    int64_t report_at{}, input_wait_us{}, peak_gap_us{}, peak_wait_us{}, peak_decode_us{}, wait_us_total{};
    uint32_t first_ms{}, last_ms{}, peak_ms{};
    unsigned input_waits{}, events{}, waits{};
};

// Each FLAC frame is decoded in one burst before its PCM can reach I2S.
// Measure three steady-state windows after the first complete frame.
struct FlacTiming {
    unsigned reports{};
    int64_t window_start{}, last_write{}, network_start{}, net_us{}, decode_us{}, write_us{};
    int64_t frame_decode{}, max_frame_decode{}, max_supply_gap{};
    int64_t max_refill{};
    uint64_t window_samples{};
    uint32_t previous_bytes{}, previous_reads{};
    size_t min_fifo{SIZE_MAX};
    unsigned refills{};

    bool active() const { return reports < 3; }

    void frame_done(uint64_t samples, uint32_t rate, const Reader &reader) {
        if (!active()) return;
        max_frame_decode = std::max(max_frame_decode, frame_decode);
        frame_decode = 0;
        const int64_t now = esp_timer_get_time();
        if (window_start && now - window_start < 2000000) return;
        const uint32_t bytes = reader.buffer.total_written();
        const uint32_t reads = reader.reads.load(std::memory_order_relaxed);
        if (window_start) {
            ESP_LOGI(kTag, "FLAC timing wall_ms=%u audio_ms=%u decode_ms=%u max_frame_decode_ms=%u "
                     "write_ms=%u max_supply_gap_ms=%u refill_ms=%u refills=%u max_refill_ms=%u "
                     "rx_bytes=%u reads=%u min_fifo=%u",
                     unsigned((now - window_start) / 1000),
                     unsigned((samples - window_samples) * 1000 / rate),
                     unsigned(decode_us / 1000), unsigned(max_frame_decode / 1000),
                     unsigned(write_us / 1000), unsigned(max_supply_gap / 1000),
                     unsigned(net_us / 1000), refills, unsigned(max_refill / 1000),
                     unsigned(bytes - previous_bytes), unsigned(reads - previous_reads), unsigned(min_fifo));
            ++reports;
        }
        window_start = now;
        window_samples = samples;
        previous_bytes = bytes;
        previous_reads = reads;
        min_fifo = reader.buffer.capacity();
        max_refill = 0;
        net_us = decode_us = write_us = max_frame_decode = max_supply_gap = 0;
        refills = 0;
    }

    void drain(uint32_t rate) const {
        if (!last_write) return;
        const int64_t left_us = flac_dma_us(rate) - (esp_timer_get_time() - last_write);
        if (left_us > 0) vTaskDelay(pdMS_TO_TICKS((left_us + 999) / 1000) + 1);
    }
};

bool read_exact(RadioSource &source, uint8_t *data, size_t size, bool (*interrupted)()) {
    unsigned empty = 0;
    while (size && !interrupted()) {
        int n = source.read(data, size);
        if (n < 0 || (!n && (source.complete() || ++empty > 3))) return false;
        if (!n) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        data += n;
        size -= n;
        empty = 0;
    }
    return size == 0;
}

void reader_task(void *arg) {
    auto &reader = *static_cast<Reader *>(arg);
    unsigned empty_reads = 0;
    while (!reader.stop.load(std::memory_order_acquire)) {
        std::size_t room = 0;
        uint8_t *target = reader.buffer.write_data(room);
        if (!room) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
        // Publish the first bytes of each network burst promptly when the
        // decoder is hungry. Amortize HTTP reads while there is queued audio.
        const size_t read_size = reader.flac && reader.buffer.available() >= 4096 ? 4096 : kInputSize;
        const int received = reader.source.read(target, std::min(room, read_size));
        if (received < 0) break;
        if (!received) {
            if (reader.source.complete() || ++empty_reads > 3) break;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        empty_reads = 0;
        if (reader.flac) reader.reads.fetch_add(1, std::memory_order_relaxed);
        reader.buffer.commit(received);
    }
    reader.finished.store(true, std::memory_order_release);
    vTaskSuspend(nullptr);
}

std::size_t downmix_to_mono(uint8_t *pcm, std::size_t bytes, uint8_t channels) {
    if (channels <= 1) return bytes & ~static_cast<std::size_t>(1);
    auto *samples = reinterpret_cast<int16_t *>(pcm);
    const std::size_t frames = bytes / (sizeof(int16_t) * channels);
    for (std::size_t f = 0; f < frames; ++f) {
        int32_t mixed = 0;
        for (uint8_t c = 0; c < channels; ++c) mixed += samples[f * channels + c];
        samples[f] = static_cast<int16_t>(mixed / channels);
    }
    return frames * sizeof(int16_t);
}

}  // namespace

bool player_init() {
    if (bsp_audio_init_playback() != ESP_OK) return false;
    if (esp_audio_dec_register_default() != ESP_AUDIO_ERR_OK) { bsp_audio_deinit(); return false; }
    if (esp_audio_simple_dec_register_default() != ESP_AUDIO_ERR_OK) {
        esp_audio_dec_unregister_default();
        bsp_audio_deinit();
        return false;
    }
    s_registered = true;
    bsp_audio_set_volume(100);
    return true;
}

void player_deinit() {
    if (s_registered) {
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
        s_registered = false;
    }
    bsp_audio_deinit();
}

void player_reset_status() {
    s_elapsed_ms.store(0, std::memory_order_relaxed);
    s_buffering.store(true, std::memory_order_relaxed);
    clear_levels();
}

uint32_t player_elapsed_ms() { return s_elapsed_ms.load(std::memory_order_relaxed); }
void player_audio_levels(uint8_t (&levels)[kMeterBars]) {
    for (size_t i = 0; i < kMeterBars; ++i) levels[i] = s_levels[i].load(std::memory_order_relaxed);
}
bool player_buffering() { return s_buffering.load(std::memory_order_relaxed); }

PlayOutcome play(const PlayRequest &req, PlayerTasks &tasks) {
    clear_levels();
    PlayOutcome out{PlayEnd::Failed, req.offset, req.total_bytes, false};
    const auto base_ms = [&](uint32_t offset, uint32_t total) -> uint32_t {
        return total && req.duration_ms ? static_cast<uint32_t>(uint64_t(req.duration_ms) * offset / total) : 0;
    };
    s_elapsed_ms.store(base_ms(req.offset, req.total_bytes), std::memory_order_relaxed);
    s_buffering.store(true, std::memory_order_relaxed);

    struct Cancel { std::atomic<bool> stop{false}; bool (*interrupted)(); } cancel;
    cancel.interrupted = req.interrupted;
    RadioSource source([](void *c) {
        auto &cancel = *static_cast<Cancel *>(c);
        return cancel.stop.load(std::memory_order_acquire) || cancel.interrupted();
    }, &cancel);
    // Logged-in CDN URLs carry a long signature: a 512 B request buffer truncated it (403).
    source.set_client(browser_agent(), "https://music.163.com/", 2048);

    if (!req.offset || tasks.song_id != req.song_id) {
        tasks.song_id = req.song_id;
        tasks.decoder_type = ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
        tasks.flac_samples = 0;
    }
    const bool source_open = source.open_music(req.url, req.offset,
        static_cast<esp_audio_simple_dec_type_t>(tasks.decoder_type));
    const uint32_t offset = source.status() == 206 ? req.offset : 0;
    const size_t prefix_bytes = std::min(source.prefix_size(), kProbeBytes);
    ESP_LOGI(kTag, "Media song=%" PRIu64 " HTTP=%d offset=%" PRIu32 " Content-Type=%s prefix_bytes=%u",
             req.song_id, source.status(), offset, *source.content_type() ? source.content_type() : "(missing)",
             static_cast<unsigned>(prefix_bytes));
    if (prefix_bytes) ESP_LOG_BUFFER_HEX_LEVEL(kTag, source.prefix_data(), prefix_bytes, ESP_LOG_INFO);
    if (!source_open) {
        const int status = source.status();
        out.end = req.interrupted() ? PlayEnd::Interrupted
                  : source.oom() ? PlayEnd::NoMemory
                  : (status == 403 || status == 404 || status == 410 || status == 416) ? PlayEnd::Expired
                  : PlayEnd::NetworkLost;
        if (out.end != PlayEnd::Interrupted)
            ESP_LOGW(kTag, "Open failed: status=%d end=%d", status, int(out.end));
        s_buffering.store(false, std::memory_order_relaxed);
        return out;
    }
    // A server that ignores Range restarts the file from byte 0.
    if (source.content_length()) out.total_bytes = offset + source.content_length();
    out.position = offset;

    const bool is_flac = source.type() == ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    tasks.decoder_type = source.type();
    uint8_t *input = audio_workspace::storage + kMusicStackBytes;
    uint8_t *output = input + kInputSize;
    uint32_t header_bytes = source.skipped_id3_bytes();
    FlacDecoder flac;
    esp_audio_simple_dec_cfg_t cfg{source.type(), nullptr, 0, false};
    esp_audio_simple_dec_handle_t decoder = nullptr;
    esp_audio_err_t opened;
    if (is_flac) {
        if (!offset) {
            tasks.flac_samples = 0;
            const uint32_t tag_bytes = source.id3_payload_offset();
            while (header_bytes < tag_bytes) {
                const size_t n = std::min<size_t>(tag_bytes - header_bytes, kInputSize);
                if (!read_exact(source, input, n, req.interrupted)) break;
                header_bytes += n;
            }
            if (header_bytes != tag_bytes ||
                !read_exact(source, tasks.flac_header, sizeof(tasks.flac_header), req.interrupted)) {
                out.end = req.interrupted() ? PlayEnd::Interrupted :
                          source.complete() ? PlayEnd::Failed : PlayEnd::NetworkLost;
                s_buffering.store(false, std::memory_order_relaxed);
                return out;
            }
            if (tag_bytes) {
                ESP_LOGI(kTag, "Media after ID3 offset=%" PRIu32, tag_bytes);
                ESP_LOG_BUFFER_HEX_LEVEL(kTag, tasks.flac_header, kProbeBytes, ESP_LOG_INFO);
            }
            header_bytes += sizeof(tasks.flac_header);
        }
        opened = flac.open(tasks.flac_header, output, offset != 0);
    } else {
        // A previous FLAC session released its dedicated TX channel. For
        // ordinary playback this is idempotent and keeps the usual small ring.
        const esp_err_t err = bsp_audio_init_playback();
        if (err != ESP_OK) {
            out.end = err == ESP_ERR_NO_MEM ? PlayEnd::NoMemory : PlayEnd::Failed;
            s_buffering.store(false, std::memory_order_relaxed);
            return out;
        }
        opened = esp_audio_simple_dec_open(&cfg, &decoder);
    }
    if (opened != ESP_AUDIO_ERR_OK) {
        out.end = opened == ESP_AUDIO_ERR_MEM_LACK ? PlayEnd::NoMemory : PlayEnd::Failed;
        ESP_LOGE(kTag, "Decoder open failed: %d free=%u largest=%u", opened, (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        s_buffering.store(false, std::memory_order_relaxed);
        return out;
    }

    const uint64_t start_samples = is_flac ? tasks.flac_samples : 0;
    const uint32_t start_ms = is_flac ? uint32_t(start_samples * 1000 / flac.rate) : base_ms(offset, out.total_bytes);
    s_elapsed_ms.store(start_ms, std::memory_order_relaxed);
    constexpr std::size_t segment_bytes = audio_workspace::music::kCompressedBytes;
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> extra(nullptr, heap_caps_free);
    if (is_flac) {
        const esp_err_t err = flac.open_output();
        if (err != ESP_OK) {
            ESP_LOGE(kTag, "FLAC TX init failed: %d", int(err));
            out.end = err == ESP_ERR_NO_MEM ? PlayEnd::NoMemory : PlayEnd::Failed;
            s_buffering.store(false, std::memory_order_relaxed);
            return out;
        }
        // Keep room for Wi-Fi/TCP packets and the UI after the decoder and
        // the actual DMA format have already secured their allocations.
        constexpr size_t network_reserve = 12 * 1024;
        if (esp_get_free_heap_size() >= segment_bytes + network_reserve)
            extra.reset(static_cast<uint8_t *>(heap_caps_malloc(segment_bytes, MALLOC_CAP_8BIT)));
    }
    Reader reader(audio_workspace::aux(), segment_bytes, extra.get(), source, is_flac);
    const size_t capacity = reader.buffer.capacity();
    // The single-core FLAC decoder can spend most of a frame runnable. Let
    // its bounded producer copy pending TCP data before the decoder needs it.
    TaskHandle_t reader_handle = xTaskCreateStatic(reader_task, "music_http", kReaderStackBytes, &reader, is_flac ? 7 : 5,
        reinterpret_cast<StackType_t *>(output + kOutputSize), reinterpret_cast<StaticTask_t *>(tasks.reader_tcb));
    if (!reader_handle) {
        if (decoder) esp_audio_simple_dec_close(decoder);
        s_buffering.store(false, std::memory_order_relaxed);
        return out;
    }

    bool format_ready = false, buffering = true, failed = false, no_memory = false;
    uint8_t channels = 1;
    uint32_t rate = 0;
    uint64_t samples = 0;
    uint32_t fed = header_bytes, meter_at = UINT32_MAX;
    uint32_t after_tag = !is_flac && !offset ? source.id3_payload_offset() : 0;
    uint8_t payload_prefix[kProbeBytes];
    size_t payload_bytes = 0;
    SpeakerDsp dsp;
    FlacTiming timing;
    FlacStalls stalls(req.song_id, flac.rate);
    int64_t decode_since_write = 0;
    int64_t flac_yield_at = 0;
    while (!req.interrupted()) {
        const bool finished = reader.finished.load(std::memory_order_acquire);
        const std::size_t available = reader.buffer.available();
        if (is_flac && format_ready && timing.active()) timing.min_fifo = std::min(timing.min_fifo, available);
        if (finished && !available) break;
        // FLAC can parse tags immediately; its startup reserve is filled at
        // the first audio frame. After a stall, continue on the next bytes.
        const std::size_t resume_at = is_flac ? 1 : capacity / 2;
        if (buffering && available < resume_at && !finished) {
            vTaskDelay(pdMS_TO_TICKS(is_flac ? 2 : 10));
            continue;
        }
        if (buffering) {
            if (!is_flac || format_ready) s_buffering.store(false, std::memory_order_relaxed);
            if (timing.network_start) {
                const int64_t wait = esp_timer_get_time() - timing.network_start;
                stalls.refill(wait);
                if (timing.active()) {
                    timing.net_us += wait;
                    timing.max_refill = std::max(timing.max_refill, wait);
                }
                timing.network_start = 0;
            }
        }
        buffering = false;
        const std::size_t received = reader.buffer.read(input, kInputSize);
        if (!received) {
            buffering = true;
            if (is_flac && format_ready) {
                timing.network_start = esp_timer_get_time();
                if (timing.active()) ++timing.refills;
            }
            clear_levels();
            s_buffering.store(true, std::memory_order_relaxed);
            continue;
        }
        if (after_tag) {
            const size_t skip = after_tag > fed ? after_tag - fed : 0;
            if (skip < received) {
                const size_t n = std::min(received - skip, kProbeBytes - payload_bytes);
                std::memcpy(payload_prefix + payload_bytes, input + skip, n);
                payload_bytes += n;
                if (payload_bytes == kProbeBytes) {
                    ESP_LOGI(kTag, "Media after ID3 offset=%" PRIu32, after_tag);
                    ESP_LOG_BUFFER_HEX_LEVEL(kTag, payload_prefix, payload_bytes, ESP_LOG_INFO);
                    after_tag = 0;
                }
            }
        }
        fed += received;
        const bool last = reader.finished.load(std::memory_order_acquire) && source.complete() &&
                          !reader.buffer.available();
        esp_audio_simple_dec_raw_t raw{input, static_cast<uint32_t>(received), last, 0,
                                       ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE};
        // Once a CRC-checked FLAC frame begins playing, finish its PCM slices
        // before publishing the resume offset. This also drains the last frame
        // when the reader delivered exactly the final compressed byte.
        while (flac.draining() || (raw.len > 0 && !req.interrupted())) {
            esp_audio_simple_dec_out_t frame{output, kOutputSize, 0, 0};
            const uint32_t before = raw.len;
            const bool measure = is_flac && timing.active();
            const int64_t decode_begin = is_flac ? esp_timer_get_time() : 0;
            const esp_audio_err_t result = is_flac ? flac.process(raw, frame) :
                esp_audio_simple_dec_process(decoder, &raw, &frame);
            if (is_flac) {
                const int64_t elapsed = esp_timer_get_time() - decode_begin;
                decode_since_write += elapsed;
                if (measure) {
                    timing.decode_us += elapsed;
                    timing.frame_decode += elapsed;
                }
            }
            if (result == ESP_AUDIO_ERR_MEM_LACK) { no_memory = true; break; }
            if (result != ESP_AUDIO_ERR_OK) {
                ESP_LOGW(kTag, "Decode error %d", result);
                failed = true;
                break;
            }
            if (raw.consumed > raw.len) raw.consumed = raw.len;
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (frame.decoded_size > 0) {
                if (!format_ready) {
                    esp_audio_simple_dec_info_t info{};
                    if (is_flac) {
                        info.channel = flac.channels;
                        info.sample_rate = flac.rate;
                        info.bits_per_sample = 16;
                        // Large cover art and tags have now been consumed.
                        // Everything queued beyond this first PCM is audio
                        // read-ahead; preserve it as the track starts.
                        while (reader.buffer.available() < capacity && !req.interrupted() &&
                               !reader.finished.load(std::memory_order_acquire))
                            vTaskDelay(pdMS_TO_TICKS(2));
                        if (req.interrupted()) break;
                    } else if (esp_audio_simple_dec_get_info(decoder, &info) != ESP_AUDIO_ERR_OK) continue;
                    channels = std::clamp<uint8_t>(info.channel, 1, 2);
                    rate = info.sample_rate;
                    if (info.bits_per_sample != 16 || rate < 8000 || rate > 48000 ||
                        (!is_flac && bsp_audio_set_format(rate, 16, 1) != ESP_OK)) {
                        ESP_LOGE(kTag, "Unsupported format %luHz/%ubit", (unsigned long)rate, info.bits_per_sample);
                        failed = true;
                        break;
                    }
                    bsp_audio_set_volume(100);
                    format_ready = true;
                    s_buffering.store(false, std::memory_order_relaxed);
                    if (is_flac) ESP_LOGI(kTag, "FLAC PCM ready, DMA=%ux%u cpu=%uMHz fifo=%u/%u free=%u largest=%u",
                                          BSP_AUDIO_FLAC_DMA_DESCRIPTORS, BSP_AUDIO_FLAC_DMA_FRAMES,
                                          unsigned(esp_clk_cpu_freq() / 1000000),
                                          unsigned(reader.buffer.available()), unsigned(capacity),
                                          (unsigned)esp_get_free_heap_size(),
                                          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
                }
                const std::size_t mono = downmix_to_mono(frame.buffer, frame.decoded_size, channels);
                // High-pass + limiter so loud masters do not clip at high volume.
                dsp.configure(rate, bsp_audio_get_master_volume());
                dsp.process(reinterpret_cast<int16_t *>(frame.buffer), mono / sizeof(int16_t));
                const uint32_t meter_tick = static_cast<uint32_t>(samples * 1000 / rate) / 50;
                if (meter_tick != meter_at) {
                    uint8_t levels[kMeterBars];
                    meter_levels(reinterpret_cast<int16_t *>(frame.buffer), mono / sizeof(int16_t), levels);
                    for (size_t i = 0; i < kMeterBars; ++i) s_levels[i].store(levels[i], std::memory_order_relaxed);
                    meter_at = meter_tick;
                }
                const int64_t write_begin = is_flac ? esp_timer_get_time() : 0;
                if (bsp_audio_write(frame.buffer, mono) == ESP_OK) {
                    if (is_flac) {
                        const int64_t now = esp_timer_get_time();
                        const int64_t gap = timing.last_write ? write_begin - timing.last_write : 0;
                        if (measure) {
                            timing.write_us += now - write_begin;
                            timing.max_supply_gap = std::max(timing.max_supply_gap, gap);
                        }
                        // UI time of the last submitted sample, including a resumed track's offset.
                        stalls.wrote(s_elapsed_ms.load(std::memory_order_relaxed), gap, decode_since_write, now);
                        decode_since_write = 0;
                        timing.last_write = now;
                    }
                    out.played = true;
                    samples += mono / sizeof(int16_t);
                    s_elapsed_ms.store(start_ms + static_cast<uint32_t>(samples * 1000 / rate), std::memory_order_relaxed);
                } else if (is_flac) {
                    failed = true;
                    break;
                }
            }
            if (is_flac && flac.frame_done()) {
                out.position = offset + fed - raw.len - flac.unread();
                tasks.flac_samples = start_samples + samples;
                timing.frame_done(samples, rate, reader);
            }
            if (raw.len == before && !frame.decoded_size) break;
        }
        if (failed || no_memory) break;
        if (is_flac) {
            // With both FIFOs full neither task necessarily blocks. Give the
            // UI and IDLE regular CPU time even on densely encoded passages.
            const int64_t now = esp_timer_get_time();
            if (now >= flac_yield_at) {
                vTaskDelay(pdMS_TO_TICKS(2) + 1);
                flac_yield_at = now + 50000;
            }
        }
    }
    clear_levels();
    const bool interrupted = req.interrupted();
    const bool complete = reader.finished.load(std::memory_order_acquire) && source.complete() &&
                          !reader.buffer.available();
    if (is_flac && out.played) {
        stalls.flush();
        if (!complete) {
            const int64_t wait = timing.network_start ? esp_timer_get_time() - timing.network_start : 0;
            stalls.finish_input(s_elapsed_ms.load(std::memory_order_relaxed), wait, interrupted);
        }
    }
    // Never close HTTP or reuse the FIFO/stack while a read is in flight.
    reader.stop.store(true, std::memory_order_release);
    cancel.stop.store(true, std::memory_order_release);
    while (!reader.finished.load(std::memory_order_acquire)) vTaskDelay(pdMS_TO_TICKS(10));
    vTaskDelete(reader_handle);
    if (decoder) esp_audio_simple_dec_close(decoder);
    if (is_flac && out.played) timing.drain(rate);

    if (!is_flac) out.position = offset + fed;
    if (is_flac && complete && !interrupted && !failed && !no_memory) {
        // A completed HTTP response can still contain a truncated FLAC. With
        // no sample count in STREAMINFO, require the last byte to end a frame.
        failed = !out.played || (flac.total_samples ? tasks.flac_samples != flac.total_samples
                                                    : out.position != offset + fed);
        if (failed) ESP_LOGW(kTag, "Incomplete FLAC samples=%" PRIu64 "/%" PRIu64,
                             tasks.flac_samples, flac.total_samples);
    }
    out.end = no_memory ? PlayEnd::NoMemory
              : failed ? PlayEnd::Failed
              : interrupted ? PlayEnd::Interrupted
              : complete ? PlayEnd::Finished
              : PlayEnd::NetworkLost;
    s_buffering.store(false, std::memory_order_relaxed);
    return out;
}

}  // namespace netease
