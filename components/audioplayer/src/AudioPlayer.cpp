#include "AudioPlayer.h"

#include <cstring>
#include <algorithm>
#include <cstdlib>

#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "mp3dec.h"   // Helix fixed-point MP3 decoder (chmorgan/esp-libhelix-mp3)

static const char* TAG = "audio";

// Helix layer-3 produces at most 1152 samples/channel/frame; stereo => 2304.
static constexpr int  kMaxSamples   = 2 * 1152;   // decoded interleaved int16
static constexpr int  kMaxStereo    = 2 * 1152;   // duplicated/clamped output
static constexpr int  kInBufSize    = 4096;       // > 2x max MP3 frame
static constexpr int  kMaxFrameBytes = 1441;      // largest possible MP3 frame
static constexpr int  kHttpChunk    = 1024;
// I2S DMA geometry. 8 x 480 frames is ~160 ms at 24 kHz, and is also how much
// audio sits between the last write and the speaker.
static constexpr int  kDmaDesc      = 8;
static constexpr int  kDmaFrames    = 480;

AudioPlayer::AudioPlayer(const AudioPlayerConfig& cfg)
    : cfg_(cfg), default_volume_(cfg.default_volume) {}

AudioPlayer::~AudioPlayer() {
    if (task_) vTaskDelete(task_);
    if (tx_) {
        i2s_channel_disable(tx_);
        i2s_del_channel(tx_);
    }
    if (queue_) vQueueDelete(queue_);
    if (sbuf_) vStreamBufferDelete(sbuf_);
    if (reader_exited_) vSemaphoreDelete(reader_exited_);
    free(inbuf_);
    free(pcm_);
    free(out_);
}

void AudioPlayer::setDefaultVolume(int volume) {
    default_volume_.store(std::clamp(volume, 0, 100));
}

void AudioPlayer::start() {
    // Once, not per clip: playOne() runs for every chime and the three buffers
    // are a fixed size, so there is nothing to gain from freeing them between.
    inbuf_ = (uint8_t*)malloc(kInBufSize);
    pcm_   = (short*)malloc(kMaxSamples * sizeof(short));
    out_   = (int16_t*)malloc(kMaxStereo * sizeof(int16_t));
    if (!inbuf_ || !pcm_ || !out_) {
        ESP_LOGE(TAG, "decode buffers: out of memory (%u bytes)", (unsigned)
                 (kInBufSize + kMaxSamples * sizeof(short) + kMaxStereo * sizeof(int16_t)));
        free(inbuf_); free(pcm_); free(out_);
        inbuf_ = nullptr; pcm_ = nullptr; out_ = nullptr;
        return;
    }

    // --- I2S TX channel ---
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num  = kDmaDesc;
    chan_cfg.dma_frame_num = kDmaFrames;  // 8x480 frames: ~160 ms at 24 kHz, ~87 ms at 44.1 kHz
    chan_cfg.auto_clear    = true;    // zero-fill on underrun (avoid DC buzz)
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_, nullptr));

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(cfg_.initial_sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = cfg_.bclk,
            .ws   = cfg_.ws,
            .dout = cfg_.dout,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_));
    cur_rate_ = cfg_.initial_sample_rate;

    // --- compressed-audio jitter buffer (reader task -> decoder) ---
    sbuf_ = xStreamBufferCreate(cfg_.stream_buf_size, 1);
    configASSERT(sbuf_);
    reader_exited_ = xSemaphoreCreateBinary();
    configASSERT(reader_exited_);

    // --- queue + consumer task ---
    queue_ = xQueueCreate(cfg_.queue_depth, sizeof(PlayRequest));
    configASSERT(queue_);
    xTaskCreate(taskTrampoline, "audio", cfg_.task_stack, this, cfg_.task_priority, &task_);
}

bool AudioPlayer::enqueue(const std::string& url, int volume) {
    return enqueue(url, std::string(), volume);
}

bool AudioPlayer::enqueue(const std::string& url, const std::string& postBody, int volume) {
    if (url.empty() || url.size() >= sizeof(PlayRequest::url)) {
        ESP_LOGW(TAG, "rejecting url (empty or too long): %u bytes", (unsigned)url.size());
        return false;
    }
    if (postBody.size() >= sizeof(PlayRequest::post_body)) {
        ESP_LOGW(TAG, "rejecting post body (too long): %u bytes", (unsigned)postBody.size());
        return false;
    }
    PlayRequest req{};
    std::strncpy(req.url, url.c_str(), sizeof(req.url) - 1);
    std::strncpy(req.post_body, postBody.c_str(), sizeof(req.post_body) - 1);
    req.volume = (volume < 0) ? -1 : (int16_t)std::clamp(volume, 0, 100);
    if (xQueueSend(queue_, &req, 0) != pdTRUE) {
        ESP_LOGW(TAG, "queue full, dropping: %s", req.url);
        return false;
    }
    return true;
}

bool AudioPlayer::ensureSampleRate(uint32_t hz) {
    if (hz == cur_rate_ || hz == 0) return true;
    // Everything already written to the ring is still going to the speaker, and
    // i2s_channel_disable() drops it: up to one ring of the previous clip would
    // be cut off the end. The clips here are not one rate -- the chimes are
    // 22050 Hz and Kokoro's speech is 24000 -- so this is the seam between a
    // chime and a "say", and it is audible if the tail is chopped.
    if (tx_ != nullptr && cur_rate_ != 0) {
        const uint32_t ringMs =
            (uint32_t)((uint64_t)kDmaDesc * kDmaFrames * 1000 / cur_rate_);
        vTaskDelay(pdMS_TO_TICKS(ringMs + 5));
    }
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(hz);
    ESP_ERROR_CHECK(i2s_channel_disable(tx_));
    esp_err_t err = i2s_channel_reconfig_std_clock(tx_, &clk);
    ESP_ERROR_CHECK(i2s_channel_enable(tx_));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reconfig clock to %u failed: %s", (unsigned)hz, esp_err_to_name(err));
        return false;
    }
    cur_rate_ = hz;
    ESP_LOGI(TAG, "sample rate -> %u Hz", (unsigned)hz);
    return true;
}

void AudioPlayer::taskTrampoline(void* arg) {
    static_cast<AudioPlayer*>(arg)->run();
}

// Owns the whole network side of a clip: init, the name lookup, the connect and
// the read loop. getaddrinfo has no timeout of its own -- against a dead
// resolver lwIP retries for tens of seconds -- so none of it is allowed on the
// task that feeds I2S.
//
// Streams the HTTP body into the jitter buffer until EOF, error, or abort. The
// decoder paces it: xStreamBufferSend blocks (bounded) when the buffer is full,
// so at most stream_buf_size of the clip is held in RAM at once.
void AudioPlayer::readerTask(void* arg) {
    auto* c = static_cast<ReaderCtx*>(arg);

    if (c->flash_read != nullptr && std::strncmp(c->url, "bell:", 5) == 0) {
        uint8_t  chunk[kHttpChunk];
        uint32_t off = 0;
        while (!c->abort.load()) {
            const int n = c->flash_read(c->flash_ctx, c->url + 5, off, chunk, sizeof chunk);
            if (n < 0) {
                ESP_LOGE(TAG, "flash read failed: %s", c->url);
                break;
            }
            if (n == 0) break;
            int sent = 0;
            while (sent < n && !c->abort.load()) {
                sent += (int)xStreamBufferSend(c->sbuf, chunk + sent, (size_t)(n - sent),
                                               pdMS_TO_TICKS(100));
            }
            off += (uint32_t)n;
        }
        c->done.store(true);
        xSemaphoreGive(c->exited);
        vTaskDelete(nullptr);
        return;
    }

    esp_http_client_config_t hcfg = {};
    hcfg.url         = c->url;
    hcfg.timeout_ms  = c->timeout_ms;
    hcfg.buffer_size = kHttpChunk;
    esp_http_client_handle_t http = esp_http_client_init(&hcfg);
    if (http == nullptr) {
        ESP_LOGE(TAG, "http init failed: %s", c->url);
        c->done.store(true);
        xSemaphoreGive(c->exited);
        vTaskDelete(nullptr);
        return;
    }

    if (c->body_len > 0) {
        esp_http_client_set_method(http, HTTP_METHOD_POST);
        esp_http_client_set_header(http, "Content-Type", "application/json");
    }

    bool opened = esp_http_client_open(http, c->body_len) == ESP_OK;
    if (opened && c->body_len > 0) {
        opened = esp_http_client_write(http, c->post_body, c->body_len) == c->body_len;
    }
    if (opened) {
        esp_http_client_fetch_headers(http);
        const int status = esp_http_client_get_status_code(http);
        if (status != 200) {
            ESP_LOGE(TAG, "http status %d: %s", status, c->url);
            opened = false;
        }
    } else if (!c->abort.load()) {
        ESP_LOGE(TAG, "http open failed: %s", c->url);
    }

    uint8_t chunk[kHttpChunk];
    while (opened && !c->abort.load()) {
        int n = esp_http_client_read(http, (char*)chunk, sizeof(chunk));
        if (n < 0) { ESP_LOGE(TAG, "http read error: %s", c->url); break; }
        if (n == 0) break;  // EOF
        int off = 0;
        while (off < n && !c->abort.load()) {
            off += (int)xStreamBufferSend(c->sbuf, chunk + off, (size_t)(n - off),
                                          pdMS_TO_TICKS(100));
        }
    }

    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    c->done.store(true);
    xSemaphoreGive(c->exited);
    vTaskDelete(nullptr);
}

void AudioPlayer::run() {
    PlayRequest req;
    for (;;) {
        if (xQueueReceive(queue_, &req, portMAX_DELAY) == pdTRUE) {
            playOne(req);
        }
    }
}

void AudioPlayer::playOne(const PlayRequest& req) {
    // Allocated once in start(); a clip no longer churns the heap.
    uint8_t* inbuf = inbuf_;
    short*   pcm   = pcm_;
    int16_t* out   = out_;
    if (!inbuf || !pcm || !out) {
        ESP_LOGE(TAG, "player not started: no decode buffers");
        return;
    }
    starving_ = false;

    // A clip abandoned earlier may still be finishing its fetch, and its reader
    // is writing into the same stream buffer. Wait for it before resetting.
    if (reader_busy_) {
        if (xSemaphoreTake(reader_exited_, pdMS_TO_TICKS(cfg_.reader_join_ms)) == pdTRUE) {
            reader_busy_ = false;
        } else {
            dropped_.fetch_add(1);
            ESP_LOGW(TAG, "previous fetch still running, dropping: %s", req.url);
            return;
        }
    }

    const int vol = (req.volume < 0) ? default_volume_.load() : req.volume;
    const int32_t vol_q15 = (int32_t)vol * 32768 / 100;
    const int body_len = (int)std::strlen(req.post_body);

    ESP_LOGI(TAG, "play (vol %d, %s): %s", vol, body_len ? "POST" : "GET", req.url);

    bool ok = false;
    bool reader_started = false;
    uint32_t samplesOut = 0;   // stereo frames handed to I2S for this clip
    HMP3Decoder dec = MP3InitDecoder();
    if (!dec) { ESP_LOGE(TAG, "MP3InitDecoder failed"); return; }

    // The reader does the whole network side, so a stalled name lookup stalls a
    // fetch instead of the player.
    xStreamBufferReset(sbuf_);
    ReaderCtx& c = rctx_;
    std::strncpy(c.url, req.url, sizeof c.url - 1);
    c.url[sizeof c.url - 1] = 0;
    std::strncpy(c.post_body, req.post_body, sizeof c.post_body - 1);
    c.post_body[sizeof c.post_body - 1] = 0;
    c.body_len   = body_len;
    c.timeout_ms = cfg_.http_timeout_ms;
    c.sbuf       = sbuf_;
    c.exited     = reader_exited_;
    c.flash_read = cfg_.flash_read;
    c.flash_ctx  = cfg_.flash_ctx;
    c.abort.store(false);
    c.done.store(false);
    if (xTaskCreate(readerTask, "audio_rd", 4096, &c, cfg_.task_priority, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "reader task create failed");
        MP3FreeDecoder(dec);
        return;
    }
    reader_started = true;
    reader_busy_ = true;

    // Prebuffer so Wi-Fi jitter is absorbed up front, not mid-clip. Time spent
    // before the first byte (a POST to a TTS server, a cold DNS lookup) is not
    // prebuffer time; start the allowance when the first data arrives. The
    // wait also ends at the first-frame deadline, so a dead fetch still gives
    // up after open_timeout_ms.
    const int64_t firstFrameDeadlineUs =
        esp_timer_get_time() + (int64_t)cfg_.open_timeout_ms * 1000;
    {
        const int target  = std::min(cfg_.prebuffer_bytes, cfg_.stream_buf_size);
        int64_t   firstByteUs = 0;
        for (;;) {
            const int have = (int)xStreamBufferBytesAvailable(sbuf_);
            if (have >= target || c.done.load()) break;
            const int64_t nowUs = esp_timer_get_time();
            if (have > 0 && firstByteUs == 0) firstByteUs = nowUs;
            if ((firstByteUs != 0 &&
                 nowUs - firstByteUs >= (int64_t)cfg_.prebuffer_ms * 1000) ||
                nowUs >= firstFrameDeadlineUs) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    {
        int      fill = 0;                 // valid bytes in inbuf
        uint8_t* read = inbuf;             // current decode pointer within inbuf
        bool     eof  = false;
        bool     haveFrame = false;        // has any audio come out of this clip yet
        size_t   bytes_no_frame = 0;       // junk guard

        for (;;) {
            // Compact remaining bytes to the front, then top up from the
            // jitter buffer: grab whatever is there without blocking, and
            // block only when we lack a full frame's worth. A Wi-Fi stall
            // therefore never prevents decoding data already buffered.
            if (read != inbuf && fill > 0) memmove(inbuf, read, fill);
            read = inbuf;

            while (fill < kInBufSize && !eof) {
                TickType_t wait = (fill >= kMaxFrameBytes) ? 0 : pdMS_TO_TICKS(50);
                size_t got = xStreamBufferReceive(sbuf_, inbuf + fill,
                                                  (size_t)(kInBufSize - fill), wait);
                if (got > 0) { starving_ = false; fill += (int)got; continue; }
                if (c.done.load() && xStreamBufferIsEmpty(sbuf_)) eof = true;
                else if (fill >= kMaxFrameBytes) break;  // decode what we have
                else if (!haveFrame) {
                    // Nothing out yet. That is start-up latency -- a POST to a
                    // TTS server spends its first second synthesising -- and not
                    // starvation: nothing is being starved, the clip has simply
                    // not begun. Only the deadline applies.
                    if (esp_timer_get_time() > firstFrameDeadlineUs) {
                        ESP_LOGE(TAG, "no audio in %d ms, giving up: %s",
                                 cfg_.open_timeout_ms, req.url);
                        dropped_.fetch_add(1);
                        goto cleanup;
                    }
                } else {
                    // Starved mid-clip: the reader has not kept up. One event
                    // per episode, and the milliseconds it lasted, because the
                    // I2S ring covers ~160 ms before this becomes a gap.
                    if (!starving_) {
                        starving_ = true;
                        underruns_.fetch_add(1);
                        ESP_LOGW(TAG, "decode starved (%d bytes buffered)", fill);
                    }
                    starved_ms_.fetch_add(50);
                }
            }
            if (fill == 0) break;  // nothing left

            int offset = MP3FindSyncWord(read, fill);
            if (offset < 0) {
                // No frame sync in buffer; discard (keep tail in case of split sync).
                bytes_no_frame += fill;
                fill = 0;
                if (eof) break;
                if (bytes_no_frame > 64 * 1024) { ESP_LOGE(TAG, "no MP3 frames (junk?)"); break; }
                continue;
            }
            read += offset;
            fill -= offset;

            // Need a whole frame's worth before decoding; if short and not EOF, refill.
            if (fill < kMaxFrameBytes && !eof) {
                if (read != inbuf) memmove(inbuf, read, fill);
                read = inbuf;
                continue;
            }

            int err = MP3Decode(dec, &read, &fill, pcm, 0);
            if (err == ERR_MP3_NONE) {
                bytes_no_frame = 0;
                MP3FrameInfo fi;
                MP3GetLastFrameInfo(dec, &fi);
                // A failed rate change leaves the channel disabled, so every
                // later write goes nowhere: stop here instead of playing a
                // silent clip and reporting success.
                if (!ensureSampleRate((uint32_t)fi.samprate)) {
                    ESP_LOGE(TAG, "cannot switch to %u Hz, dropping the clip", (unsigned)fi.samprate);
                    write_errors_.fetch_add(1);
                    goto cleanup;
                }

                int frames = (fi.nChans > 0) ? fi.outputSamps / fi.nChans : 0;
                if (frames > 1152) frames = 1152;
                int oi = 0;
                for (int i = 0; i < frames; ++i) {
                    int32_t s = (fi.nChans == 1) ? pcm[i] : pcm[2 * i];  // mono or L
                    s = (s * vol_q15) >> 15;
                    if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
                    out[oi++] = (int16_t)s;  // L
                    out[oi++] = (int16_t)s;  // R (duplicate)
                }
                {
                    // Bounded, and looped: a short write loses samples, and
                    // portMAX_DELAY here hung the player for good if the
                    // channel ever wedged.
                    const uint8_t* src  = (const uint8_t*)out;
                    const size_t   want = (size_t)oi * sizeof(int16_t);
                    size_t         sent = 0;
                    esp_err_t      werr = ESP_OK;
                    while (sent < want) {
                        size_t written = 0;
                        werr = i2s_channel_write(tx_, src + sent, want - sent, &written,
                                                 pdMS_TO_TICKS(cfg_.i2s_write_timeout_ms));
                        if (werr != ESP_OK) break;
                        if (written == 0) { werr = ESP_ERR_TIMEOUT; break; }
                        sent += written;
                    }
                    if (werr != ESP_OK) {
                        write_errors_.fetch_add(1);
                        ESP_LOGE(TAG, "i2s write failed (%u/%u sent): %s", (unsigned)sent,
                                 (unsigned)want, esp_err_to_name(werr));
                        goto cleanup;
                    }
                    samplesOut += (uint32_t)frames;
                    if (!haveFrame) {
                        haveFrame = true;
                        // How late the chime was, which is the number that
                        // matters for a doorbell and is otherwise invisible.
                        const int64_t bornUs = firstFrameDeadlineUs -
                                               (int64_t)cfg_.open_timeout_ms * 1000;
                        const uint32_t firstMs = (uint32_t)((esp_timer_get_time() - bornUs) / 1000);
                        first_frame_ms_.store(firstMs);
                        ESP_LOGI(TAG, "first frame %d ms after start", (int)firstMs);
                    }
                }
            } else if (err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
                if (eof) break;       // genuinely out of data
                // else loop refills
            } else {
                // Skip one byte and resync on other errors.
                if (fill > 0) { read++; fill--; }
                if (fill == 0 && eof) break;
            }
        }
        ok = true;
    }

cleanup:
    if (reader_started) {
        // The reader owns the connection and closes it. Join it, but only for a
        // moment: one stuck in getaddrinfo cannot be interrupted, so the clip is
        // abandoned and reader_busy_ keeps the next one from resetting the
        // buffer under it.
        c.abort.store(true);
        if (xSemaphoreTake(reader_exited_, pdMS_TO_TICKS(cfg_.reader_join_ms)) == pdTRUE) {
            reader_busy_ = false;
        } else {
            ESP_LOGW(TAG, "fetch still running after abort; it will finish on its own");
        }
    }
    if (dec) MP3FreeDecoder(dec);
    if (cur_rate_ != 0) last_clip_ms_.store((uint32_t)((uint64_t)samplesOut * 1000 / cur_rate_));
    ESP_LOGI(TAG, "play %s: %s (%u ms, first frame %u ms, underruns %u, %u ms starved)",
             ok ? "done" : "aborted", req.url, (unsigned)last_clip_ms_.load(),
             (unsigned)first_frame_ms_.load(), (unsigned)underruns_.load(),
             (unsigned)starved_ms_.load());
}
