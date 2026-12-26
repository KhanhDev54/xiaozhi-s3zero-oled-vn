#include "net_util.h"

#include <cctype>
#include <cstdio>

#include <memory>

#include <esp_log.h>
#include <http.h>

#include "board.h"

namespace zero {

bool HttpGetText(const std::string& start_url, std::string& body, std::string& error) {
    return HttpGetText(start_url, body, error, {}, nullptr);
}

bool HttpGetText(const std::string& start_url, std::string& body, std::string& error,
                 const std::vector<std::pair<std::string, std::string>>& headers, int* status_out) {
    if (status_out) *status_out = 0;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        error = "no network";
        return false;
    }
    std::string url = start_url;
    std::unique_ptr<Http> http;
    int code = 0;
    for (int hop = 0; hop < 4; hop++) {
        http = network->CreateHttp(0);
        http->SetHeader("User-Agent", "Mozilla/5.0 (xiaozhi-s3zero-oled-vn)");
        for (const auto& h : headers) http->SetHeader(h.first, h.second);
        if (auto opened = http->Open("GET", url); !opened) {
            error = "open failed: " + opened.error().ToString();
            return false;
        }
        auto status = http->GetStatusCode();
        if (!status) {
            error = "status failed: " + status.error().ToString();
            http->Close();
            return false;
        }
        code = *status;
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
            url = loc;
            continue;
        }
        break;
    }
    if (status_out) *status_out = code;
    if (code != 200) {
        error = "HTTP " + std::to_string(code);
        http->Close();
        return false;
    }
    body = http->ReadAll();
    http->Close();
    if (body.empty()) {
        error = "empty body";
        return false;
    }
    return true;
}

bool HttpPostForm(const std::string& url, const std::string& form, const std::string& referer,
                  std::string& body, std::string& error) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        error = "no network";
        return false;
    }
    auto http = network->CreateHttp(0);
    // sjc.com.vn answers 403 to the short device User-Agent: send what its own web page sends
    http->SetHeader("User-Agent",
                    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
                    "Chrome/131.0.0.0 Safari/537.36");
    http->SetHeader("Accept", "application/json, text/javascript, */*; q=0.01");
    http->SetHeader("Accept-Language", "vi-VN,vi;q=0.9,en;q=0.8");
    http->SetHeader("Content-Type", "application/x-www-form-urlencoded; charset=UTF-8");
    http->SetHeader("X-Requested-With", "XMLHttpRequest");
    if (!referer.empty()) {
        http->SetHeader("Referer", referer);
        std::string origin = referer;
        size_t p = origin.find("://");
        size_t h = p == std::string::npos ? std::string::npos : origin.find('/', p + 3);
        if (h != std::string::npos) origin = origin.substr(0, h);
        http->SetHeader("Origin", origin);
    }
    http->SetContent(std::string(form));
    if (auto opened = http->Open("POST", url); !opened) {
        error = "open failed: " + opened.error().ToString();
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        error = status ? "HTTP " + std::to_string(*status) : "status failed";
        if (status) {
            // Log the start of the error page (tells a firewall block from a server error)
            char snippet[201] = {0};
            auto n = http->Read(snippet, sizeof(snippet) - 1);
            if (n && *n > 0) {
                size_t len = (size_t)*n;
                for (size_t i = 0; i < len; i++) {
                    if (snippet[i] == '\n' || snippet[i] == '\r') snippet[i] = ' ';
                }
                snippet[len] = 0;
            }
            ESP_LOGW("NetUtil", "POST %s -> %d, Server: %s, body: %s", url.c_str(), *status,
                     http->GetResponseHeader("Server").c_str(), snippet);
        }
        http->Close();
        return false;
    }
    body = http->ReadAll();
    http->Close();
    if (body.empty()) {
        error = "empty body";
        return false;
    }
    return true;
}

void ClipUtf8(std::string& text, size_t max_bytes) {
    if (text.size() <= max_bytes) return;
    size_t end = max_bytes;
    while (end > 0 && ((unsigned char)text[end] & 0xC0) == 0x80) end--;
    text.resize(end);
}

std::string UrlEncode(const std::string& value) {
    std::string out;
    char buf[12];
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

}  // namespace zero
