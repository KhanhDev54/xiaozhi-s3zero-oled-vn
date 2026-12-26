#ifndef ZERO_RADIO_PLAYER_H
#define ZERO_RADIO_PLAYER_H

// Internet radio player (shared by the Zero OLED and ES3C28P firmwares).
// - Built-in VOV stations (AAC/ADTS).
// - Vietnamese / worldwide music stations found at run time in the public
//   Radio Browser directory (https://www.radio-browser.info), MP3 or AAC streams.
// Decodes with esp_audio_codec (AAC + MP3), downmixes to mono, resamples to the
// codec output rate and writes to the codec. Stops when the user talks to the assistant.
// Tracks (podcast episodes) can start at a byte offset and be followed by another track.
// MCP tools: self.radio.play / stop / list, self.music.search_radio / play_radio,
//            self.audio.sleep_timer

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

class RadioPlayer {
public:
    static RadioPlayer& GetInstance() {
        static RadioPlayer instance;
        return instance;
    }

    struct FoundStation {
        std::string uuid;
        std::string name;
        std::string url;
        std::string codec;  // "MP3", "AAC", "AAC+"
        std::string tags;
        std::string country;
        int bitrate = 0;
    };

    // Why a track ended
    enum class EndReason {
        kFailed,       // never produced any audio
        kDropped,      // connection lost in the middle
        kCompleted,    // played to the end
        kInterrupted,  // the user started talking to the assistant
        kStopped,      // Stop() was called
        kSleep,        // the sleep timer fired
    };

    struct Track {
        std::string url;
        std::string name;
        std::string codec;  // "MP3", "AAC" or "" (detect)
        size_t offset = 0;  // start position in bytes (HTTP Range)
        bool podcast = false;
        // Called every few minutes with the current byte position.
        std::function<void(size_t position)> on_progress;
        // Called on the player task when the track ends. Fill `next` and return true to go on
        // with another track. Must not call PlayTrack()/Stop().
        std::function<bool(EndReason reason, size_t position, Track& next)> on_end;
    };

    void RegisterTools();
    bool Play(const std::string& station_key);
    // Play any MP3/AAC stream. codec_hint: "MP3", "AAC" or "" (detect).
    bool PlayUrl(const std::string& url, const std::string& name, const std::string& codec_hint = "");
    bool PlayTrack(const Track& track);
    void Stop();
    // Go on with what the current conversation interrupted. False if there is nothing recent.
    bool ContinueInterrupted();
    bool StopRequested() const { return stop_requested_; }

    // Sleep timer: stop playing after some minutes (0 = off) or at the end of the current episode.
    void SetSleepTimer(int minutes, bool after_track);
    int SleepMinutesLeft() const;  // 0 = no timer
    // True (once) if playback should stop now that a track has ended.
    bool ConsumeStopAfterTrack() { return stop_after_track_.exchange(false); }

    // Spectrum of the audio being played, for the OLED: one level (0..100) per band.
    static constexpr int kBands = 16;
    bool IsAudible() const { return audible_; }
    bool IsPodcast() const { return podcast_; }
    void GetSpectrum(uint8_t (&levels)[kBands]) const;

    bool IsPlaying() const { return playing_; }
    std::string CurrentName();

    // Search the Radio Browser directory. vietnam_only: stations in Vietnam or in Vietnamese.
    bool SearchStations(const std::string& query, bool vietnam_only, std::vector<FoundStation>& out,
                        std::string& error);

    // Station list for the on-screen FM app
    static int StationCount();
    static const char* StationKey(int i);
    static const char* StationName(int i);

private:
    RadioPlayer() = default;
    static void TaskEntry(void* arg);
    void TaskLoop();
    EndReason Run(bool chained, size_t& position);
    bool SleepDue();
    bool WaitUnlessStopped(int ms);
    void UpdateSpectrum(const std::vector<int16_t>& pcm, int rate);

    std::mutex mutex_;
    Track track_;             // what is playing, or what was played last
    int64_t interrupted_us_ = 0;  // when the assistant interrupted track_ (0 = it did not)
    std::vector<FoundStation> last_results_;
    std::string api_host_;  // Radio Browser server that answered last
    std::atomic<bool> playing_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> task_running_{false};
    std::atomic<bool> audible_{false};
    std::atomic<bool> podcast_{false};
    std::atomic<bool> stop_after_track_{false};
    int64_t stop_after_set_us_ = 0;      // when stop_after_track_ was asked for
    std::atomic<int64_t> ended_us_{0};  // when playback last ended
    std::atomic<int64_t> sleep_at_us_{0};
    std::atomic<uint8_t> levels_[kBands] = {};
    std::vector<int16_t> window_;  // latest samples, analysed by UpdateSpectrum()
};

#endif  // ZERO_RADIO_PLAYER_H
