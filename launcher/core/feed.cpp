#include "core/feed.h"

#include <cctype>
#include <fstream>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

extern "C" {
#include "third_party/monocypher/monocypher.h"
}

namespace launcher {

using json = nlohmann::json;

namespace {

bool Unhex(const std::string& hex, uint8_t* out, size_t n) {
    if (hex.size() != n * 2) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = char(std::tolower(static_cast<unsigned char>(hex[i * 2 + size_t(k)])));
            if (c >= '0' && c <= '9') v = v * 16 + unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') v = v * 16 + unsigned(c - 'a' + 10);
            else return false;
        }
        out[i] = uint8_t(v);
    }
    return true;
}

std::string Trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) a++;
    return s.substr(a);
}

// a plain file name: no folders, nothing odd
bool PlainName(const std::string& n) {
    if (n.empty() || n.size() > 100 || n[0] == '.') return false;
    for (char c : n)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_') return false;
    return true;
}

bool ReadFile(const json& j, const char* key, FeedFile& out) {
    out = {};
    auto it = j.find(key);
    if (it == j.end() || !it->is_object()) return true;  // left out
    out.name = it->value("name", "");
    out.sha256 = it->value("sha256", "");
    out.size = it->contains("size") && (*it)["size"].is_number_unsigned() ? (*it)["size"].get<uint64_t>() : 0;
    uint8_t sha[32];
    return PlainName(out.name) && Unhex(out.sha256, sha, 32);
}

}  // namespace

bool FeedSignatureOk(const uint8_t key[32], const uint8_t sig[64], const std::string& text) {
    return crypto_eddsa_check(sig, key, reinterpret_cast<const uint8_t*>(text.data()), text.size()) == 0;
}

bool LoadFeed(const std::filesystem::path& file, Feed& feed, std::string& error, const std::string& built_in) {
    feed = {};
    std::ifstream from_file(file);
    std::istringstream from_build(built_in);
    if (!from_file && built_in.empty()) return false;
    std::istream& in = from_file ? static_cast<std::istream&>(from_file) : from_build;
    std::string line;
    bool key = false;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t sp = line.find_first_of(" \t");
        std::string name = line.substr(0, sp), value = sp == std::string::npos ? "" : Trim(line.substr(sp));
        if (name == "url") feed.url = value;
        else if (name == "key") key = Unhex(value, feed.key, 32);
    }
    if (feed.url.rfind("http://", 0) != 0 && feed.url.rfind("https://", 0) != 0) {
        error = "the update feed's url is not http:// or https://";
        return false;
    }
    if (!key) {
        error = "the update feed has no key (64 hex digits)";
        return false;
    }
    if (feed.url.back() != '/') feed.url += '/';
    feed.ok = true;
    return true;
}

bool FetchFeed(Http& http, Feed& feed, std::string& error) {
    feed.fetched = false;
    if (!feed.ok) {
        error = "no update feed";
        return false;
    }
    std::string text, sig_hex;
    if (!FetchText(http, feed.url + "latest.json", text, error) || !FetchText(http, feed.url + "latest.json.sig", sig_hex, error))
        return false;
    uint8_t sig[64];
    if (!Unhex(Trim(sig_hex), sig, 64) || !FeedSignatureOk(feed.key, sig, text)) {
        error = "the update feed's signature does not check: ignored";
        return false;
    }
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        error = "the update feed's latest.json could not be read";
        return false;
    }
    feed.version = j.value("version", "");
    feed.notes = j.value("notes", "");
    if (!ReadFile(j, "package", feed.package) || !ReadFile(j, "launcher", feed.launcher)) {
        error = "the update feed's latest.json names a file oddly";
        return false;
    }
    feed.fetched = true;
    return true;
}

}  // namespace launcher
