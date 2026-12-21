#pragma once
// An update feed: new versions of a prebuilt game (its package) and of the launcher, from a web folder the game's
// own people run (a game server, say), not GitHub's releases. The feed is named by <short>-updates.txt beside the
// launcher, so builds handed out to friends find it with nothing built in:
//   url  http://host:port/updates/      the folder: latest.json and latest.json.sig, and the files they name
//   key  <64 hex digits>                 the public key that signs latest.json (EdDSA, Monocypher's: BLAKE2b)
// latest.json: {"version": "...", "notes": "...", "package": {"name", "size", "sha256"},
//               "launcher": {"name", "size", "sha256"}}  (either file may be left out)
// latest.json.sig: the signature, 128 hex digits. A feed whose signature does not check is ignored, and each file is
// checked by the SHA-256 the signed list gives, so whoever runs the web folder cannot hand out anything else.
#include <cstdint>
#include <filesystem>
#include <string>

#include "core/net.h"

namespace launcher {

struct FeedFile {
    std::string name, sha256;
    uint64_t size = 0;
    bool Present() const { return !name.empty() && !sha256.empty(); }
};

struct Feed {
    std::string url;  // ends with '/'
    uint8_t key[32] = {};
    bool ok = false;
    // from latest.json, once fetched
    bool fetched = false;
    std::string version, notes;
    FeedFile package, launcher;
    std::string Url(const FeedFile& f) const { return url + f.name; }
};

// the file beside the launcher; false (error empty) when there is none
// the file beside the launcher, else built_in (the same lines, built into a launcher its feed hands out:
// LAUNCHER_FEED_FILE), so a launcher downloaded on its own still finds its feed
bool LoadFeed(const std::filesystem::path& file, Feed& feed, std::string& error, const std::string& built_in = "");
// latest.json, its signature checked
bool FetchFeed(Http& http, Feed& feed, std::string& error);
// for tests and the signing tool: does sig (64 bytes) sign text with key
bool FeedSignatureOk(const uint8_t key[32], const uint8_t sig[64], const std::string& text);

}  // namespace launcher
