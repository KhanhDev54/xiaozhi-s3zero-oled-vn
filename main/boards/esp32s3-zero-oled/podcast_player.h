#ifndef ZERO_PODCAST_PLAYER_H
#define ZERO_PODCAST_PLAYER_H

// Podcasts (e.g. Vietnamese fairy tales read aloud) for the Zero board.
// - Finds shows in the public Apple Podcasts search API (no key).
// - Reads the show's RSS feed and plays MP3 episodes through RadioPlayer.
// MCP tools: self.podcast.search / episodes / play / next

#include <mutex>
#include <string>
#include <vector>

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
    struct Episode {
        std::string title;
        std::string url;
    };

    PodcastPlayer() = default;
    bool Search(const std::string& query, std::string& error);
    bool LoadFeed(int show_index, std::string& error);
    bool PlayEpisode(int episode_index, std::string& error);

    std::mutex mutex_;
    std::vector<Show> shows_;
    int feed_show_ = -1;  // show whose episodes_ are loaded
    std::vector<Episode> episodes_;
    int current_episode_ = -1;
};

#endif  // ZERO_PODCAST_PLAYER_H
