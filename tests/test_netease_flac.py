"""Play valid FLAC frames through the HTTP reader and the production music decoder."""
from pathlib import Path
import os
import re
import struct
import subprocess
import sys
import tempfile

from test_radio_source import HEADERS, HTTP_FIXTURE, ROOT
from flac_frame_fixture import check_buffered_track, check_frames, checksum


def build(tmp):
    headers = dict(HEADERS)
    headers["http_fixture.h"] = HTTP_FIXTURE
    headers["esp_err.h"] = "#pragma once\nusing esp_err_t = int;\nconstexpr int ESP_ERR_NO_MEM = -2;\n"
    headers["esp_private/esp_clk.h"] = "#pragma once\ninline int esp_clk_cpu_freq() { return 160000000; }\n"
    headers["freertos/task.h"] += """
#include <thread>
using TaskHandle_t = std::thread*;
struct StaticTask_t {};
using StackType_t = uint8_t;
inline TaskHandle_t xTaskCreateStatic(void (*task)(void*), const char*, size_t, void* arg,
                                      int, StackType_t*, StaticTask_t*) {
    return new std::thread(task, arg);
}
inline void vTaskSuspend(TaskHandle_t) {}
inline void vTaskDelete(TaskHandle_t task) { task->join(); delete task; }
"""
    headers["esp_heap_caps.h"] = """
#pragma once
#include <cstdlib>
constexpr int MALLOC_CAP_8BIT = 1, MALLOC_CAP_INTERNAL = 2;
size_t esp_get_free_heap_size();
inline size_t heap_caps_get_largest_free_block(int) { return 100000; }
void *heap_caps_malloc(size_t bytes, int caps);
void heap_caps_free(void *mem);
"""
    headers["esp_log.h"] += """
#define ESP_LOGE ESP_LOGW
#define ESP_LOG_BUFFER_HEX_LEVEL(tag,ptr,count,level) do { (void)(ptr); (void)(count); } while (0)
"""
    headers["decoder/esp_audio_dec_default.h"] = """
#pragma once
constexpr int ESP_AUDIO_ERR_OK=0, ESP_AUDIO_ERR_FAIL=-1, ESP_AUDIO_ERR_MEM_LACK=-2,
              ESP_AUDIO_ERR_NOT_SUPPORT=-3, ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE=0;
using esp_audio_err_t = int;
inline int esp_audio_dec_register_default() { return 0; }
inline void esp_audio_dec_unregister_default() {}
"""
    headers["simple_dec/esp_audio_simple_dec_default.h"] = """
#pragma once
inline int esp_audio_simple_dec_register_default() { return 0; }
inline void esp_audio_simple_dec_unregister_default() {}
"""
    headers["simple_dec/esp_audio_simple_dec.h"] += """
struct esp_audio_simple_dec_cfg_t { int type; void* dec_cfg; int cfg_size; bool use_frame_dec; };
struct esp_audio_simple_dec_raw_t { uint8_t* buffer; uint32_t len; bool eos; uint32_t consumed; int recovery; };
struct esp_audio_simple_dec_out_t { uint8_t* buffer; uint32_t len, needed_size, decoded_size; };
struct esp_audio_simple_dec_info_t { uint32_t sample_rate; uint8_t bits_per_sample, channel; uint32_t bitrate, frame_size; };
using esp_audio_simple_dec_handle_t = void*;
int esp_audio_simple_dec_open(esp_audio_simple_dec_cfg_t*, void**);
inline void esp_audio_simple_dec_close(void*) {}
int esp_audio_simple_dec_process(void*, esp_audio_simple_dec_raw_t*, esp_audio_simple_dec_out_t*);
int esp_audio_simple_dec_get_info(void*, esp_audio_simple_dec_info_t*);
"""
    for name, source in headers.items():
        path = tmp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(source)

    app = ROOT / "main/apps/netease"
    flags = ["-Wall", "-Wextra", "-fsanitize=address,undefined", "-g"]
    obj = tmp / "flac.o"
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", *flags, "-c",
                    str(app / "foxenflac/foxen-flac.c"), "-o", str(obj)], check=True)
    exe = tmp / "player"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", *flags, "-Werror",
                    "-Wno-missing-field-initializers", "-pthread", "-I" + str(tmp),
                    "-I" + str(ROOT / "main"), "-I" + str(ROOT / "components/bsp/include"),
                    str(ROOT / "tests/test_netease_flac.cc"), str(ROOT / "main/apps/radio/radio_source.cc"),
                    str(obj), "-o", str(exe)], check=True)
    return exe


def check_resumed_stall(exe, directory):
    # Constant stereo frames are small enough to fit in the initial FIFO.
    frames, samples = 100, 4608
    info = struct.pack(">HH", samples, samples) + bytes(6)
    info += ((44100 << 44) | (1 << 41) | (15 << 36) | (frames * samples)).to_bytes(8, "big")
    track = bytearray(b"fLaC\x80\0\0\x22" + info + bytes(16))
    for number in range(frames):
        header = bytes((0xff, 0xf8, 0x59, 0x18, number))
        frame = header + bytes([checksum(header, 8, 0x07)]) + bytes(6)
        track += frame + checksum(frame, 16, 0x8005).to_bytes(2, "big")
    (directory / "clocked.flac").write_bytes(track)
    log = subprocess.check_output([str(exe), "--clocked", "clocked.flac"], cwd=directory, text=True)
    assert log.count("FLAC timing ") == 3 and log.count("FLAC stall ") == 1, log
    assert log.rindex("FLAC timing ") < log.index("Injected stall"), log
    resumed_samples = int(re.search(r"Injected stall after (\d+) resumed samples", log)[1])
    # The first frame was played before the Range resume.
    expected = samples * 1000 // 44100 + resumed_samples * 1000 // 44100
    assert f"from_ms={expected} to_ms={expected} events=1 peak_ms={expected} gap_ms=249" in log, log


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="netease-flac-") as temp:
        exe = build(Path(temp))
        stalls = subprocess.check_output([str(exe), "--stalls"], text=True).splitlines()
        assert stalls == [
            "FLAC stall song=167882 from_ms=73000 to_ms=73300 events=2 peak_ms=73000 gap_ms=220 "
            "gap_refill_ms=35 gap_decode_ms=90 refills=3 refill_ms=40 dma_ms=139",
            "FLAC stall song=167882 from_ms=88000 to_ms=88000 events=1 peak_ms=88000 gap_ms=249 "
            "gap_refill_ms=0 gap_decode_ms=179 refills=0 refill_ms=0 dma_ms=139",
            "FLAC input ended song=167882 at_ms=92000 refill_ms=83 refills=2 "
            "open_wait_ms=66 interrupted=1",
        ], stalls
        check_resumed_stall(exe, Path(temp))
        check_frames(exe, Path(temp))
        check_buffered_track(exe, Path(temp))
        subprocess.run([str(exe), *sys.argv[1:]], check=True)
