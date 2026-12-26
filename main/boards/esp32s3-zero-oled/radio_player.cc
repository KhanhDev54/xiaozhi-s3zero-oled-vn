#include "radio_player.h"

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/stream_buffer.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "esp_aac_dec.h"
#include "esp_mp3_dec.h"
#include <http.h>
#include <memory>

#include "application.h"
#include "board.h"
#include "display.h"
#include "mcp_server.h"
#include "net_util.h"

#define TAG "Radio"

struct Station {
    const char* key;
    const char* name;
    const char* url;
};

// VOV live channels. stream.vovmedia.vn (the old source) only accepts TLS 1.3 with the
// post-quantum X25519MLKEM768 key exchange, which mbedTLS on the ESP32 cannot do. The VOV
// HLS server str.vov.gov.vn serves the same channels as 10 s AAC (ADTS) segments over
// TLS 1.2: play those through HlsFeeder below.
static const Station kStations[] = {
    {"VOV1", "VOV1 Thời sự", "https://str.vov.gov.vn/vovlive/vov1vov5Vietnamese.sdp_aac/playlist.m3u8"},
    {"VOV2", "VOV2 Văn hóa", "https://str.vov.gov.vn/vovlive/vov2.sdp_aac/playlist.m3u8"},
    {"VOV3", "VOV3 Âm nhạc", "https://str.vov.gov.vn/vovlive/vov3.sdp_aac/playlist.m3u8"},
    {"VOV5", "VOV5 Đối ngoại", "https://str.vov.gov.vn/vovlive/vov5.sdp_aac/playlist.m3u8"},
    {"VOV_GT_HN", "VOV Giao thông HN", "https://str.vov.gov.vn/vovlive/vovGTHN.sdp_aac/playlist.m3u8"},
    {"VOV_GT_HCM", "VOV Giao thông HCM", "https://str.vov.gov.vn/vovlive/vovGTHCM.sdp_aac/playlist.m3u8"},
    {"VOV_MEKONG", "VOV Mekong FM", "https://str.vov.gov.vn/vovlive/vovgtMeKong.sdp_aac/playlist.m3u8"},
};

static const Station* FindStation(const std::string& key) {
    std::string k;
    for (char c : key) k += (char)toupper((unsigned char)c);
    for (const auto& s : kStations) {
        if (k == s.key) return &s;
    }
    // loose match: "vov 3", "vov3", "giao thong ha noi"...
    std::string flat;
    for (char c : k) if (isalnum((unsigned char)c)) flat += c;
    for (const auto& s : kStations) {
        std::string sk;
        for (const char* p = s.key; *p; p++) if (isalnum((unsigned char)*p)) sk += *p;
        if (flat == sk) return &s;
    }
    if (flat.find("GIAOTHONG") != std::string::npos || flat.find("VOVGT") != std::string::npos) {
        bool hcm = flat.find("HCM") != std::string::npos || flat.find("SAIGON") != std::string::npos;
        return &kStations[hcm ? 5 : 4];
    }
    return nullptr;
}

int RadioPlayer::StationCount() { return sizeof(kStations) / sizeof(kStations[0]); }
const char* RadioPlayer::StationKey(int i) { return kStations[i].key; }
const char* RadioPlayer::StationName(int i) { return kStations[i].name; }

std::string RadioPlayer::CurrentName() {
    std::lock_guard<std::mutex> lock(mutex_);
    return track_.name;
}

bool RadioPlayer::Play(const std::string& station_key) {
    const Station* st = FindStation(station_key);
    if (st == nullptr) return false;
    return PlayUrl(st->url, st->name, "AAC");
}

bool RadioPlayer::PlayUrl(const std::string& url, const std::string& name, const std::string& codec_hint) {
    Track track;
    track.url = url;
    track.name = name;
    track.codec = codec_hint;
    return PlayTrack(track);
}

bool RadioPlayer::PlayTrack(const Track& track) {
    if (track.url.empty()) return false;
    Stop();
    if (task_running_) {
        // The old stream is stuck in a network read: starting a second task now would leave
        // two decoders running (and both would ignore stop_requested_ once it is reset).
        ESP_LOGW(TAG, "Previous stream has not stopped yet, not starting %s", track.name.c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        track_ = track;
        interrupted_us_ = 0;
    }
    podcast_ = track.podcast;
    if (SleepDue()) sleep_at_us_ = 0;  // an old timer that ran out while nothing was playing
    // "Stop after this episode" from an earlier listening session must not end this one
    const int64_t recent = esp_timer_get_time() - 5 * 60 * 1000000LL;
    if (stop_after_set_us_ < recent && ended_us_ < recent) stop_after_track_ = false;
    stop_requested_ = false;
    playing_ = true;
    task_running_ = true;
    if (xTaskCreate(TaskEntry, "radio", 12 * 1024, this, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create radio task");
        playing_ = false;
        task_running_ = false;
        return false;
    }
    return true;
}

void RadioPlayer::Stop() {
    stop_requested_ = true;
    for (int i = 0; i < 50 && task_running_; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    playing_ = false;
}

void RadioPlayer::TaskEntry(void* arg) {
    auto* self = static_cast<RadioPlayer*>(arg);
    self->TaskLoop();
    self->ended_us_ = esp_timer_get_time();
    self->playing_ = false;
    self->task_running_ = false;
    vTaskDelete(nullptr);
}

bool RadioPlayer::WaitUnlessStopped(int ms) {
    for (int t = 0; t < ms && !stop_requested_; t += 100) vTaskDelay(pdMS_TO_TICKS(100));
    return !stop_requested_;
}

void RadioPlayer::TaskLoop() {
    static const int kMaxReconnects = 5;
    int reconnects = 0;
    for (bool chained = false;; chained = true) {
        size_t position = 0;
        const int64_t started = esp_timer_get_time();
        EndReason reason = Run(chained, position);
        audible_ = false;
        for (auto& l : levels_) l = 0;
        if (reason == EndReason::kSleep) {
            ESP_LOGI(TAG, "Sleep timer: playback stopped");
            sleep_at_us_ = 0;
        }

        Track current;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (track_.podcast) track_.offset = position;
            interrupted_us_ = reason == EndReason::kInterrupted ? esp_timer_get_time() : 0;
            current = track_;
        }
        if (!current.on_end) {
            // A live station never ends by itself: the connection was lost, so connect again
            if (reason != EndReason::kFailed && esp_timer_get_time() - started > 60 * 1000000LL) reconnects = 0;
            const bool lost = reason == EndReason::kDropped || reason == EndReason::kCompleted ||
                              (reason == EndReason::kFailed && reconnects > 0);
            if (!lost || ++reconnects > kMaxReconnects) return;
            ESP_LOGW(TAG, "Station lost, reconnecting (attempt %d)", reconnects);
            if (!WaitUnlessStopped(reconnects * 2000)) return;
            continue;
        }
        Track next;
        if (!current.on_end(reason, position, next) || stop_requested_) return;
        podcast_ = next.podcast;
        std::lock_guard<std::mutex> lock(mutex_);
        track_ = std::move(next);
    }
}

bool RadioPlayer::ContinueInterrupted() {
    Track track;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Only what this conversation interrupted, not something from hours ago
        if (interrupted_us_ == 0 || esp_timer_get_time() - interrupted_us_ > 5 * 60 * 1000000LL) return false;
        track = track_;
    }
    return PlayTrack(track);
}

// ---------------------------------------------------------------------------
// Sleep timer

static const int64_t kFadeUs = 10 * 1000000LL;  // fade out over the last 10 s

void RadioPlayer::SetSleepTimer(int minutes, bool after_track) {
    stop_after_track_ = after_track;
    stop_after_set_us_ = esp_timer_get_time();
    sleep_at_us_ = minutes > 0 ? esp_timer_get_time() + minutes * 60 * 1000000LL : 0;
}

int RadioPlayer::SleepMinutesLeft() const {
    int64_t at = sleep_at_us_;
    if (at == 0) return 0;
    int64_t left = at - esp_timer_get_time();
    return left > 0 ? (int)((left + 59999999) / 60000000) : 0;
}

bool RadioPlayer::SleepDue() {
    int64_t at = sleep_at_us_;
    return at != 0 && esp_timer_get_time() >= at;
}

// ---------------------------------------------------------------------------
// Spectrum for the OLED: one Goertzel filter per band (100 Hz - 8 kHz, log spaced). Low bands
// use a longer window than high bands, so each covers roughly its share of the range. This is
// a few thousand multiplications per update, much cheaper than decoding.

static const size_t kWindow = 512;

void RadioPlayer::UpdateSpectrum(const std::vector<int16_t>& pcm, int rate) {
    if (pcm.size() >= kWindow) {
        window_.assign(pcm.end() - kWindow, pcm.end());
    } else {
        window_.insert(window_.end(), pcm.begin(), pcm.end());
        if (window_.size() > kWindow) window_.erase(window_.begin(), window_.end() - kWindow);
    }
    if (window_.size() < kWindow) return;

    for (int b = 0; b < kBands; b++) {
        const float freq = 100.0f * powf(80.0f, (float)b / (kBands - 1));
        const int n = std::clamp((int)(6.0f * rate / freq), 64, (int)kWindow);
        const int16_t* x = window_.data() + kWindow - n;
        const float coeff = 2.0f * cosf(2.0f * (float)M_PI * freq / rate);
        // Hann window from the recurrence cos((i+1)t) = 2 cos(t) cos(it) - cos((i-1)t)
        const float step = cosf(2.0f * (float)M_PI / n);
        float c = 1.0f, c_prev = step;
        float s1 = 0, s2 = 0;
        for (int i = 0; i < n; i++) {
            float s0 = x[i] * (0.5f - 0.5f * c) + coeff * s1 - s2;
            s2 = s1;
            s1 = s0;
            float c_next = 2.0f * step * c - c_prev;
            c_prev = c;
            c = c_next;
        }
        float power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        float amplitude = 4.0f * sqrtf(std::max(power, 0.0f)) / n;
        // -58 dBFS -> 0, -13 dBFS -> 100, plus a tilt because music has less energy up high
        float db = 20.0f * log10f(amplitude / 32768.0f + 1e-6f) + 1.2f * b;
        levels_[b] = (uint8_t)std::clamp((db + 58.0f) * (100.0f / 45.0f), 0.0f, 100.0f);
    }
}

void RadioPlayer::GetSpectrum(uint8_t (&levels)[kBands]) const {
    for (int b = 0; b < kBands; b++) levels[b] = levels_[b];
}

// ---------------------------------------------------------------------------
// Frame parsers. Each returns the length of the frame starting at p, or 0.

// AAC in ADTS
static size_t AdtsFrameLength(const uint8_t* p, size_t avail) {
    if (avail < 7) return 0;
    if (p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return 0;
    size_t len = ((size_t)(p[3] & 0x03) << 11) | ((size_t)p[4] << 3) | ((p[5] & 0xE0) >> 5);
    return len >= 7 ? len : 0;
}

// MPEG-1/2/2.5 Layer III
static size_t Mp3FrameLength(const uint8_t* p, size_t avail) {
    if (avail < 4) return 0;
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return 0;
    int ver = (p[1] >> 3) & 3;    // 0 = 2.5, 1 = reserved, 2 = MPEG2, 3 = MPEG1
    int layer = (p[1] >> 1) & 3;  // 1 = Layer III
    if (ver == 1 || layer != 1) return 0;
    int bri = (p[2] >> 4) & 0x0F, sri = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
    if (bri == 0 || bri == 15 || sri == 3) return 0;
    static const uint16_t kBr1[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const uint16_t kBr2[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static const uint32_t kSr[] = {44100, 48000, 32000};
    uint32_t sr = kSr[sri];
    if (ver == 2) sr /= 2;
    else if (ver == 0) sr /= 4;
    uint32_t br = (ver == 3 ? kBr1[bri] : kBr2[bri]) * 1000u;
    size_t len = (ver == 3 ? 144u * br / sr : 72u * br / sr) + pad;
    return len >= 4 ? len : 0;
}

enum class StreamCodec { kUnknown, kAac, kMp3 };

static StreamCodec CodecFromText(std::string t) {
    for (auto& c : t) c = (char)tolower((unsigned char)c);
    if (t.find("aac") != std::string::npos) return StreamCodec::kAac;
    if (t.find("mpeg") != std::string::npos || t.find("mp3") != std::string::npos) return StreamCodec::kMp3;
    return StreamCodec::kUnknown;
}

// Look at the first bytes: whichever format shows two consecutive valid frames wins
static StreamCodec SniffCodec(const std::vector<uint8_t>& b) {
    for (size_t i = 0; i + 8 < b.size(); i++) {
        size_t l = AdtsFrameLength(&b[i], b.size() - i);
        if (l && i + l + 7 <= b.size() && AdtsFrameLength(&b[i + l], b.size() - i - l)) return StreamCodec::kAac;
        l = Mp3FrameLength(&b[i], b.size() - i);
        if (l && i + l + 4 <= b.size() && Mp3FrameLength(&b[i + l], b.size() - i - l)) return StreamCodec::kMp3;
    }
    return StreamCodec::kUnknown;
}

// Skip an ID3v2 tag at the start of the buffer (some MP3 servers send one)
static size_t Id3Length(const std::vector<uint8_t>& b) {
    if (b.size() < 10 || b[0] != 'I' || b[1] != 'D' || b[2] != '3') return 0;
    return 10 + (((size_t)(b[6] & 0x7F) << 21) | ((size_t)(b[7] & 0x7F) << 14) |
                 ((size_t)(b[8] & 0x7F) << 7) | (size_t)(b[9] & 0x7F));
}


// ---------------------------------------------------------------------------
// HLS live playlist -> continuous byte stream. A small task downloads the segments into a
// ring buffer in PSRAM while the radio task decodes, so the TLS handshake for each new
// segment (1-3 s on this board) does not interrupt the sound. Supports "packed audio"
// segments (ID3 + ADTS AAC or MP3), as served by str.vov.gov.vn; not MPEG-TS.

static std::string ResolveUrl(const std::string& base, const std::string& ref) {
    if (ref.rfind("http://", 0) == 0 || ref.rfind("https://", 0) == 0) return ref;
    size_t p = base.find("://");
    size_t host_end = p == std::string::npos ? std::string::npos : base.find('/', p + 3);
    if (!ref.empty() && ref[0] == '/') {
        return (host_end == std::string::npos ? base : base.substr(0, host_end)) + ref;
    }
    std::string b = base.substr(0, base.find('?'));
    size_t slash = b.rfind('/');
    if (slash == std::string::npos || (host_end != std::string::npos && slash < host_end)) return b + "/" + ref;
    return b.substr(0, slash + 1) + ref;
}

static std::vector<std::string> PlaylistLines(const std::string& body) {
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos < body.size()) {
        size_t e = body.find('\n', pos);
        if (e == std::string::npos) e = body.size();
        std::string l = body.substr(pos, e - pos);
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (!l.empty()) lines.push_back(l);
        pos = e + 1;
    }
    return lines;
}

class HlsFeeder {
public:
    static std::shared_ptr<HlsFeeder> Start(const std::string& url) {
        auto f = std::shared_ptr<HlsFeeder>(new HlsFeeder(url));
        if (!f->Allocate()) return nullptr;
        auto* holder = new std::shared_ptr<HlsFeeder>(f);
        f->running_ = true;
        if (xTaskCreate(TaskEntry, "radio_hls", 7168, holder, 4, nullptr) != pdPASS) {
            f->running_ = false;
            delete holder;
            return nullptr;
        }
        return f;
    }
    ~HlsFeeder() {
        if (sb_) vStreamBufferDelete(sb_);
        if (storage_) heap_caps_free(storage_);
    }
    // >0 bytes read, 0 nothing yet (timeout), -1 the feed has ended
    int Read(uint8_t* buf, size_t n, int timeout_ms) {
        size_t got = xStreamBufferReceive(sb_, buf, n, pdMS_TO_TICKS(timeout_ms));
        if (got > 0) return (int)got;
        return (finished_ && xStreamBufferBytesAvailable(sb_) == 0) ? -1 : 0;
    }
    size_t Buffered() const { return xStreamBufferBytesAvailable(sb_); }
    size_t Capacity() const { return capacity_; }
    void Stop() { stop_ = true; }

private:
    explicit HlsFeeder(const std::string& url) : url_(url) {}

    bool Allocate() {
        for (size_t cap : {192 * 1024, 96 * 1024}) {
            storage_ = (uint8_t*)heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (storage_) {
                capacity_ = cap;
                sb_ = xStreamBufferCreateStatic(cap, 1, storage_, &sb_struct_);
                return sb_ != nullptr;
            }
        }
        ESP_LOGE(TAG, "HLS: no memory for the buffer");
        return false;
    }

    static void TaskEntry(void* arg) {
        auto* holder = static_cast<std::shared_ptr<HlsFeeder>*>(arg);
        (*holder)->Run();
        (*holder)->finished_ = true;
        (*holder)->running_ = false;
        delete holder;  // may free the feeder if the player already let go of it
        vTaskDelete(nullptr);
    }

    void Sleep(int ms) {
        for (int t = 0; t < ms && !stop_; t += 100) vTaskDelay(pdMS_TO_TICKS(100));
    }

    // Download one segment into the ring buffer. Returns false on a network error.
    bool FetchSegment(const std::string& url) {
        auto network = Board::GetInstance().GetNetwork();
        if (!network) return false;
        auto http = network->CreateHttp(1);
        http->SetHeader("User-Agent", "KenDev-Xiaozhi/1.0");
        if (auto opened = http->Open("GET", url); !opened) {
            ESP_LOGW(TAG, "HLS segment open failed: %s", opened.error().ToString().c_str());
            return false;
        }
        auto status = http->GetStatusCode();
        if (!status || *status != 200) {
            ESP_LOGW(TAG, "HLS segment HTTP %d", status ? *status : -1);
            http->Close();
            return false;
        }
        std::vector<char> buf(4096);
        bool ok = true;
        while (!stop_) {
            auto n = http->Read(buf.data(), buf.size());
            if (!n) {
                ok = false;
                break;
            }
            if (*n == 0) break;
            size_t off = 0;
            while (off < (size_t)*n && !stop_) {
                off += xStreamBufferSend(sb_, buf.data() + off, *n - off, pdMS_TO_TICKS(200));
            }
        }
        http->Close();
        return ok;
    }

    void Run() {
        std::string media_url = url_;
        int64_t last_seq = -1;
        int failures = 0;
        int64_t last_new = esp_timer_get_time();
        while (!stop_ && failures < 6) {
            if (esp_timer_get_time() - last_new > 60 * 1000000LL) {
                ESP_LOGW(TAG, "HLS: no new segment for a minute");
                break;
            }
            std::string body, err;
            if (!zero::HttpGetText(media_url, body, err)) {
                ESP_LOGW(TAG, "HLS playlist: %s", err.c_str());
                failures++;
                Sleep(2000);
                continue;
            }
            auto lines = PlaylistLines(body);
            body.clear();
            // Master playlist: follow the first variant
            bool is_master = false;
            for (size_t i = 0; i < lines.size(); i++) {
                if (lines[i].rfind("#EXT-X-STREAM-INF", 0) == 0) {
                    for (size_t j = i + 1; j < lines.size(); j++) {
                        if (lines[j][0] != '#') {
                            media_url = ResolveUrl(media_url, lines[j]);
                            is_master = true;
                            break;
                        }
                    }
                    break;
                }
            }
            if (is_master) {
                ESP_LOGI(TAG, "HLS media playlist: %s", media_url.c_str());
                continue;
            }
            int64_t seq = 0;
            int target = 10;
            std::vector<std::pair<int64_t, std::string>> segs;
            for (const auto& l : lines) {
                if (l.rfind("#EXT-X-MEDIA-SEQUENCE:", 0) == 0) seq = atoll(l.c_str() + 22);
                else if (l.rfind("#EXT-X-TARGETDURATION:", 0) == 0) target = atoi(l.c_str() + 22);
                else if (l[0] != '#') segs.push_back({seq++, ResolveUrl(media_url, l)});
            }
            if (segs.empty()) {
                failures++;
                Sleep(2000);
                continue;
            }
            if (last_seq >= 0 && segs.back().first + (int64_t)segs.size() < last_seq) {
                // The server restarted and counts from the beginning again
                ESP_LOGW(TAG, "HLS: sequence went back, joining again");
                last_seq = -1;
            }
            if (last_seq < 0) {
                // Join near the live edge: the last two segments
                last_seq = segs.size() > 2 ? segs[segs.size() - 3].first : segs.front().first - 1;
            }
            bool fetched = false;
            for (const auto& sg : segs) {
                if (stop_) break;
                if (sg.first <= last_seq) continue;
                if (FetchSegment(sg.second)) {
                    failures = 0;
                    last_new = esp_timer_get_time();
                } else {
                    failures++;
                }
                last_seq = sg.first;  // skip a broken segment rather than retry forever
                fetched = true;
            }
            if (!fetched) Sleep(std::max(1, target / 2) * 1000);
        }
        if (failures >= 6) ESP_LOGE(TAG, "HLS: giving up after repeated errors");
    }

    std::string url_;
    uint8_t* storage_ = nullptr;
    size_t capacity_ = 0;
    StreamBufferHandle_t sb_ = nullptr;
    StaticStreamBuffer_t sb_struct_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> finished_{false};
    std::atomic<bool> running_{false};
};

// `position` returns how far into the file playback got, in bytes.
// `chained`: started right after another track, not by a voice command.
RadioPlayer::EndReason RadioPlayer::Run(bool chained, size_t& position) {
    std::string url, name, hint;
    size_t offset;
    std::function<void(size_t)> on_progress;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        url = track_.url;
        name = track_.name;
        hint = track_.codec;
        offset = track_.offset;
        on_progress = track_.on_progress;
    }
    position = offset;
    ESP_LOGI(TAG, "Play %s (%s)", name.c_str(), url.c_str());

    auto& app = Application::GetInstance();
    auto* codec = Board::GetInstance().GetAudioCodec();
    auto network = Board::GetInstance().GetNetwork();
    if (codec == nullptr || network == nullptr) return EndReason::kFailed;

    // When started from a voice command the assistant is still talking: wait until the
    // conversation ends (device idle), then connect and play. Stop only when a NEW
    // conversation starts.
    // The model does not always end the conversation after starting the radio: the device
    // then stays in "listening" and the radio never starts. Once the assistant has finished
    // its reply (state back to listening for ~1 s), end the conversation ourselves. Only
    // close while still listening (ToggleChatState() would abort speech that started in
    // between), and try again if the device is still listening a few seconds later.
    int listening_ticks = 0;
    int close_attempts = 0;
    for (int i = 0; !stop_requested_; i++) {
        DeviceState st = app.GetDeviceState();
        if (st == kDeviceStateIdle) break;
        // Between two episodes a busy device means that the user has just called the assistant
        if (chained) return EndReason::kInterrupted;
        if (i > 1200) {  // ~2 minutes
            ESP_LOGW(TAG, "Device never became idle (state %d), giving up", (int)st);
            return EndReason::kFailed;
        }
        listening_ticks = st == kDeviceStateListening ? listening_ticks + 1 : 0;
        if (listening_ticks >= 10 && close_attempts < 5) {
            ESP_LOGI(TAG, "Ending the conversation so the radio can play (attempt %d)", close_attempts + 1);
            app.EndConversationIfListening();
            close_attempts++;
            listening_ticks = -20;  // give it ~3 s before trying again
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGI(TAG, "Device idle, connecting to the stream");
    if (stop_requested_) return EndReason::kStopped;
    if (SleepDue()) return EndReason::kSleep;

    const bool hls = url.find(".m3u8") != std::string::npos;
    std::unique_ptr<Http> http;
    std::shared_ptr<HlsFeeder> feeder;
    bool ok = false;
    std::string ctype;
    if (hls) {
        feeder = HlsFeeder::Start(url);
        ok = feeder != nullptr;
        // Pre-buffer ~3 s (or wait up to 20 s) so the first handshakes do not stutter
        for (int i = 0; ok && i < 200 && !stop_requested_ && feeder->Buffered() < 96 * 1024; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (app.GetDeviceState() != kDeviceStateIdle) {  // the user called the assistant
                feeder->Stop();
                return EndReason::kInterrupted;
            }
        }
        if (ok && feeder->Buffered() == 0) {
            ESP_LOGE(TAG, "HLS: no data received");
            ok = false;
        }
    }
    for (int hop = 0; !hls && hop < 4 && !ok; hop++) {
        http = network->CreateHttp(1);
        http->SetHeader("Icy-MetaData", "0");
        http->SetHeader("User-Agent", "KenDev-Xiaozhi/1.0");
        if (offset > 0) http->SetHeader("Range", "bytes=" + std::to_string(offset) + "-");
        if (auto opened = http->Open("GET", url); !opened) {
            ESP_LOGE(TAG, "Open failed: %s", opened.error().ToString().c_str());
            // Some servers (stream.vovmedia.vn) reject the TLS handshake on this firmware.
            // Public streams: retry once over plain HTTP.
            if (url.rfind("https://", 0) == 0) {
                url = "http://" + url.substr(8);
                ESP_LOGW(TAG, "Retrying without TLS: %s", url.c_str());
                continue;
            }
            break;
        }
        auto status = http->GetStatusCode();
        int code = status ? *status : -1;
        ctype = http->GetResponseHeader("Content-Type");
        ESP_LOGI(TAG, "HTTP %d, Content-Type: %s", code, ctype.c_str());
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            std::string loc = http->GetResponseHeader("Location");
            if (loc.empty()) loc = http->GetResponseHeader("location");
            http->Close();
            if (loc.empty()) break;
            if (loc[0] == '/') {  // relative: keep scheme://host
                size_t p = url.find("://");
                size_t h = p == std::string::npos ? std::string::npos : url.find('/', p + 3);
                loc = (h == std::string::npos ? url : url.substr(0, h)) + loc;
            }
            ESP_LOGI(TAG, "Redirect -> %s", loc.c_str());
            url = loc;
            continue;
        }
        if (code == 416 && offset > 0) {  // resuming at the very end of the file
            http->Close();
            return EndReason::kCompleted;
        }
        if (code != 200 && code != 206) {
            ESP_LOGE(TAG, "Bad HTTP status %d", code);
            break;
        }
        if (offset > 0 && code == 200) {
            ESP_LOGW(TAG, "Server ignores Range: playing from the start");
            offset = 0;
        }
        ok = true;
    }
    if (!ok) {
        if (feeder) feeder->Stop();
        app.Schedule([name]() {
            auto display = Board::GetInstance().GetDisplay();
            if (display) display->ShowNotification(("Không mở được: " + name).c_str(), 3000);
        });
        if (http) http->Close();
        return stop_requested_ ? EndReason::kStopped : EndReason::kFailed;
    }

    StreamCodec kind = CodecFromText(ctype);
    if (kind == StreamCodec::kUnknown) kind = CodecFromText(hint);

    size_t read_total = 0;
    bool read_error = false;
    // Read in short waits: with the default 30 s timeout a stalled server would keep the player
    // from noticing that the user called the assistant or asked to stop.
    static const int64_t kStallUs = 20 * 1000000LL;
    int64_t last_data = esp_timer_get_time();
    if (http) http->SetTimeout(1000);
    // >0 bytes, 0 nothing yet, -1 end of stream / error
    auto read_some = [&](uint8_t* buf, size_t n) -> int {
        if (feeder) return feeder->Read(buf, n, 500);
        auto r = http->Read(reinterpret_cast<char*>(buf), n);
        if (!r && r.error().code == NetworkErrc::Timeout && esp_timer_get_time() - last_data < kStallUs) {
            return 0;
        }
        if (!r) {
            ESP_LOGE(TAG, "Read failed: %s", r.error().ToString().c_str());
            read_error = true;
            return -1;
        }
        read_total += (size_t)*r;
        last_data = esp_timer_get_time();
        return *r > 0 ? (int)*r : -1;
    };
    auto close_source = [&]() {
        if (feeder) feeder->Stop();
        if (http) http->Close();
    };

    std::vector<uint8_t> acc;
    acc.reserve(8192);
    std::vector<uint8_t> in(2048);
    // Fill a little to detect the format if headers did not say, and to skip ID3
    for (int tries = 0; !stop_requested_ && acc.size() < 4096 && tries < 40;) {
        int n = read_some(in.data(), in.size());
        if (n < 0) break;
        if (n == 0) {
            tries++;
            continue;
        }
        acc.insert(acc.end(), in.begin(), in.begin() + n);
    }
    size_t id3 = Id3Length(acc);
    if (id3 > 0 && id3 <= acc.size()) {
        acc.erase(acc.begin(), acc.begin() + id3);
    } else if (id3 > acc.size() && id3 < 4 * 1024 * 1024) {
        // Podcast MP3 files often start with a large ID3 tag (cover art): skip it, otherwise
        // the JPEG bytes look like a stream of broken MP3 frames
        size_t left = id3 - acc.size();
        acc.clear();
        while (left > 0 && !stop_requested_) {
            int n = read_some(in.data(), std::min(in.size(), left));
            if (n < 0) break;
            left -= (size_t)n;
        }
        for (int tries = 0; !stop_requested_ && acc.size() < 4096 && tries < 40;) {
            int n = read_some(in.data(), in.size());
            if (n < 0) break;
            if (n == 0) {
                tries++;
                continue;
            }
            acc.insert(acc.end(), in.begin(), in.begin() + n);
        }
        ESP_LOGI(TAG, "Skipped a %u KB ID3 tag", (unsigned)(id3 / 1024));
    }
    // In the middle of a file (resumed podcast) the codec is known and the data starts mid-frame
    StreamCodec sniffed = offset > 0 ? kind : SniffCodec(acc);
    if (sniffed != StreamCodec::kUnknown && sniffed != kind) {
        ESP_LOGW(TAG, "Header says %d, data looks like %d: using data", (int)kind, (int)sniffed);
        kind = sniffed;
    }
    if (kind == StreamCodec::kUnknown) {
        ESP_LOGE(TAG, "Unsupported stream format (Content-Type '%s')", ctype.c_str());
        app.Schedule([]() {
            auto display = Board::GetInstance().GetDisplay();
            if (display) display->ShowNotification("Định dạng đài không hỗ trợ", 3000);
        });
        close_source();
        return stop_requested_ ? EndReason::kStopped : EndReason::kFailed;
    }
    const bool is_mp3 = kind == StreamCodec::kMp3;
    ESP_LOGI(TAG, "Stream codec: %s", is_mp3 ? "MP3" : "AAC");

    void* dec = nullptr;
    esp_audio_err_t oret;
    if (is_mp3) {
        oret = esp_mp3_dec_open(nullptr, 0, &dec);
    } else {
        esp_aac_dec_cfg_t cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
        cfg.aac_plus_enable = true;
        oret = esp_aac_dec_open(&cfg, sizeof(cfg), &dec);
    }
    if (oret != ESP_AUDIO_ERR_OK || dec == nullptr) {
        ESP_LOGE(TAG, "Decoder open failed (%d)", (int)oret);
        close_source();
        return EndReason::kFailed;
    }
    auto frame_len = is_mp3 ? Mp3FrameLength : AdtsFrameLength;
    const size_t min_header = is_mp3 ? 4 : 7;
    auto decode = [&](esp_audio_dec_in_raw_t* raw, esp_audio_dec_out_frame_t* f, esp_audio_dec_info_t* info) {
        return is_mp3 ? esp_mp3_dec_decode(dec, raw, f, info) : esp_aac_dec_decode(dec, raw, f, info);
    };

    app.Schedule([name, podcast = podcast_.load()]() {
        auto display = Board::GetInstance().GetDisplay();
        if (display) display->ShowNotification(((podcast ? "Podcast: " : "Radio: ") + name).c_str(), 3000);
    });

    app.GetAudioService().KeepOutputAlive();
    std::vector<uint8_t> pcm(8192);
    std::vector<int16_t> out;
    const int out_rate = codec->output_sample_rate();
    double resample_pos = 0;  // fractional read position carried across frames
    int16_t last_sample = 0;
    int errors = 0;
    bool synced = false;
    // Diagnostics (one line every ~5 s in the device log)
    size_t total_bytes = acc.size();
    int frames_found = 0, frames_ok = 0;
    int last_rate = 0, last_ch = 0;
    int64_t last_report = esp_timer_get_time();
    int64_t last_progress = last_report;
    int64_t last_spectrum = 0;
    window_.clear();

    EndReason reason = EndReason::kStopped;
    bool first = true;
    bool give_up = false;
    while (!stop_requested_ && !give_up) {
        // acc starts at the first byte that has not been decoded yet
        position = offset + read_total - std::min(read_total, acc.size());
        if (SleepDue()) {
            reason = EndReason::kSleep;
            break;
        }
        // The assistant needs the speaker/mic: stop the radio
        DeviceState st = app.GetDeviceState();
        if (st == kDeviceStateListening || st == kDeviceStateSpeaking || st == kDeviceStateConnecting) {
            ESP_LOGI(TAG, "Stopping radio: assistant active");
            reason = EndReason::kInterrupted;
            break;
        }

        if (!first) {
            int n = read_some(in.data(), in.size());
            if (n < 0) {
                ESP_LOGW(TAG, "Stream ended%s", read_error ? " (connection lost)" : "");
                reason = frames_ok == 0 ? EndReason::kFailed
                         : read_error   ? EndReason::kDropped
                                        : EndReason::kCompleted;
                break;
            }
            if (n == 0) {
                // No data yet: check the device state again. Keep the amplifier on, so that it is
                // not being switched off at the moment the sound comes back.
                app.GetAudioService().KeepOutputAlive();
                continue;
            }
            acc.insert(acc.end(), in.begin(), in.begin() + n);
            total_bytes += n;
        }
        first = false;
        if (esp_timer_get_time() - last_report > 5000000) {
            last_report = esp_timer_get_time();
            ESP_LOGI(TAG, "diag: %u KB read, frames %d, decoded %d, errors %d, %d Hz x%d -> %d Hz",
                     (unsigned)(total_bytes / 1024), frames_found, frames_ok, errors, last_rate, last_ch,
                     out_rate);
        }
        if (on_progress && esp_timer_get_time() - last_progress > 180 * 1000000LL) {
            last_progress = esp_timer_get_time();
            on_progress(position);
        }

        size_t pos = 0;
        while (pos + min_header <= acc.size()) {
            size_t flen = frame_len(&acc[pos], acc.size() - pos);
            if (flen == 0) {  // resync
                synced = false;
                pos++;
                continue;
            }
            if (!synced) {
                // Avoid false sync words: the next frame header must be valid too
                if (pos + flen + min_header > acc.size()) break;  // need more data
                if (frame_len(&acc[pos + flen], acc.size() - pos - flen) == 0) {
                    pos++;
                    continue;
                }
                synced = true;
            }
            if (pos + flen > acc.size()) break;  // need more data
            frames_found++;

            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = &acc[pos];
            raw.len = flen;
            esp_audio_dec_out_frame_t frame = {};
            frame.buffer = pcm.data();
            frame.len = pcm.size();
            esp_audio_dec_info_t info = {};
            esp_audio_err_t ret = decode(&raw, &frame, &info);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                pcm.resize(frame.needed_size);
                continue;  // retry same frame with a bigger buffer
            }
            pos += flen;
            if (ret != ESP_AUDIO_ERR_OK || frame.decoded_size == 0 || info.sample_rate == 0) {
                if (errors < 5) {
                    ESP_LOGW(TAG, "Decode issue: ret=%d decoded=%u rate=%d ch=%d", (int)ret,
                             (unsigned)frame.decoded_size, (int)info.sample_rate, (int)info.channel);
                }
                // HE-AAC / MP3 bit reservoir may need a few frames before producing audio:
                // only give up when nothing at all has been decoded
                if (++errors > 200 && frames_ok == 0) {
                    ESP_LOGE(TAG, "Too many decode errors");
                    reason = EndReason::kFailed;
                    give_up = true;
                    break;
                }
                continue;
            }

            frames_ok++;
            last_rate = info.sample_rate;
            last_ch = info.channel;
            if (frames_ok == 1) {
                ESP_LOGI(TAG, "First audio: %d Hz, %d ch, %u bytes/frame", (int)info.sample_rate,
                         (int)info.channel, (unsigned)frame.decoded_size);
            }
            // Downmix to mono and resample (linear) to the codec output rate
            const int16_t* s = reinterpret_cast<const int16_t*>(pcm.data());
            int ch = info.channel > 0 ? info.channel : 1;
            size_t frames = frame.decoded_size / (2 * ch);
            double step = (double)info.sample_rate / out_rate;
            out.clear();
            while (resample_pos < (double)frames) {
                size_t i = (size_t)resample_pos;
                double frac = resample_pos - (double)i;
                int a = 0, b = 0;
                for (int c = 0; c < ch; c++) {
                    b += s[i * ch + c];
                    a += (i == 0 ? last_sample : s[(i - 1) * ch + c]);
                }
                a /= ch;
                b /= ch;
                out.push_back((int16_t)(a + (b - a) * frac));
                resample_pos += step;
            }
            resample_pos -= (double)frames;
            if (frames > 0) {
                int v = 0;
                for (int c = 0; c < ch; c++) v += s[(frames - 1) * ch + c];
                last_sample = (int16_t)(v / ch);
            }

            if (!out.empty()) {
                int64_t now = esp_timer_get_time();
                if (now - last_spectrum > 80000) {
                    last_spectrum = now;
                    UpdateSpectrum(out, out_rate);
                }
                int64_t sleep_at = sleep_at_us_;
                if (sleep_at != 0 && sleep_at - now < kFadeUs) {
                    float gain = std::max<int64_t>(sleep_at - now, 0) / (float)kFadeUs;
                    for (auto& v : out) v = (int16_t)(v * gain);
                }
                app.GetAudioService().KeepOutputAlive();
                codec->OutputData(out);
                audible_ = true;
            }
        }
        if (pos > 0) acc.erase(acc.begin(), acc.begin() + pos);
        if (acc.size() > 64 * 1024) acc.clear();  // garbage, start over
    }

    close_source();
    if (is_mp3) esp_mp3_dec_close(dec);
    else esp_aac_dec_close(dec);
    ESP_LOGI(TAG, "Radio stopped (%u KB, %d frames decoded)", (unsigned)(total_bytes / 1024), frames_ok);
    return reason;
}

// ---------------------------------------------------------------------------
// Radio Browser directory (community-run, free, no key). API docs: https://api.radio-browser.info
// The project asks clients to send a descriptive User-Agent and to spread load over its servers.

static const char* kRbHosts[] = {
    "de1.api.radio-browser.info",
    "de2.api.radio-browser.info",
    "fi1.api.radio-browser.info",
    "all.api.radio-browser.info",
};

static bool RbGet(std::string& host_cache, const std::string& path, std::string& body, std::string& error) {
    std::vector<std::string> hosts;
    if (!host_cache.empty()) hosts.push_back(host_cache);
    for (const char* h : kRbHosts) {
        if (host_cache != h) hosts.push_back(h);
    }
    for (const auto& h : hosts) {
        for (const char* scheme : {"https://", "http://"}) {
            if (zero::HttpGetText(std::string(scheme) + h + path, body, error)) {
                host_cache = h;
                return true;
            }
            ESP_LOGW(TAG, "Radio Browser %s%s: %s", scheme, h.c_str(), error.c_str());
        }
    }
    return false;
}

static bool IsPlaylistUrl(const std::string& u) {
    std::string l;
    for (char c : u) l += (char)tolower((unsigned char)c);
    size_t q = l.find('?');
    if (q != std::string::npos) l.resize(q);
    auto ends = [&l](const char* ext) {
        size_t n = strlen(ext);
        return l.size() >= n && l.compare(l.size() - n, n, ext) == 0;
    };
    return ends(".m3u") || ends(".m3u8") || ends(".pls") || ends(".asx") || ends(".xspf");
}

static std::string JStr(cJSON* o, const char* key) {
    cJSON* v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

static int JInt(cJSON* o, const char* key) {
    cJSON* v = cJSON_GetObjectItem(o, key);
    return cJSON_IsNumber(v) ? v->valueint : 0;
}

bool RadioPlayer::SearchStations(const std::string& query, bool vietnam_only, std::vector<FoundStation>& out,
                                 std::string& error) {
    out.clear();
    const std::string q = zero::UrlEncode(query);
    const std::string base =
        "/json/stations/search?hidebroken=true&order=clickcount&reverse=true&limit=25";
    std::vector<std::string> filters;
    if (vietnam_only) {
        filters = {"&countrycode=VN", "&language=vietnamese"};
    } else {
        filters = {""};
    }
    std::vector<std::string> fields;
    if (query.empty()) {
        fields = {""};
    } else {
        fields = {"&name=" + q, "&tag=" + q};
    }

    std::string host;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        host = api_host_;
    }
    bool any_answer = false;
    for (const auto& field : fields) {
        for (const auto& filter : filters) {
            std::string body;
            if (!RbGet(host, base + field + filter, body, error)) continue;
            any_answer = true;
            cJSON* arr = cJSON_Parse(body.c_str());
            body.clear();
            if (!cJSON_IsArray(arr)) {
                cJSON_Delete(arr);
                continue;
            }
            cJSON* it = nullptr;
            cJSON_ArrayForEach(it, arr) {
                if (out.size() >= 8) break;
                FoundStation s;
                s.codec = JStr(it, "codec");
                for (auto& c : s.codec) c = (char)toupper((unsigned char)c);
                if (s.codec != "MP3" && s.codec != "AAC" && s.codec != "AAC+") continue;
                if (JInt(it, "hls") != 0 || JInt(it, "lastcheckok") != 1) continue;
                // Prefer the station's own URL: url_resolved is cached by the directory and can
                // hold an expired token (seen with zeno.fm), while the original URL redirects to
                // a fresh one. Playlists (.m3u/.pls) need the resolved stream URL instead.
                s.url = JStr(it, "url");
                if (s.url.empty() || IsPlaylistUrl(s.url)) s.url = JStr(it, "url_resolved");
                if (s.url.empty() || IsPlaylistUrl(s.url)) continue;
                s.bitrate = JInt(it, "bitrate");
                if (s.bitrate > 320) continue;
                s.uuid = JStr(it, "stationuuid");
                bool dup = false;
                for (const auto& o : out) dup = dup || o.uuid == s.uuid || o.url == s.url;
                if (dup) continue;
                s.name = JStr(it, "name");
                s.tags = JStr(it, "tags");
                zero::ClipUtf8(s.tags, 60);
                s.country = JStr(it, "countrycode");
                out.push_back(std::move(s));
            }
            cJSON_Delete(arr);
            if (out.size() >= 8) break;
        }
        if (!out.empty()) break;  // name matches found: no need for the tag search
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        api_host_ = host;
        last_results_ = out;
    }
    if (!any_answer) {
        if (error.empty()) error = "Radio Browser không phản hồi";
        return false;
    }
    error.clear();
    return true;
}

void RadioPlayer::RegisterTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.radio.play",
        "Phát radio VOV trực tuyến. Dùng khi người dùng nói 'mở radio', 'nghe đài', 'mở VOV giao thông'.\n"
        "Radio tự dừng khi người dùng gọi trợ lý; muốn nghe tiếp thì gọi lại tool này.\n"
        "Args:\n"
        "  station: VOV1 (thời sự, mặc định), VOV2 (văn hóa), VOV3 (âm nhạc), VOV5 (đối ngoại),\n"
        "           VOV_GT_HN (giao thông Hà Nội), VOV_GT_HCM (giao thông TP.HCM), VOV_MEKONG",
        PropertyList({Property("station", kPropertyTypeString, "VOV1")}),
        [this](const PropertyList& p) -> ReturnValue {
            std::string key = p["station"].value<std::string>();
            if (!Play(key)) {
                return "{\"success\": false, \"message\": \"Không có kênh này. Dùng self.radio.list để xem danh sách.\"}";
            }
            return "{\"success\": true, \"message\": \"Đang mở " + CurrentName() +
                   ". Hãy nói ngắn gọn rồi kết thúc hội thoại để radio phát.\"}";
        });

    mcp.AddTool("self.radio.stop", "Tắt radio hoặc đài nhạc đang phát.", PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            Stop();
            SetSleepTimer(0, false);
            std::lock_guard<std::mutex> lock(mutex_);
            interrupted_us_ = 0;
            return true;
        });

    mcp.AddTool("self.audio.sleep_timer",
        "Hẹn giờ TẮT radio / nhạc / podcast (khác self.timer là hẹn giờ đổ chuông).\n"
        "Dùng khi người dùng nói 'nửa tiếng nữa thì tắt', 'hết truyện này thì tắt', 'bỏ hẹn giờ tắt'.\n"
        "Nếu đang nghe dở thì thiết bị tự phát tiếp sau khi hẹn, không cần gọi lại tool phát.\n"
        "Args:\n"
        "  minutes: số phút nữa thì tắt; 0 = bỏ hẹn giờ\n"
        "  after_episode: true = tắt khi hết tập podcast đang nghe (để minutes = 0)",
        PropertyList({Property("minutes", kPropertyTypeInteger, 0, 0, 600),
                      Property("after_episode", kPropertyTypeBoolean, false)}),
        [this](const PropertyList& p) -> ReturnValue {
            int minutes = p["minutes"].value<int>();
            bool after = p["after_episode"].value<bool>();
            SetSleepTimer(minutes, after);
            bool playing = IsPlaying() || ContinueInterrupted();
            std::string msg = minutes > 0 ? "Sẽ tắt sau " + std::to_string(minutes) + " phút."
                              : after     ? "Sẽ tắt khi hết tập này."
                                          : "Đã bỏ hẹn giờ tắt.";
            msg += playing ? " Đang phát tiếp, nói thật ngắn rồi kết thúc hội thoại." : " Hiện chưa phát gì.";
            return "{\"success\": true, \"message\": \"" + msg + "\"}";
        });

    mcp.AddTool("self.radio.list", "Danh sách kênh VOV có sẵn.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            cJSON* arr = cJSON_CreateArray();
            for (const auto& s : kStations) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "station", s.key);
                cJSON_AddStringToObject(o, "name", s.name);
                cJSON_AddItemToArray(arr, o);
            }
            return arr;
        });

    mcp.AddTool("self.music.search_radio",
        "Tìm đài phát nhạc trực tuyến trong danh bạ công khai Radio Browser (miễn phí, hợp lệ).\n"
        "Dùng khi người dùng muốn nghe nhạc, nhạc Việt, bolero, nhạc trẻ, nhạc không lời, lo-fi, jazz...\n"
        "Thiết bị KHÔNG phát được bài hát cụ thể theo tên (không có nguồn nhạc bản quyền); "
        "hãy nói rõ điều đó và đề nghị mở một đài nhạc cùng thể loại.\n"
        "Args:\n"
        "  query: từ khoá ngắn, KHÔNG dấu, tên đài hoặc thể loại (vd. 'bolero', 'nhac tre', 'pop', "
        "'lofi', 'jazz', 'classical', 'VOH', 'Ha Noi'). Để trống để lấy các đài Việt phổ biến.\n"
        "  vietnam: true = chỉ đài ở Việt Nam hoặc nói tiếng Việt (mặc định); false = toàn thế giới.\n"
        "Kết quả có 'index'; gọi self.music.play_radio với index đó để phát.",
        PropertyList({Property("query", kPropertyTypeString, std::string("")), Property("vietnam", kPropertyTypeBoolean, true)}),
        [this](const PropertyList& p) -> ReturnValue {
            std::vector<FoundStation> found;
            std::string err;
            if (!SearchStations(p["query"].value<std::string>(), p["vietnam"].value<bool>(), found, err)) {
                return "{\"success\": false, \"message\": \"Không kết nối được danh bạ đài: " + err + "\"}";
            }
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON* arr = cJSON_AddArrayToObject(root, "stations");
            for (size_t i = 0; i < found.size(); i++) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "index", (double)(i + 1));
                cJSON_AddStringToObject(o, "name", found[i].name.c_str());
                cJSON_AddStringToObject(o, "tags", found[i].tags.c_str());
                cJSON_AddStringToObject(o, "country", found[i].country.c_str());
                cJSON_AddNumberToObject(o, "kbps", found[i].bitrate);
                cJSON_AddItemToArray(arr, o);
            }
            if (found.empty()) {
                cJSON_AddStringToObject(root, "message",
                                        "Không thấy đài phù hợp. Thử từ khoá khác (tiếng Anh, không dấu) hoặc vietnam=false.");
            }
            return root;
        });

    mcp.AddTool("self.music.play_radio",
        "Phát một đài nhạc tìm được bằng self.music.search_radio.\n"
        "Args:\n"
        "  index: số thứ tự trong kết quả tìm kiếm gần nhất (1, 2, ...). 0 = tự tìm theo query và mở đài đầu tiên.\n"
        "  query: từ khoá (chỉ dùng khi index = 0), cùng quy tắc như search_radio; trống = đài nhạc Việt phổ biến.\n"
        "Đài tự dừng khi người dùng gọi trợ lý; hãy trả lời thật ngắn rồi kết thúc hội thoại để nhạc phát.",
        PropertyList({Property("index", kPropertyTypeInteger, 0, 0, 20), Property("query", kPropertyTypeString, std::string(""))}),
        [this](const PropertyList& p) -> ReturnValue {
            int index = p["index"].value<int>();
            FoundStation pick;
            bool have = false;
            if (index > 0) {
                std::lock_guard<std::mutex> lock(mutex_);
                if ((size_t)index <= last_results_.size()) {
                    pick = last_results_[index - 1];
                    have = true;
                }
            }
            if (!have) {
                std::vector<FoundStation> found;
                std::string err;
                std::string q = p["query"].value<std::string>();
                if (!SearchStations(q.empty() ? "music" : q, true, found, err) || found.empty()) {
                    if (!SearchStations(q.empty() ? "music" : q, false, found, err) || found.empty()) {
                        return "{\"success\": false, \"message\": \"Không tìm được đài phù hợp.\"}";
                    }
                }
                pick = found[0];
            }
            // Courtesy click count for the directory. Its answer is not used: the URL it returns
            // may be the cached one with an expired token.
            if (!pick.uuid.empty()) {
                std::string body, err, host;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    host = api_host_;
                }
                if (!host.empty()) zero::HttpGetText("https://" + host + "/json/url/" + pick.uuid, body, err);
            }
            if (!PlayUrl(pick.url, pick.name, pick.codec)) {
                return "{\"success\": false, \"message\": \"Không mở được đài.\"}";
            }
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON_AddStringToObject(root, "station", pick.name.c_str());
            cJSON_AddStringToObject(root, "message",
                                    "Đang mở đài. Nói thật ngắn rồi kết thúc hội thoại để nhạc phát.");
            return root;
        });
}
