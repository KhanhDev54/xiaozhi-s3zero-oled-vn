#ifndef ZERO_PODCAST_PLAYER_H
#define ZERO_PODCAST_PLAYER_H

// Podcasts (e.g. Vietnamese fairy tales read aloud) for the Zero board.
// - Finds shows in the public Apple Podcasts search API (no key).
// - Reads the show's RSS feed and plays MP3 episodes through RadioPlayer.
// - Goes on with the next episode by itself and remembers the position (NVS), so a story can be
//   resumed after talking to the assistant or after a power cut.
// MCP tools: self.podcast.search / episodes / play / next / resume

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "radio_player.h"

class PodcastPlayer {
public:
    static PodcastPlayer& GetInstance() {
        static PodcastPlayer instance;
        return instance;
    }
    void RegisterTools();

private:
    struct Show {
        std::string name;
        std::string author;
        std::string feed;
        int episodes = 0;
    };
    // Titles and URLs of all episodes sit in one block. As separate strings (under 1 KB each)
    // they would take 20-30 KB of the scarce internal RAM; a large block goes to PSRAM.
    struct EpisodeList {
        struct Entry {
            uint32_t title;
            uint32_t url;
        };
        std::string text;  // zero-terminated strings
        std::vector<Entry> entries;

        int size() const { return (int)entries.size(); }
        const char* title(int i) const { return text.c_str() + entries[i].title; }
        const char* url(int i) const { return text.c_str() + entries[i].url; }
        void Add(const std::string& title, const std::string& url);
    };

    // What is playing (kept in NVS together with the byte position)
    struct Item {
        std::string feed;
        std::string title;
        std::string url;
        bool forward = false;  // true: go from older to newer episodes (stories in parts)
    };
    struct Playback {
        Item item;
        bool chained = false;  // started automatically after another episode
        int retries = 0;
        int skipped = 0;
        size_t last_drop = 0;
    };

    PodcastPlayer() = default;
    bool Search(const std::string& query, std::string& error);
    bool LoadShow(int show_index, std::string& error);
    bool LoadFeed(const std::string& feed, bool on_player_task, std::string& error);
    bool PlayEpisode(int episode_index, bool forward, std::string& error);
    bool PlayItem(const Item& item, size_t position, std::string& error);
    bool NextItem(const Item& item, bool on_player_task, Item& next, std::string& error);
    RadioPlayer::Track MakeTrack(std::shared_ptr<Playback> playback, size_t position);
    bool OnTrackEnd(Playback& done, RadioPlayer::EndReason reason, size_t position, RadioPlayer::Track& next);
    static void SaveItem(const Item& item, size_t position);
    static bool LoadItem(Item& item, size_t& position);

    std::mutex mutex_;
    std::vector<Show> shows_;
    std::string loaded_feed_;  // feed that episodes_ came from
    EpisodeList episodes_;
};

#endif  // ZERO_PODCAST_PLAYER_H
