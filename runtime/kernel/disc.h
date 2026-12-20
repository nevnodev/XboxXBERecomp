#pragma once
// Xbox DVD file system images (.iso): a whole disc dump, its game partition behind the video one, or the game
// partition alone (xiso). Read only.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kernel {

// a piece of a composed file (Disc::Compose): at a place in it, bytes of memory or of the image (a disc file as it is)
struct DiscPiece {
    uint64_t at = 0;
    uint32_t size = 0;
    std::shared_ptr<const std::vector<uint8_t>> bytes;  // null: from the image
    uint64_t image = 0;                                  // bytes into the image file
};

class Disc {
public:
    struct Entry {
        std::string name;
        uint64_t offset = 0;  // bytes into the image file; a folder's is its entry table
        uint32_t size = 0;
        bool dir = false;
        std::vector<Entry> children;  // folders, sorted by name
        // a file's bytes served from memory in place of the image's (Replace): size is theirs
        std::shared_ptr<const std::vector<uint8_t>> replaced;
        // or a file put together from pieces (Compose), any gap between them zeros; swapped whole (SetPiece)
        std::shared_ptr<const std::vector<DiscPiece>> pieces;
        std::shared_ptr<const std::function<void(uint64_t pos, uint32_t len)>> watch;  // told of each read (Watch)
    };
    using Piece = DiscPiece;
    Disc() = default;
    Disc(const Disc&) = delete;
    Disc& operator=(const Disc&) = delete;
    ~Disc();
    // false with the reason when the file is no Xbox disc image
    bool Open(const std::filesystem::path& path, std::string& error);
    // from the root, any case, ".." steps up; null when missing
    const Entry* Find(const std::vector<std::string>& parts) const;
    const Entry* Find(std::string_view path) const;  // backslash separated
    // at a position in the file, from any thread; the count read, short at the file's end
    uint32_t Read(const Entry& file, uint64_t pos, void* out, uint32_t len) const;
    bool Load(std::string_view path, std::vector<uint8_t>& out) const;
    // a file's contents replaced by bytes in memory (a game's own version of a data file), before the game boots:
    // false when the path is missing or a folder
    bool Replace(std::string_view path, std::shared_ptr<const std::vector<uint8_t>> bytes);
    // Replace again while the game runs: what reads after it get is the new bytes (a handle's size is read live)
    // A file made of pieces at fixed places (an archive whose table the game reads once): its size fixed here, each
    // piece then changed on its own while the game runs (SetPiece), a read in progress keeping the old ones
    bool Compose(std::string_view path, uint32_t size, std::vector<Piece> pieces);
    bool SetPiece(std::string_view path, size_t index, Piece piece);
    // the image's own place of a file, for a Piece of it (false: missing, a folder, or not from the image)
    bool ImagePlace(std::string_view path, uint64_t& image, uint32_t& size) const;
    // each read of a file told first, on the reading thread (before boot): to change a piece as a stream starts
    bool Watch(std::string_view path, std::function<void(uint64_t pos, uint32_t len)> fn);
    uint64_t Time() const { return time_; }  // the volume's FILETIME, the only time the disc keeps
    const std::filesystem::path& Path() const { return path_; }

private:
    uint32_t ReadAt(uint64_t at, void* out, uint32_t len) const;
    Entry* FindFile(std::string_view path);
    bool ReadDir(Entry& dir, int depth);

    intptr_t file_ = -1;  // HANDLE or fd
    std::filesystem::path path_;
    uint64_t base_ = 0;  // the game partition
    uint64_t time_ = 0;
    Entry root_;
};

// D: from a disc image instead of a folder, set before Boot
void MountDisc(std::unique_ptr<Disc> disc);
const Disc* MountedDisc();
Disc* MountedDiscForChanges();  // Replace, Compose and Watch before Boot; Replace and SetPiece after too

}  // namespace kernel
