#include "podcast_player.h"

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <http.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "board.h"
#include "mcp_server.h"
#include "net_util.h"
#include "radio_player.h"
#include "settings.h"

#define TAG "Podcast"

static const int kMaxEpisodes = 60;
static const size_t kMaxFeedBytes = 768 * 1024;  // big feeds: only read the newest episodes

static void ReplaceAll(std::string& s, const char* from, const char* to) {
    size_t n = strlen(from), p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
        s.replace(p, n, to);
        p += strlen(to);
    }
}

static void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

// &#7845; and &#x1EA5; -> the character
static std::string DecodeNumericEntities(const std::string& s) {
    std::string out;
    size_t pos = 0, p;
    while ((p = s.find("&#", pos)) != std::string::npos) {
        out.append(s, pos, p - pos);
        const bool hex = p + 2 < s.size() && (s[p + 2] == 'x' || s[p + 2] == 'X');
        const char* digits = s.c_str() + p + (hex ? 3 : 2);
        char* end = nullptr;
        unsigned long cp = isxdigit((unsigned char)*digits) ? strtoul(digits, &end, hex ? 16 : 10) : 0;
        if (cp < 0x20 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000) || *end != ';') {
            out += "&#";  // not an entity we understand: leave it
            pos = p + 2;
            continue;
        }
        AppendUtf8(out, (uint32_t)cp);
        pos = (size_t)(end - s.c_str()) + 1;
    }
    out.append(s, pos, std::string::npos);
    return out;
}

static std::string DecodeEntities(std::string s) {
    ReplaceAll(s, "&lt;", "<");
    ReplaceAll(s, "&gt;", ">");
    ReplaceAll(s, "&quot;", "\"");
    ReplaceAll(s, "&apos;", "'");
    ReplaceAll(s, "&amp;", "&");
    return DecodeNumericEntities(s);
}

static std::string TagText(const std::string& block, const char* tag) {
    std::string open = std::string("<") + tag;
    size_t p = 0;
    // Skip longer tags with the same prefix (<title> vs <itunes:title> is fine, <titles> is not)
    while ((p = block.find(open, p)) != std::string::npos) {
        char c = p + open.size() < block.size() ? block[p + open.size()] : 0;
        if (c == '>' || c == ' ') break;
        p += open.size();
    }
    if (p == std::string::npos) return "";
    p = block.find('>', p);
    if (p == std::string::npos) return "";
    p++;
    size_t e = block.find(std::string("</") + tag + ">", p);
    if (e == std::string::npos) return "";
    std::string s = block.substr(p, e - p);
    size_t c = s.find("<![CDATA[");
    if (c != std::string::npos) {
        size_t ce = s.find("]]>", c);
        s = s.substr(c + 9, (ce == std::string::npos ? s.size() : ce) - (c + 9));
    }
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    while (!s.empty() && isspace((unsigned char)s.front())) s.erase(0, 1);
    return DecodeEntities(s);
}

static std::string Attr(const std::string& tag, const char* name) {
    std::string key = std::string(" ") + name + "=\"";
    size_t p = tag.find(key);
    if (p == std::string::npos) return "";
    p += key.size();
    size_t e = tag.find('"', p);
    return e == std::string::npos ? "" : DecodeEntities(tag.substr(p, e - p));
}

static std::string Lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// ---------------------------------------------------------------- search

bool PodcastPlayer::Search(const std::string& query, std::string& error) {
    std::string url = "https://itunes.apple.com/search?media=podcast&entity=podcast&country=VN&limit=8&term=" +
                      zero::UrlEncode(query.empty() ? "truyen co tich" : query);
    std::string body;
    if (!zero::HttpGetText(url, body, error)) return false;
    cJSON* root = cJSON_Parse(body.c_str());
    body.clear();
    body.shrink_to_fit();
    cJSON* results = root ? cJSON_GetObjectItem(root, "results") : nullptr;
    std::vector<Show> shows;
    cJSON* it = nullptr;
    if (cJSON_IsArray(results)) {
        cJSON_ArrayForEach(it, results) {
            cJSON* feed = cJSON_GetObjectItem(it, "feedUrl");
            cJSON* name = cJSON_GetObjectItem(it, "collectionName");
            if (!cJSON_IsString(feed) || !cJSON_IsString(name)) continue;
            Show s;
            s.feed = feed->valuestring;
            s.name = name->valuestring;
            cJSON* author = cJSON_GetObjectItem(it, "artistName");
            if (cJSON_IsString(author)) s.author = author->valuestring;
            cJSON* count = cJSON_GetObjectItem(it, "trackCount");
            if (cJSON_IsNumber(count)) s.episodes = count->valueint;
            shows.push_back(std::move(s));
        }
    }
    cJSON_Delete(root);
    if (shows.empty()) {
        error = "không tìm thấy podcast phù hợp";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    shows_ = std::move(shows);
    return true;
}

// ---------------------------------------------------------------- feed

void PodcastPlayer::EpisodeList::Add(const std::string& title, const std::string& url) {
    if (text.capacity() < 16 * 1024) text.reserve(16 * 1024);
    Entry entry;
    entry.title = text.size();
    text.append(title).push_back('\0');
    entry.url = text.size();
    text.append(url).push_back('\0');
    entries.push_back(entry);
}

bool PodcastPlayer::LoadShow(int show_index, std::string& error) {
    std::string feed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (show_index < 0 || show_index >= (int)shows_.size()) {
            error = "số thứ tự podcast không hợp lệ, hãy tìm lại bằng self.podcast.search";
            return false;
        }
        feed = shows_[show_index].feed;
    }
    return LoadFeed(feed, false, error);
}

// Read the RSS feed as a stream and keep the first kMaxEpisodes playable items. Feeds can be
// several MB (hundreds of episodes), so the whole body is never held in memory.
// on_player_task: called between two episodes, give up when the player is asked to stop.
bool PodcastPlayer::LoadFeed(const std::string& feed, bool on_player_task, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (feed == loaded_feed_ && episodes_.size() > 0) return true;
    }
    std::string feed_url = feed;
    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        error = "không có mạng";
        return false;
    }
    std::unique_ptr<Http> http;
    bool ok = false;
    for (int hop = 0; hop < 4 && !ok; hop++) {
        http = network->CreateHttp(0);
        http->SetHeader("User-Agent", "Mozilla/5.0 (xiaozhi-s3zero-oled-vn)");
        if (auto opened = http->Open("GET", feed_url); !opened) {
            error = "không mở được RSS: " + opened.error().ToString();
            return false;
        }
        auto status = http->GetStatusCode();
        int code = status ? *status : -1;
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            std::string loc = http->GetResponseHeader("Location");
            http->Close();
            if (loc.empty()) break;
            feed_url = loc;
            continue;
        }
        if (code != 200) {
            error = "RSS trả về HTTP " + std::to_string(code);
            http->Close();
            return false;
        }
        ok = true;
    }
    if (!ok) {
        error = "RSS chuyển hướng quá nhiều";
        return false;
    }

    EpisodeList eps;
    std::string buf;
    std::vector<char> chunk(4096);
    size_t total = 0, skipped_m4a = 0;
    while (eps.size() < kMaxEpisodes && total < kMaxFeedBytes) {
        if (on_player_task && RadioPlayer::GetInstance().StopRequested()) {
            http->Close();
            error = "đã dừng";
            return false;
        }
        auto n = http->Read(chunk.data(), chunk.size());
        if (!n || *n == 0) break;
        total += *n;
        buf.append(chunk.data(), *n);
        size_t pos = 0;
        while (eps.size() < kMaxEpisodes) {
            size_t s = buf.find("<item", pos);
            if (s == std::string::npos) break;
            size_t e = buf.find("</item>", s);
            if (e == std::string::npos) break;
            std::string block = buf.substr(s, e - s);
            pos = e + 7;
            size_t enc = block.find("<enclosure");
            if (enc == std::string::npos) continue;
            size_t enc_end = block.find('>', enc);
            std::string tag = block.substr(enc, enc_end == std::string::npos ? std::string::npos : enc_end - enc);
            std::string url = Attr(tag, "url");
            std::string type = Lower(Attr(tag, "type"));
            std::string lurl = Lower(url.substr(0, url.find('?')));
            bool mp3 = type.find("mpeg") != std::string::npos || type.find("mp3") != std::string::npos ||
                       (type.empty() && lurl.size() > 4 && lurl.compare(lurl.size() - 4, 4, ".mp3") == 0);
            if (url.empty() || !mp3) {
                skipped_m4a++;  // m4a/aac-in-mp4 is not supported by the decoder
                continue;
            }
            std::string title = TagText(block, "title");
            for (auto& c : title) {
                if ((unsigned char)c < 0x20) c = ' ';  // line breaks do not fit on the OLED line
            }
            zero::ClipUtf8(title, 120);
            eps.Add(title, url);
        }
        // Keep only the unfinished tail (an <item> may span chunks)
        if (pos > 0) {
            buf.erase(0, pos);
        } else if (buf.size() > 64 * 1024 && buf.find("<item") == std::string::npos) {
            buf.erase(0, buf.size() - 16);  // channel header: no item yet
        }
    }
    http->Close();
    ESP_LOGI(TAG, "Feed: %u episodes kept (%u KB read, %u not MP3)", (unsigned)eps.size(), (unsigned)(total / 1024),
             (unsigned)skipped_m4a);
    if (eps.size() == 0) {
        error = skipped_m4a ? "podcast này chỉ có định dạng m4a, thiết bị chưa phát được" : "RSS không có tập nào";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    episodes_ = std::move(eps);
    loaded_feed_ = feed;
    return true;
}

// ---------------------------------------------------------------- playback

static const size_t kRewindBytes = 96 * 1024;  // resume a few seconds earlier (6 s at 128 kbps)
static const int kMaxRetries = 4;
static const int kMaxSkips = 3;

// The settings are written from the player task, which has its stack in internal RAM as
// flash writes require.
void PodcastPlayer::SaveItem(const Item& item, size_t position) {
    if (item.url.size() > 1500 || item.feed.size() > 1500) return;  // too long for NVS here
    Settings s("podcast", true);
    if (s.GetString("url") != item.url) {
        s.SetString("feed", item.feed);
        s.SetString("title", item.title);
        s.SetString("url", item.url);
    }
    s.SetBool("forward", item.forward);
    s.SetInt("pos", (int32_t)position);
}

bool PodcastPlayer::LoadItem(Item& item, size_t& position) {
    Settings s("podcast", false);
    item.feed = s.GetString("feed");
    item.title = s.GetString("title");
    item.url = s.GetString("url");
    item.forward = s.GetBool("forward");
    int32_t pos = s.GetInt("pos");
    position = pos > 0 ? (size_t)pos : 0;
    return !item.url.empty();
}

bool PodcastPlayer::NextItem(const Item& item, bool on_player_task, Item& next, std::string& error) {
    if (!LoadFeed(item.feed, on_player_task, error)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    int found = -1;
    for (int i = 0; i < episodes_.size() && found < 0; i++) {
        if (item.url == episodes_.url(i)) found = i;
    }
    // Some hosts put a changing token in the URL
    for (int i = 0; i < episodes_.size() && found < 0; i++) {
        if (item.title == episodes_.title(i)) found = i;
    }
    int index = item.forward ? found - 1 : found + 1;
    if (found < 0 || index < 0 || index >= episodes_.size()) {
        error = "hết tập trong danh sách";
        return false;
    }
    next = item;
    next.title = episodes_.title(index);
    next.url = episodes_.url(index);
    return true;
}

RadioPlayer::Track PodcastPlayer::MakeTrack(std::shared_ptr<Playback> playback, size_t position) {
    RadioPlayer::Track track;
    track.url = playback->item.url;
    track.name = playback->item.title;
    track.codec = "MP3";
    track.offset = position;
    track.podcast = true;
    track.on_progress = [playback](size_t pos) { SaveItem(playback->item, pos); };
    track.on_end = [this, playback](RadioPlayer::EndReason reason, size_t pos, RadioPlayer::Track& next) {
        return OnTrackEnd(*playback, reason, pos, next);
    };
    return track;
}

// Runs on the player task
bool PodcastPlayer::OnTrackEnd(Playback& done, RadioPlayer::EndReason reason, size_t position,
                               RadioPlayer::Track& next) {
    using Reason = RadioPlayer::EndReason;
    auto& player = RadioPlayer::GetInstance();

    if (reason == Reason::kDropped || (reason == Reason::kFailed && done.retries > 0)) {
        // Connection lost in the middle: reconnect at the same place
        if (position > done.last_drop + 256 * 1024) done.retries = 0;
        done.last_drop = position;
        SaveItem(done.item, position);
        if (++done.retries > kMaxRetries) return false;
        ESP_LOGW(TAG, "Reconnecting at %u KB (attempt %d)", (unsigned)(position / 1024), done.retries);
        for (int i = 0; i < done.retries * 20; i++) {
            if (player.StopRequested()) return false;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        next = MakeTrack(std::make_shared<Playback>(done), position);
        return true;
    }

    const bool skip = reason == Reason::kFailed && done.chained && done.skipped < kMaxSkips;
    if (reason != Reason::kCompleted && !skip) {
        if (reason != Reason::kFailed) SaveItem(done.item, position);
        return false;
    }

    const bool stop_here = reason == Reason::kCompleted && player.ConsumeStopAfterTrack();
    auto playback = std::make_shared<Playback>();
    std::string error;
    if (!NextItem(done.item, true, playback->item, error)) {
        ESP_LOGI(TAG, "No next episode: %s", error.c_str());
        if (reason == Reason::kCompleted) SaveItem(done.item, 0);
        return false;
    }
    SaveItem(playback->item, 0);
    if (stop_here) {
        ESP_LOGI(TAG, "Stopping at the end of the episode as asked");
        return false;
    }
    playback->chained = true;
    playback->skipped = skip ? done.skipped + 1 : 0;
    ESP_LOGI(TAG, "Next episode: %s", playback->item.title.c_str());
    next = MakeTrack(playback, 0);
    return true;
}

bool PodcastPlayer::PlayItem(const Item& item, size_t position, std::string& error) {
    ESP_LOGI(TAG, "Play from %u KB: %s", (unsigned)(position / 1024), item.title.c_str());
    auto playback = std::make_shared<Playback>();
    playback->item = item;
    // PlayTrack() first stops the previous episode, which saves its own position
    if (!RadioPlayer::GetInstance().PlayTrack(MakeTrack(playback, position))) {
        error = "không mở được tập này";
        return false;
    }
    return true;
}

bool PodcastPlayer::PlayEpisode(int episode_index, bool forward, std::string& error) {
    Item item;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (episode_index < 0 || episode_index >= episodes_.size()) {
            error = "hết tập trong danh sách";
            return false;
        }
        item.feed = loaded_feed_;
        item.title = episodes_.title(episode_index);
        item.url = episodes_.url(episode_index);
        item.forward = forward;
    }
    return PlayItem(item, 0, error);
}

// ---------------------------------------------------------------- MCP tools

void PodcastPlayer::RegisterTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.podcast.search",
        "Tìm podcast (chương trình âm thanh có người đọc thu sẵn) trong danh bạ Apple Podcasts.\n"
        "Dùng khi người dùng muốn NGHE truyện cổ tích, truyện thiếu nhi, sách nói, podcast theo chủ đề.\n"
        "Ví dụ query: 'truyen co tich', 'ke chuyen cho be', 'truyen ngu ngon', 'sach noi', 'podcast tieng anh'.\n"
        "Kết quả có 'index'; sau đó gọi self.podcast.episodes để xem các tập, hoặc self.podcast.play để phát luôn.\n"
        "Args:\n"
        "  query: từ khoá, nên KHÔNG dấu (mặc định 'truyen co tich')",
        PropertyList({Property("query", kPropertyTypeString, std::string("truyen co tich"))}),
        [this](const PropertyList& p) -> ReturnValue {
            std::string err;
            if (!Search(p["query"].value<std::string>(), err)) {
                return "{\"success\": false, \"message\": \"Không tìm được podcast: " + err + "\"}";
            }
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON* arr = cJSON_AddArrayToObject(root, "shows");
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t i = 0; i < shows_.size(); i++) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "index", (double)(i + 1));
                cJSON_AddStringToObject(o, "name", shows_[i].name.c_str());
                cJSON_AddStringToObject(o, "author", shows_[i].author.c_str());
                cJSON_AddNumberToObject(o, "episodes", shows_[i].episodes);
                cJSON_AddItemToArray(arr, o);
            }
            return root;
        });

    mcp.AddTool("self.podcast.episodes",
        "Liệt kê các tập (mới nhất trước) của một podcast tìm được bằng self.podcast.search.\n"
        "Args:\n"
        "  show: index của podcast trong kết quả tìm kiếm (1, 2, ...)\n"
        "  filter: lọc theo một phần tên tập, vd. 'Tam Cam' hoặc 'Tấm Cám' (để trống = không lọc)",
        PropertyList({Property("show", kPropertyTypeInteger, 1, 1, 20),
                      Property("filter", kPropertyTypeString, std::string(""))}),
        [this](const PropertyList& p) -> ReturnValue {
            std::string err;
            if (!LoadShow(p["show"].value<int>() - 1, err)) {
                return "{\"success\": false, \"message\": \"" + err + "\"}";
            }
            std::string filter = Lower(p["filter"].value<std::string>());
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON* arr = cJSON_AddArrayToObject(root, "episodes");
            std::lock_guard<std::mutex> lock(mutex_);
            int listed = 0;
            for (int i = 0; i < episodes_.size() && listed < 20; i++) {
                if (!filter.empty() && Lower(episodes_.title(i)).find(filter) == std::string::npos) continue;
                cJSON* o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "episode", (double)(i + 1));
                cJSON_AddStringToObject(o, "title", episodes_.title(i));
                cJSON_AddItemToArray(arr, o);
                listed++;
            }
            if (listed == 0) cJSON_AddStringToObject(root, "message", "Không có tập nào khớp, thử bỏ filter.");
            return root;
        });

    mcp.AddTool("self.podcast.play",
        "Phát một tập podcast. Gọi self.podcast.search trước. Âm thanh tự dừng khi người dùng gọi trợ lý;\n"
        "hãy trả lời thật ngắn rồi kết thúc hội thoại để tập phát.\n"
        "Args:\n"
        "  show: index podcast trong kết quả tìm kiếm (mặc định 1)\n"
        "  episode: số tập trong self.podcast.episodes (1 = mới nhất, mặc định)\n"
        "  forward: hết tập thiết bị tự phát tập kế. false = sang tập cũ hơn (mặc định);\n"
        "           true = sang tập mới hơn, dùng cho truyện dài chia phần khi nghe từ phần 1",
        PropertyList({Property("show", kPropertyTypeInteger, 1, 1, 20),
                      Property("episode", kPropertyTypeInteger, 1, 1, 60),
                      Property("forward", kPropertyTypeBoolean, false)}),
        [this](const PropertyList& p) -> ReturnValue {
            std::string err;
            bool have_shows;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                have_shows = !shows_.empty();
            }
            // Nothing searched yet: default to fairy tales
            if (!have_shows && !Search("truyen co tich", err)) {
                return "{\"success\": false, \"message\": \"Không tìm được podcast: " + err + "\"}";
            }
            if (!LoadShow(p["show"].value<int>() - 1, err) ||
                !PlayEpisode(p["episode"].value<int>() - 1, p["forward"].value<bool>(), err)) {
                return "{\"success\": false, \"message\": \"" + err + "\"}";
            }
            std::string title = RadioPlayer::GetInstance().CurrentName();
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON_AddStringToObject(root, "title", title.c_str());
            cJSON_AddStringToObject(root, "message", "Đang mở tập. Nói thật ngắn rồi kết thúc hội thoại để nghe.");
            return root;
        });

    mcp.AddTool("self.podcast.next",
        "Phát tập kế tiếp của podcast vừa nghe. Dùng khi người dùng nói 'tập tiếp', 'truyện khác'.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            Item item, next;
            size_t position;
            std::string err;
            if (!LoadItem(item, position)) {
                return "{\"success\": false, \"message\": \"Chưa nghe podcast nào.\"}";
            }
            if (!NextItem(item, false, next, err) || !PlayItem(next, 0, err)) {
                return "{\"success\": false, \"message\": \"" + err + "\"}";
            }
            return "{\"success\": true, \"message\": \"Đang mở tập tiếp theo.\"}";
        });

    mcp.AddTool("self.podcast.resume",
        "Nghe tiếp podcast / truyện đang nghe dở, đúng chỗ đã dừng (nhớ cả khi tắt nguồn).\n"
        "Dùng khi người dùng nói 'nghe tiếp', 'kể tiếp đi', 'mở lại truyện hôm qua'.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            Item item;
            size_t position;
            std::string err;
            if (!LoadItem(item, position)) {
                return "{\"success\": false, \"message\": \"Chưa có tập nào đang nghe dở.\"}";
            }
            position = position > kRewindBytes ? position - kRewindBytes : 0;
            if (!PlayItem(item, position, err)) {
                return "{\"success\": false, \"message\": \"" + err + "\"}";
            }
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON_AddStringToObject(root, "title", item.title.c_str());
            cJSON_AddStringToObject(root, "message", "Đang mở tiếp. Nói thật ngắn rồi kết thúc hội thoại để nghe.");
            return root;
        });
}
