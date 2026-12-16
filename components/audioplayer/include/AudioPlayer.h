#pragma once

#include <string>
#include <cstdint>
#include <atomic>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"

// AudioPlayer streams an MP3 from an HTTP URL, decodes it (Helix, fixed-point),
// and writes PCM to an I2S amplifier (e.g. MAX98357A, NS4168).
//
// Concurrency model: play requests are pushed onto a bounded FreeRTOS queue and
// consumed by a single dedicated task, one after another. enqueue() never
// blocks the caller (MQTT/button contexts); nothing is dropped except on queue
// overflow (logged).
//
// Per clip, a short-lived reader task streams HTTP into a stream buffer while
// the audio task decodes from it, so Wi-Fi stalls are absorbed by buffered
// compressed data (plus the I2S DMA cushion) instead of reaching the speaker.
// Playback starts only after prebuffer_bytes (or the whole clip) has arrived.
//
// A request may carry a JSON POST body (e.g. for a TTS server whose speech
// endpoint is POST-only, like FastKoko's /v1/audio/speech); without one the
// URL is fetched with a plain GET.
struct AudioPlayerConfig {
    // XIAO ESP32-C3 defaults: D2=GPIO4 (data), D1=GPIO3 (bclk), D0=GPIO2 (ws).
    // M5 Atom Echo (NS4168): bclk=GPIO19, ws=GPIO33, dout=GPIO22.
    gpio_num_t bclk = GPIO_NUM_3;
    gpio_num_t ws   = GPIO_NUM_2;
    gpio_num_t dout = GPIO_NUM_4;

    int      default_volume      = 100;    // 0..100, applied when a request omits volume
    int      queue_depth         = 4;      // bounded; overflow -> drop + log
    // Re-derived per stream from the MP3 header. Everything the doorbell plays
    // is 24000 now: Kokoro's speech natively, and the chime library resampled
    // from 44.1 kHz on 2026-12-13. The re-derivation stays for stray files, but
    // in normal use the channel is configured once and never reconfigures.
    uint32_t initial_sample_rate = 24000;
    int      task_priority       = 5;      // below Wi-Fi/lwIP
    int      task_stack          = 6144;
    int      http_timeout_ms     = 8000;

    // Compressed-audio jitter buffer between the HTTP reader and the decoder.
    // 32 KB ~= 2 s at 128 kbps; prebuffer trades ~that much start latency for
    // immunity to Wi-Fi stalls shorter than the buffered span.
    int      stream_buf_size     = 32768;
    // Playback waits for this much compressed audio (or the whole clip if it
    // fits) before starting, so a bursty fetch does not become an underrun.
    // The prebuffer_ms limit starts at the first byte, not at the request: a
    // TTS server can spend a second generating before sending anything.
    int      prebuffer_bytes     = 24576;
    int      prebuffer_ms        = 1000;
    // How long a clip may take to produce its first decoded frame. A fetch that
    // has not started delivering by then is written off -- a chime that late is
    // worse than none, and the reader may still be in getaddrinfo.
    // Eight seconds because two legitimate cases spend seconds here: a POST to a
    // TTS server generates before it answers, and the first fetch after a boot
    // pays a cold DNS lookup. At four, a doorbell ding replayed at boot was lost.
    int      open_timeout_ms      = 8000;
    // Bound on a single i2s_channel_write. portMAX_DELAY leaves the player hung
    // for good if the channel ever wedges.
    int      i2s_write_timeout_ms = 1000;
    // How long playOne waits for a fetch it has already aborted. A reader stuck
    // in getaddrinfo cannot be interrupted, so the clip is abandoned and the
    // reader cleans up when the resolver finally gives up.
    int      reader_join_ms      = 200;
    // Optional local clip source. When set, a URL starting with "bell:" is
    // served by this callback instead of HTTP; name is the text after the
    // colon. The callback returns bytes read, 0 at EOF, or -1 on error. It is
    // called from the short-lived reader task, never from the audio task.
    using FlashRead = int (*)(void* ctx, const char* name, uint32_t offset,
                              uint8_t* out, uint32_t maxLen);
    FlashRead flash_read = nullptr;
    void*     flash_ctx  = nullptr;
};

class AudioPlayer {
public:
    explicit AudioPlayer(const AudioPlayerConfig& cfg = {});
    ~AudioPlayer();

    AudioPlayer(const AudioPlayer&)            = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    // Create the I2S channel and the consumer task. Call once after construction.
    void start();

    // Queue a sound. volume is 0..100, or -1 to use the configured default.
    // A non-empty postBody turns the fetch into POST with
    // Content-Type: application/json. Returns false (and logs) if the queue is
    // full or a field exceeds its fixed buffer. Non-blocking.
    bool enqueue(const std::string& url, int volume = -1);
    bool enqueue(const std::string& url, const std::string& postBody, int volume = -1);

    void setDefaultVolume(int volume);  // 0..100

    // Playback health, for a health endpoint. An underrun is one episode of the
    // decoder finding less than a frame in the jitter buffer while the clip was
    // still arriving; starvedMs is how long those episodes lasted in total. The
    // I2S ring holds ~160 ms, so only episodes longer than that become an
    // audible gap -- a count with no milliseconds would overstate the damage.
    uint32_t underruns() const { return underruns_.load(); }
    uint32_t starvedMs() const { return starved_ms_.load(); }
    // Clips written off -- no first frame within open_timeout_ms, or the previous
    // fetch still running -- and I2S writes that failed or timed out. Both are audible faults, unlike an underrun
    // shorter than the DMA ring.
    uint32_t droppedClips() const { return dropped_.load(); }
    uint32_t writeErrors() const { return write_errors_.load(); }
    // What the last clip actually was, so "it sounds like the start is missing"
    // can be answered with numbers: how much audio went to I2S, and how long the
    // first frame took to get there.
    uint32_t lastClipMs() const { return last_clip_ms_.load(); }
    uint32_t firstFrameMs() const { return first_frame_ms_.load(); }

private:
    struct PlayRequest {
        char    url[256];
        char    post_body[512];  // empty -> GET
        int16_t volume;          // 0..100, or -1 for default
    };

    // Owned by the player rather than by playOne's stack: a reader that outlives
    // its clip (stuck in DNS) still points at it.
    struct ReaderCtx {
        char                 url[256];
        char                 post_body[512];
        int                  body_len   = 0;
        int                  timeout_ms = 8000;
        StreamBufferHandle_t sbuf       = nullptr;
        SemaphoreHandle_t    exited     = nullptr;
        std::atomic<bool>    abort{false};
        std::atomic<bool>    done{false};
        int  (*flash_read)(void*, const char*, uint32_t, uint8_t*, uint32_t) = nullptr;
        void* flash_ctx = nullptr;
    };

    static void taskTrampoline(void* arg);
    static void readerTask(void* arg);
    void run();
    void playOne(const PlayRequest& req);
    bool ensureSampleRate(uint32_t hz);

    AudioPlayerConfig   cfg_;
    QueueHandle_t       queue_ = nullptr;
    TaskHandle_t        task_  = nullptr;
    i2s_chan_handle_t   tx_    = nullptr;
    StreamBufferHandle_t sbuf_ = nullptr;
    SemaphoreHandle_t   reader_exited_ = nullptr;
    uint32_t            cur_rate_ = 0;
    // Decode buffers, allocated once in start(). A clip used to allocate and
    // free ~13 KB here every time it played, which is heap churn on a device
    // whose free heap is one of the numbers /healthz reports.
    uint8_t*            inbuf_ = nullptr;
    short*              pcm_   = nullptr;
    int16_t*            out_   = nullptr;
    std::atomic<uint32_t> underruns_{0};
    std::atomic<uint32_t> starved_ms_{0};
    std::atomic<uint32_t> dropped_{0};
    std::atomic<uint32_t> write_errors_{0};
    std::atomic<uint32_t> last_clip_ms_{0};
    std::atomic<uint32_t> first_frame_ms_{0};
    ReaderCtx           rctx_;
    bool                reader_busy_ = false;
    bool                starving_ = false;  // inside an underrun episode
    std::atomic<int>    default_volume_;
};
