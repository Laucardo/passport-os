#include "http_fixture.h"
#include "apps/netease/netease_player.h"
#include "apps/netease/foxenflac/foxen-flac.h"
#include "bsp_audio.h"
#include "decoder/esp_audio_dec_default.h"
#include "esp_heap_caps.h"
#include "speaker_dsp.h"
// The stall accumulator is private to the player. Compile it in this test's
// translation unit so its clock inputs can be exercised deterministically.
#include "apps/netease/netease_player.cc"

#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <thread>

// Three FFmpeg-encoded stereo frames, each with 4608 samples per channel.
// Their left/right values are (-7500,3000), (10000,-1000) and (-4500,0).
static constexpr char kTrack[] =
    "\x66\x4c\x61\x43\x80\x00\x00\x22\x12\x00\x12\x00\x00\x00\x00\x00"
    "\x4a\x58\x0a\xc4\x42\xf0\x00\x00\x36\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    "\xff\xf8\x59\x18\x00\x6b\x01\x78\xad\x01\x21\x77\xde\xdc"
    "\xff\xf8\x59\x18\x01\x6c\x01\x12\x71\x01\x3f\x83\x2d\x86"
    "\xff\xf8\x59\x18\x02\x65\x01\x7b\x9b\x00\x00\x00\x8f\x94";
static_assert(sizeof(kTrack) == 42 + 3 * 14 + 1);

static std::vector<int16_t> played;
static unsigned mp3_opens = 0;
static uint32_t rate = 0;
enum class Profile { Off, Playback, Flac };
static Profile profile = Profile::Off, last_write_profile = Profile::Off;
static bool reject_flac_output = false, fixed_clock = true;
// A virtual speaker clock lets the regular play() path cover a resumed
// song and a supply gap after its three startup timing reports.
static bool clocked_output = false;
static int64_t speaker_us = 0;
static unsigned gap_countdown = 0;
static std::atomic<unsigned> drain_delay_ms{0};
static std::atomic<bool> interrupted{false};
static bool pause_after_write = false;
static size_t free_heap = 100000;
static bool reject_extra = false;
static unsigned extra_attempts = 0;
static void *extra_segment = nullptr;
static std::atomic<size_t> http_received{0};
static size_t largest_read = 0, first_write_at = 0;
static size_t cancel_at_offset = 0;

size_t esp_get_free_heap_size() { return free_heap; }
void *heap_caps_malloc(size_t bytes, int) {
    assert(bytes == 16 * 1024 && !extra_segment);
    ++extra_attempts;
    if (reject_extra) return nullptr;
    return extra_segment = std::malloc(bytes);
}
void heap_caps_free(void *mem) {
    if (!mem) return;
    assert(mem == extra_segment);
    std::free(mem);
    extra_segment = nullptr;
}
static void network_read(size_t offset, size_t requested) {
    largest_read = std::max(largest_read, requested);
    const auto previous = http_received.exchange(offset);
    // Fragmented chunks from the HTTP fixture arrive in bursts, like Wi-Fi.
    if (offset / 8192 != previous / 8192) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (cancel_at_offset && offset >= cancel_at_offset) interrupted.store(true);
}

int64_t esp_timer_get_time() {
    using namespace std::chrono;
    if (clocked_output) {
        if (gap_countdown && --gap_countdown == 0) speaker_us += 249000;
        return speaker_us;
    }
    if (fixed_clock) return 1234567;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
void vTaskDelay(unsigned ms) {
    if (ms > 20) drain_delay_ms.store(ms);
    std::this_thread::yield();
}

namespace netease {
const char *browser_agent() { return "test"; }
}

int esp_audio_simple_dec_open(esp_audio_simple_dec_cfg_t *cfg, void **decoder) {
    assert(cfg->type == ESP_AUDIO_SIMPLE_DEC_TYPE_MP3);
    *decoder = &mp3_opens;
    ++mp3_opens;
    return ESP_AUDIO_ERR_OK;
}
int esp_audio_simple_dec_get_info(void *, esp_audio_simple_dec_info_t *info) {
    *info = {44100, 16, 2, 0, 0};
    return ESP_AUDIO_ERR_OK;
}
int esp_audio_simple_dec_process(void *, esp_audio_simple_dec_raw_t *raw, esp_audio_simple_dec_out_t *frame) {
    raw->consumed = raw->len;
    memset(frame->buffer, 0, 8);
    frame->decoded_size = 8;
    return ESP_AUDIO_ERR_OK;
}
static int open_audio(Profile selected) {
    if (profile != Profile::Off && profile != selected) return -1;
    profile = selected;
    return ESP_OK;
}
int bsp_audio_init_playback() { return open_audio(Profile::Playback); }
int bsp_audio_init_flac_playback() { return reject_flac_output ? ESP_ERR_NO_MEM : open_audio(Profile::Flac); }
void bsp_audio_deinit() { profile = Profile::Off; }
void bsp_audio_set_volume(uint8_t) {}
uint8_t bsp_audio_get_master_volume() { return 80; }
int bsp_audio_set_format(uint32_t hz, uint8_t bits, uint8_t channels) {
    assert(profile != Profile::Off);
    assert(hz == 44100 && bits == 16 && channels == 1);
    rate = hz;
    return 0;
}
int bsp_audio_write(const void *data, size_t bytes) {
    assert(rate && bytes && !(bytes % sizeof(int16_t)));
    const auto *samples = static_cast<const int16_t *>(data);
    last_write_profile = profile;
    if (played.empty()) first_write_at = http_received.load();
    const size_t previous_samples = played.size();
    played.insert(played.end(), samples, samples + bytes / sizeof(int16_t));
    if (clocked_output) {
        // The first timestamp following a write marks its completion. Inject
        // the gap after that timestamp, before the next PCM reaches I2S.
        speaker_us += (played.size() - previous_samples) * 1000000ULL / rate;
        if (previous_samples < 7 * rate && played.size() >= 7 * rate) {
            gap_countdown = 2;
            printf("Injected stall after %zu resumed samples\n", played.size());
        }
    }
    if (pause_after_write) interrupted.store(true);
    return 0;
}

static netease::PlayOutcome play(netease::PlayerTasks &tasks, const std::string &body, int status = 200,
                                 uint32_t offset = 0, bool truncated = false, uint64_t song = 1, bool pause = false) {
    assert(live == 0);
    responses["http://r/song"] = {{body, "audio/mpeg", "", status, truncated}};
    received_range.clear();
    played.clear();
    drain_delay_ms.store(0);
    last_write_profile = Profile::Off;
    rate = 0;
    interrupted.store(false);
    pause_after_write = pause;
    return netease::play({"http://r/song", offset, 0, 0, [] { return interrupted.load(); }, song}, tasks);
}

static std::vector<int16_t> speaker_output(std::vector<int16_t> mono) {
    SpeakerDsp dsp;
    dsp.configure(44100, 80);
    dsp.process(mono.data(), mono.size());
    return mono;
}

static std::string read_file(const char *path) {
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), {}};
}

static std::vector<int16_t> reference_output(const char *path) {
    const auto stereo = read_file(path);
    assert(!(stereo.size() % 4));
    std::vector<int16_t> mono;
    mono.reserve(stereo.size() / 4);
    for (std::size_t i = 0; i < stereo.size(); i += 4) {
        int16_t left, right;
        std::memcpy(&left, stereo.data() + i, 2);
        std::memcpy(&right, stereo.data() + i + 2, 2);
        mono.push_back((static_cast<int>(left) + right) / 2);
    }
    return speaker_output(std::move(mono));
}

static void check_buffering(const char *track_path, const char *pcm_path) {
    const auto track = read_file(track_path);
    const auto expected = reference_output(pcm_path);
    const size_t padding = (uint8_t(track[43]) << 16) | (uint8_t(track[44]) << 8) | uint8_t(track[45]);
    const size_t metadata_end = 42 + 4 + padding;
    const size_t first_frame_end = metadata_end + 6 + 2 * (1 + 4096 * 2) + 2;
    netease::PlayerTasks tasks{};
    observe_read = network_read;
    for (unsigned mode = 0; mode < 3; ++mode) {
        // Full buffer, heap headroom too low, and optional allocation failure.
        free_heap = mode == 1 ? 16 * 1024 : 100000;
        reject_extra = mode == 2;
        extra_attempts = 0;
        http_received.store(0);
        largest_read = first_write_at = 0;
        auto outcome = play(tasks, track);
        assert(outcome.end == netease::PlayEnd::Finished && outcome.position == track.size());
        assert(outcome.played && played == expected && !extra_segment);
        assert(extra_attempts == (mode == 1 ? 0u : 1u));
        assert(first_write_at >= first_frame_end + (mode == 0 ? 32u : 16u) * 1024);
        assert(largest_read > 1024 && largest_read <= 4096);
    }
    free_heap = 100000;
    reject_extra = false;
    cancel_at_offset = first_frame_end + 4096;
    auto stopped = play(tasks, track);
    assert(stopped.end == netease::PlayEnd::Interrupted && !stopped.played && !extra_segment);
    cancel_at_offset = 0;
    observe_read = nullptr;
}

static void check_decoder(const char *track_path, const char *reference_path) {
    const auto track = read_file(track_path);
    const auto reference = read_file(reference_path);
    for (unsigned chunk : {1U, 2U, 3U, 4U, 7U, 16U, 31U, 64U, 1024U}) {
        std::vector<uint8_t> storage(fx_flac_size(64, 2));
        auto *decoder = fx_flac_init(storage.data(), 64, 2);
        assert(decoder);
        std::string pcm;
        size_t position = 0;
        auto state = FLAC_INIT;
        while (position < track.size() || state == FLAC_DECODED_FRAME) {
            int32_t samples[9];  // splits the interleaved output across different channels
            uint32_t count = 9;
            uint32_t consumed = std::min<size_t>(track.size() - position, chunk);
            const auto previous = state;
            state = fx_flac_process(decoder, reinterpret_cast<const uint8_t *>(track.data() + position),
                                    &consumed, samples, &count);
            if (state == FLAC_ERR) {
                assert(reference.empty());
                break;
            }
            assert(consumed || count || state != previous);
            position += consumed;
            pcm.append(reinterpret_cast<const char *>(samples), count * sizeof(*samples));
        }
        assert(pcm == reference);
    }
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--clocked")) {
        const auto track = read_file(argv[2]);
        netease::PlayerTasks tasks{};
        auto paused = play(tasks, track, 200, 0, false, 167882, true);
        assert(paused.end == netease::PlayEnd::Interrupted && tasks.flac_samples == 4608);
        clocked_output = true;
        speaker_us = 1000000;
        auto resumed = play(tasks, track.substr(paused.position), 206, paused.position, false, 167882);
        assert(resumed.end == netease::PlayEnd::Finished);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--stalls")) {
        netease::FlacStalls stalls(167882, 44100);
        // A later section of a song, including closely spaced waits and a
        // longer gap without input starvation. Times are in microseconds.
        stalls.wrote(70000, 0, 0, 10000000);
        stalls.wrote(71000, 139319, 85000, 11000000);
        stalls.refill(11000);
        stalls.refill(24000);
        stalls.wrote(73000, 220000, 90000, 13000000);
        stalls.refill(5000);
        stalls.wrote(73300, 17000, 6000, 13300000);
        stalls.wrote(74000, 60000, 50000, 14000000);
        stalls.wrote(88000, 249000, 179000, 28000000);
        stalls.flush();
        stalls.flush();
        stalls.finish_input(90000, 0, false);
        stalls.refill(17000);
        stalls.finish_input(92000, 66000, true);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--decoder")) {
        check_decoder(argv[2], argv[3]);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--buffered")) {
        check_buffering(argv[2], argv[3]);
        return 0;
    }
    const std::string flac(kTrack, sizeof(kTrack) - 1);
    netease::PlayerTasks tasks{};
    assert(netease::player_init());
    std::vector<int16_t> reference;
    for (auto mono : {-2250, 4500, -2250}) reference.insert(reference.end(), 4608, mono);
    auto outcome = play(tasks, flac);
    assert(outcome.end == netease::PlayEnd::Finished && outcome.played && outcome.position == flac.size());
    assert(mp3_opens == 0 && played == speaker_output(reference));
    assert(last_write_profile == Profile::Flac);
    // 6144 DMA samples at 44.1 kHz take 139.32 ms, rounded up plus one tick.
    assert(drain_delay_ms.load() == 141 && profile == Profile::Off);

    // Drop the connection halfway through frame two. Resume at its beginning.
    constexpr uint32_t first_end = 42 + 14;
    outcome = play(tasks, flac.substr(0, first_end + 7), 200, 0, true);
    assert(outcome.end == netease::PlayEnd::NetworkLost && outcome.played);
    assert(outcome.position == first_end && played.size() == 4608);
    outcome = play(tasks, flac.substr(first_end), 206, first_end);
    assert(received_range == "bytes=56-" && outcome.end == netease::PlayEnd::Finished);
    assert(outcome.played && outcome.position == flac.size() && played.size() == 2 * 4608);

    outcome = play(tasks, flac.substr(0, first_end + 7), 200, 0, true);
    assert(outcome.position == first_end);
    outcome = play(tasks, flac, 200, first_end);
    assert(received_range == "bytes=56-" && outcome.end == netease::PlayEnd::Finished);
    assert(outcome.played && outcome.position == flac.size() && played == speaker_output(reference));

    outcome = play(tasks, flac, 200, 0, false, 1, true);
    assert(outcome.end == netease::PlayEnd::Interrupted && outcome.played && outcome.position == first_end);
    assert(played.size() == 4608);
    outcome = play(tasks, flac.substr(first_end), 206, first_end);
    assert(outcome.end == netease::PlayEnd::Finished && played.size() == 2 * 4608);
    constexpr uint32_t duration = 3 * 4608 * 1000 / 44100;
    assert(netease::player_elapsed_ms() >= duration - 1 && netease::player_elapsed_ms() <= duration);

    const auto cover = std::string("ID3\x04\x00\x00\x00\x00\x10\x00", 10) + std::string(2048, 'i');
    outcome = play(tasks, cover + flac);
    assert(outcome.end == netease::PlayEnd::Finished && outcome.position == cover.size() + flac.size());
    assert(played == speaker_output(reference));

    outcome = play(tasks, flac.substr(0, flac.size() - 3));
    assert(outcome.end == netease::PlayEnd::Failed && played.size() == 2 * 4608);
    reject_flac_output = true;
    outcome = play(tasks, flac);
    assert(outcome.end == netease::PlayEnd::NoMemory && !outcome.played && profile == Profile::Off);
    reject_flac_output = false;
    const unsigned allocations_before_mp3 = extra_attempts;
    outcome = play(tasks, std::string("\xff\xfb\x90\x64", 4) + std::string(20, 'a'), 200, 0, false, 2);
    assert(mp3_opens == 1 && outcome.played && outcome.end == netease::PlayEnd::Finished);
    assert(played.size() == 2);
    assert(last_write_profile == Profile::Playback);
    assert(extra_attempts == allocations_before_mp3);
    assert(drain_delay_ms.load() == 0);

    // Optionally compare an entire supplied file with independently decoded raw stereo PCM16.
    if (argc == 3) {
        fixed_clock = false;
        const auto track = read_file(argv[1]);
        const auto expected = reference_output(argv[2]);
        outcome = play(tasks, track, 200, 0, false, 3);
        assert(outcome.end == netease::PlayEnd::Finished && outcome.played && outcome.position == track.size());
        assert(played == expected);
        printf("%zu mono samples matched the independent PCM reference\n", played.size());
    }
    netease::player_deinit();
    assert(profile == Profile::Off && live == 0);
    puts("NetEase FLAC stereo PCM, Range resume, ignored Range and MP3 playback passed");
}
