#include "podcast_player.h"

#include <cJSON.h>
#include <esp_log.h>
#include <http.h>

#include <cctype>
#include <cstring>
#include <memory>

#include "board.h"
#include "mcp_server.h"
#include "net_util.h"
#include "radio_player.h"

#define TAG "Podcast"

static const size_t kMaxEpisodes = 60;
static const size_t kMaxFeedBytes = 768 * 1024;  // big feeds: only read the newest episodes

static void ReplaceAll(std::string& s, const char* from, const char* to) {
    size_t n = strlen(from), p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
        s.replace(p, n, to);
        p += strlen(to);
    }
}

static std::string DecodeEntities(std::string s) {
    ReplaceAll(s, "&lt;", "<");
    ReplaceAll(s, "&gt;", ">");
    ReplaceAll(s, "&quot;", "\"");
    ReplaceAll(s, "&#39;", "'");
    ReplaceAll(s, "&apos;", "'");
    ReplaceAll(s, "&amp;", "&");
    return s;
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
    feed_show_ = -1;
    episodes_.clear();
    return true;
}

// ---------------------------------------------------------------- feed

// Read the RSS feed as a stream and keep the first kMaxEpisodes playable items. Feeds can be
// several MB (hundreds of episodes), so the whole body is never held in memory.
bool PodcastPlayer::LoadFeed(int show_index, std::string& error) {
    std::string feed_url;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (show_index == feed_show_ && !episodes_.empty()) return true;
        if (show_index < 0 || show_index >= (int)shows_.size()) {
            error = "số thứ tự podcast không hợp lệ, hãy tìm lại bằng self.podcast.search";
            return false;
        }
        feed_url = shows_[show_index].feed;
    }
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

    std::vector<Episode> eps;
    std::string buf;
    std::vector<char> chunk(4096);
    size_t total = 0, skipped_m4a = 0;
    while (eps.size() < kMaxEpisodes && total < kMaxFeedBytes) {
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
            Episode ep;
            ep.title = TagText(block, "title");
            if (ep.title.size() > 120) ep.title.resize(120);
            ep.url = url;
            eps.push_back(std::move(ep));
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
    if (eps.empty()) {
        error = skipped_m4a ? "podcast này chỉ có định dạng m4a, thiết bị chưa phát được" : "RSS không có tập nào";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    episodes_ = std::move(eps);
    feed_show_ = show_index;
    current_episode_ = -1;
    return true;
}

bool PodcastPlayer::PlayEpisode(int episode_index, std::string& error) {
    Episode ep;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (episode_index < 0 || episode_index >= (int)episodes_.size()) {
            error = "hết tập trong danh sách";
            return false;
        }
        ep = episodes_[episode_index];
        current_episode_ = episode_index;
    }
    ESP_LOGI(TAG, "Play episode %d: %s", episode_index + 1, ep.title.c_str());
    if (!RadioPlayer::GetInstance().PlayUrl(ep.url, ep.title, "MP3")) {
        error = "không mở được tập này";
        return false;
    }
    return true;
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
            if (!LoadFeed(p["show"].value<int>() - 1, err)) {
                return "{\"success\": false, \"message\": \"" + err + "\"}";
            }
            std::string filter = Lower(p["filter"].value<std::string>());
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON* arr = cJSON_AddArrayToObject(root, "episodes");
            std::lock_guard<std::mutex> lock(mutex_);
            int listed = 0;
            for (size_t i = 0; i < episodes_.size() && listed < 20; i++) {
                if (!filter.empty() && Lower(episodes_[i].title).find(filter) == std::string::npos) continue;
                cJSON* o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "episode", (double)(i + 1));
                cJSON_AddStringToObject(o, "title", episodes_[i].title.c_str());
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
        "  episode: số tập trong self.podcast.episodes (1 = mới nhất, mặc định)",
        PropertyList({Property("show", kPropertyTypeInteger, 1, 1, 20),
                      Property("episode", kPropertyTypeInteger, 1, 1, 60)}),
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
            if (!LoadFeed(p["show"].value<int>() - 1, err) || !PlayEpisode(p["episode"].value<int>() - 1, err)) {
                return "{\"success\": false, \"message\": \"" + err + "\"}";
            }
            std::string title;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                title = episodes_[current_episode_].title;
            }
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "success", true);
            cJSON_AddStringToObject(root, "title", title.c_str());
            cJSON_AddStringToObject(root, "message", "Đang mở tập. Nói thật ngắn rồi kết thúc hội thoại để nghe.");
            return root;
        });

    mcp.AddTool("self.podcast.next",
        "Phát tập kế tiếp (cũ hơn một tập) của podcast vừa nghe. Dùng khi người dùng nói 'tập tiếp', 'truyện khác'.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            int next;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                next = current_episode_ + 1;
            }
            std::string err;
            if (!PlayEpisode(next, err)) {
                return "{\"success\": false, \"message\": \"" + err + "\"}";
            }
            return "{\"success\": true, \"message\": \"Đang mở tập tiếp theo.\"}";
        });
}
