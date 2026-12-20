#include "kernel/disc.h"

#include "core/log.h"
#include "kernel/memory.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <thread>
#include <cctype>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace kernel {

namespace {

constexpr uint32_t kSector = 2048;
// the game partition: at the start of an xiso, past the video partition of a whole original Xbox disc dump
constexpr uint64_t kPartitions[] = {0, 0x18300000};
// volume descriptor, sector 32 of the partition: magic, root table sector and size, FILETIME, magic again at +0x7EC
constexpr uint32_t kVolume = 32 * kSector;
constexpr char kMagic[] = "MICROSOFT*XBOX*MEDIA";
constexpr size_t kMagicSize = sizeof(kMagic) - 1;
// A folder is a table of entries in a binary tree: +0 left and +2 right entry (in 4-byte units, 0 for none),
// +4 sector, +8 size, +0xC attributes (0x10 folder), +0xD name length, +0xE name. A table of 0xFF is empty.
constexpr uint32_t kEntryHead = 0xE;
constexpr uint8_t kFolder = 0x10;
constexpr uint32_t kMaxTable = 16 << 20;

std::unique_ptr<Disc> g_mounted;

bool SameName(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::toupper(uint8_t(x)) == std::toupper(uint8_t(y));
           });
}

std::string Upper(std::string s) {
    for (char& c : s) c = char(std::toupper(uint8_t(c)));
    return s;
}

}  // namespace

Disc::~Disc() {
    if (file_ == -1) return;
#ifdef _WIN32
    CloseHandle(HANDLE(file_));
#else
    close(int(file_));
#endif
}

// each read carries its own position, so threads reading at once do not queue on one handle
// callers ask only within the image (a file's bytes, a sector): less than asked is a host error, not the end. An image
// on a network share had a read fail now and then, and the title got a short read it took as data (Agent Under Fire's
// first map load: its map chunk missing, a null map pointer, a crash). Asked again a few times, then logged
uint32_t Disc::ReadAt(uint64_t at, void* out, uint32_t len) const {
    uint32_t done = 0;
    for (int attempt = 0; done < len; attempt++) {
#ifdef _WIN32
        thread_local HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED o{};
        uint64_t from = at + done;
        o.Offset = DWORD(from);
        o.OffsetHigh = DWORD(from >> 32);
        o.hEvent = event;
        DWORD got = 0;
        mem::HostWrites(static_cast<uint8_t*>(out) + done, len - done);
        bool ok = (ReadFile(HANDLE(file_), static_cast<uint8_t*>(out) + done, len - done, nullptr, &o) ||
                   GetLastError() == ERROR_IO_PENDING) &&
                  GetOverlappedResult(HANDLE(file_), &o, &got, TRUE);
        unsigned long error = ok ? 0 : GetLastError();
#else
        ssize_t r = pread(int(file_), static_cast<uint8_t*>(out) + done, len - done, off_t(at + done));
        uint32_t got = r > 0 ? uint32_t(r) : 0;
        unsigned long error = r < 0 ? unsigned(errno) : 0;
#endif
        done += uint32_t(got);
        if (done >= len || (!got && !error)) break;  // all of it, or the image's end (Open probes past it): no retry
        if (attempt == 5) {
            LOGE("disc: %u of %u bytes read at %llu after 5 retries (host error %lu): the title gets a short read", done,
                 len, (unsigned long long)at, error);
            break;
        }
        if (!got) {
            static std::atomic<int> said{0};
            if (said.fetch_add(1) < 20)
                LOGR("disc: a read at %llu failed (host error %lu), asked again", (unsigned long long)(at + done), error);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    return done;
}

bool Disc::Open(const std::filesystem::path& path, std::string& error) {
    path_ = path;
#ifdef _WIN32
    file_ = intptr_t(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
#else
    file_ = open(path.c_str(), O_RDONLY);
#endif
    if (file_ == -1) {
        error = "cannot open the file";
        return false;
    }
    for (uint64_t base : kPartitions) {
        uint8_t volume[kSector];
        if (ReadAt(base + kVolume, volume, kSector) != kSector || std::memcmp(volume, kMagic, kMagicSize) != 0 ||
            std::memcmp(volume + 0x7EC, kMagic, kMagicSize) != 0)
            continue;
        base_ = base;
        uint32_t sector, size;
        std::memcpy(&sector, volume + 0x14, 4);
        std::memcpy(&size, volume + 0x18, 4);
        std::memcpy(&time_, volume + 0x1C, 8);
        root_ = {{}, base + uint64_t(sector) * kSector, size, true, {}};
        if (!ReadDir(root_, 0)) {
            error = "its folders cannot be read";
            return false;
        }
        return true;
    }
    error = "no Xbox disc image";
    return false;
}

bool Disc::ReadDir(Entry& dir, int depth) {
    if (!dir.size) return true;
    if (depth > 32 || dir.size > kMaxTable) return false;
    std::vector<uint8_t> table(dir.size);
    if (ReadAt(dir.offset, table.data(), dir.size) != dir.size) return false;
    std::vector<bool> seen(dir.size / 4 + 1);
    std::vector<uint32_t> todo{0};
    while (!todo.empty()) {
        uint32_t at = todo.back();
        todo.pop_back();
        if (at + kEntryHead > dir.size || seen[at / 4]) continue;
        seen[at / 4] = true;
        uint16_t left, right;
        uint32_t sector, size;
        std::memcpy(&left, &table[at], 2);
        std::memcpy(&right, &table[at + 2], 2);
        if (left == 0xFFFF) continue;
        std::memcpy(&sector, &table[at + 4], 4);
        std::memcpy(&size, &table[at + 8], 4);
        uint8_t attributes = table[at + 0xC], length = table[at + 0xD];
        if (at + kEntryHead + length > dir.size) continue;
        if (left) todo.push_back(uint32_t(left) * 4);
        if (right) todo.push_back(uint32_t(right) * 4);
        dir.children.push_back({std::string(reinterpret_cast<const char*>(&table[at + kEntryHead]), length),
                                base_ + uint64_t(sector) * kSector, size, (attributes & kFolder) != 0, {}});
    }
    std::sort(dir.children.begin(), dir.children.end(),
              [](const Entry& a, const Entry& b) { return Upper(a.name) < Upper(b.name); });
    for (Entry& child : dir.children)
        if (child.dir && !ReadDir(child, depth + 1)) return false;
    return true;
}

const Disc::Entry* Disc::Find(const std::vector<std::string>& parts) const {
    std::vector<const Entry*> path{&root_};
    for (const std::string& part : parts) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (path.size() > 1) path.pop_back();
            continue;
        }
        const Entry* dir = path.back();
        auto it = std::find_if(dir->children.begin(), dir->children.end(), [&](const Entry& e) { return SameName(e.name, part); });
        if (it == dir->children.end()) return nullptr;
        path.push_back(&*it);
    }
    return path.back();
}

const Disc::Entry* Disc::Find(std::string_view path) const {
    std::vector<std::string> parts;
    size_t s = 0;
    while (s <= path.size()) {
        size_t e = std::min(path.find('\\', s), path.size());
        parts.emplace_back(path.substr(s, e - s));
        s = e + 1;
    }
    return Find(parts);
}

uint32_t Disc::Read(const Entry& file, uint64_t pos, void* out, uint32_t len) const {
    if (file.dir) return 0;
    if (file.watch) (*file.watch)(pos, len);
    // what Replace, Compose and SetPiece change while the game runs is taken once, whole, for this read
    if (auto replaced = std::atomic_load(&file.replaced)) {
        if (pos >= replaced->size()) return 0;
        const uint32_t n = uint32_t(std::min<uint64_t>(len, replaced->size() - pos));
        std::memcpy(out, replaced->data() + pos, n);
        return n;
    }
    if (pos >= file.size) return 0;
    const uint32_t n = uint32_t(std::min<uint64_t>(len, file.size - pos));
    if (auto pieces = std::atomic_load(&file.pieces)) {
        uint8_t* o = static_cast<uint8_t*>(out);
        std::memset(o, 0, n);
        for (const Piece& p : *pieces) {
            const uint64_t from = std::max(pos, p.at), to = std::min(pos + n, p.at + p.size);
            if (from >= to) continue;
            if (p.bytes) std::memcpy(o + (from - pos), p.bytes->data() + (from - p.at), size_t(to - from));
            else ReadAt(p.image + (from - p.at), o + (from - pos), uint32_t(to - from));
        }
        return n;
    }
    return ReadAt(file.offset + pos, out, n);
}

bool Disc::Load(std::string_view path, std::vector<uint8_t>& out) const {
    const Entry* e = Find(path);
    if (!e || e->dir) return false;
    out.resize(e->size);
    return Read(*e, 0, out.data(), e->size) == e->size;
}

Disc::Entry* Disc::FindFile(std::string_view path) {
    Entry* e = const_cast<Entry*>(Find(path));
    return e && !e->dir ? e : nullptr;
}

bool Disc::Replace(std::string_view path, std::shared_ptr<const std::vector<uint8_t>> bytes) {
    Entry* e = FindFile(path);
    if (!e || !bytes || bytes->size() > 0xFFFFFFFFull) return false;
    const uint32_t size = uint32_t(bytes->size());
    std::atomic_store(&e->replaced, std::shared_ptr<const std::vector<uint8_t>>(std::move(bytes)));
    std::atomic_ref<uint32_t>(e->size).store(size);
    return true;
}

bool Disc::Compose(std::string_view path, uint32_t size, std::vector<Piece> pieces) {
    Entry* e = FindFile(path);
    if (!e || std::atomic_load(&e->replaced)) return false;
    for (const Piece& p : pieces)
        if (p.at + p.size > size || (p.bytes && p.bytes->size() < p.size)) return false;
    std::atomic_store(&e->pieces, std::shared_ptr<const std::vector<Piece>>(
                                      std::make_shared<const std::vector<Piece>>(std::move(pieces))));
    std::atomic_ref<uint32_t>(e->size).store(size);
    return true;
}

bool Disc::SetPiece(std::string_view path, size_t index, Piece piece) {
    Entry* e = FindFile(path);
    if (!e) return false;
    static std::mutex lock;  // one change at a time; reads take the list as it is
    std::lock_guard<std::mutex> hold(lock);
    auto now = std::atomic_load(&e->pieces);
    if (!now || index >= now->size() || piece.at + piece.size > e->size || (piece.bytes && piece.bytes->size() < piece.size))
        return false;
    auto next = std::make_shared<std::vector<Piece>>(*now);
    (*next)[index] = std::move(piece);
    std::atomic_store(&e->pieces, std::shared_ptr<const std::vector<Piece>>(std::move(next)));
    return true;
}

bool Disc::ImagePlace(std::string_view path, uint64_t& image, uint32_t& size) const {
    const Entry* e = Find(path);
    if (!e || e->dir || std::atomic_load(&e->replaced) || std::atomic_load(&e->pieces)) return false;
    image = e->offset, size = e->size;
    return true;
}

bool Disc::Watch(std::string_view path, std::function<void(uint64_t pos, uint32_t len)> fn) {
    Entry* e = FindFile(path);
    if (!e) return false;
    e->watch = std::make_shared<const std::function<void(uint64_t, uint32_t)>>(std::move(fn));
    return true;
}

void MountDisc(std::unique_ptr<Disc> disc) { g_mounted = std::move(disc); }

const Disc* MountedDisc() { return g_mounted.get(); }

Disc* MountedDiscForChanges() { return g_mounted.get(); }

}  // namespace kernel
