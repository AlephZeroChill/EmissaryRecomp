// PoyoPC runtime: the disk cache's files (disk_cache.h).
#include "runtime/disk_cache.h"

#include "base/hash.h"
#include "runtime/portable.h"

#include <chrono>
#include <cstring>

namespace poyopc::rt {
namespace {

constexpr uint64_t kPackMagic = 0x314B41504350595Full;   // "_YPCPAK1" little-endian bytes "_YPCPAK1"
constexpr uint64_t kIndexMagic = 0x3158444943505950ull;  // "PYPCIDX1"
constexpr uint32_t kFrameMagic = 0x43525950u;            // "PYRC"
constexpr uint32_t kPackHeader = 32;
constexpr uint32_t kFrameHeader = 16;
constexpr uint32_t kIndexHeader = 40;
constexpr uint32_t kIndexEntry = 24;

uint32_t Rd32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t{p[i]} << (8 * i);
    return v;
}
uint64_t Rd64(const uint8_t* p) { return Rd32(p) | (uint64_t{Rd32(p + 4)} << 32); }
void Wr32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
void Wr64(uint8_t* p, uint64_t v) {
    Wr32(p, static_cast<uint32_t>(v));
    Wr32(p + 4, static_cast<uint32_t>(v >> 32));
}

uint64_t FrameSpan(uint32_t bodySize) { return (uint64_t{kFrameHeader} + bodySize + 7) & ~uint64_t{7}; }

// Holds this object's file-lock serialization mutex and the OS file lock.
class FileLock {
public:
    FileLock(std::mutex& mu, io::File& f, bool exclusive) : guard_(mu), f_(f) { ok_ = f_.Lock(exclusive); }
    ~FileLock() {
        if (ok_) f_.Unlock();
    }
    bool ok() const { return ok_; }

private:
    std::lock_guard<std::mutex> guard_;
    io::File& f_;
    bool ok_ = false;
};

}  // namespace

std::unique_ptr<DiskCache> DiskCache::Open(const std::string& root, const std::string& directory,
                                           uint64_t fingerprint, std::string* error) noexcept {
    std::unique_ptr<DiskCache> c(new DiskCache());
    c->dir_ = io::JoinPath(root, directory);
    c->fingerprint_ = fingerprint;
    if (!io::MakeDirs(c->dir_)) {
        if (error) *error = "PoyoPC: cannot create the disk cache directory " + c->dir_;
        return nullptr;
    }
    c->lock_ = io::File::Open(io::JoinPath(c->dir_, "lock"));
    c->pack_ = io::File::Open(io::JoinPath(c->dir_, "pack"));
    if (!c->lock_ || !c->pack_) {
        if (error) *error = "PoyoPC: cannot open the disk cache files in " + c->dir_;
        return nullptr;
    }
    c->Refresh();
    return c;
}

DiskCache::~DiskCache() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
    }
    wake_.notify_all();
    if (writer_.joinable()) writer_.join();
}

bool DiskCache::HeaderValid(int64_t size) const {
    if (size < kPackHeader) return false;
    uint8_t h[kPackHeader];
    {
#if defined(_WIN32)
        std::lock_guard<std::mutex> io(ioMu_);
#endif
        if (!pack_->ReadAt(0, h, sizeof h)) return false;
    }
    if (Rd64(h) != kPackMagic || Rd64(h + 8) != fingerprint_) return false;
    for (uint32_t i = 16; i < kPackHeader; ++i)
        if (h[i]) return false;
    return true;
}

void DiskCache::LoadIndexFile(std::vector<std::pair<uint32_t, Entry>>& out, uint64_t* packEnd,
                              int64_t packSize) const {
    *packEnd = kPackHeader;
    std::vector<uint8_t> d;
    if (!io::ReadWholeFile(io::JoinPath(dir_, "index"), d, size_t{kIndexHeader} + size_t{kIndexEntry} * (64u << 20)))
        return;
    if (d.size() < kIndexHeader || Rd64(d.data()) != kIndexMagic || Rd64(d.data() + 8) != fingerprint_) return;
    const uint64_t end = Rd64(d.data() + 16);
    const uint32_t count = Rd32(d.data() + 24);
    if (Rd32(d.data() + 28) != 0 || d.size() != kIndexHeader + uint64_t{count} * kIndexEntry) return;
    if (end < kPackHeader || end > static_cast<uint64_t>(packSize)) return;
    if (Hash64(d.data() + kIndexHeader, d.size() - kIndexHeader, fingerprint_ ^ end) != Rd64(d.data() + 32)) return;
    const size_t first = out.size();
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = d.data() + kIndexHeader + size_t{i} * kIndexEntry;
        Entry en;
        en.size = Rd32(e + 4);
        en.requestHash = Rd64(e + 8);
        en.offset = Rd64(e + 16);
        if (en.offset < kPackHeader || en.size > kMaxBody || en.offset > end ||
            end - en.offset < FrameSpan(en.size)) {
            out.resize(first);  // inconsistent: ignore the whole index, scan instead
            return;
        }
        out.push_back({Rd32(e), en});
    }
    *packEnd = end;
}

uint64_t DiskCache::Scan(uint64_t from, uint64_t size, std::vector<std::pair<uint32_t, Entry>>& out) {
    uint64_t at = from;
    std::vector<uint8_t> body;
    while (size - at >= kFrameHeader) {
        uint8_t h[kFrameHeader];
        {
#if defined(_WIN32)
            std::lock_guard<std::mutex> io(ioMu_);
#endif
            if (!pack_->ReadAt(at, h, sizeof h)) break;
        }
        const uint32_t bodySize = Rd32(h + 4);
        if (Rd32(h) != kFrameMagic || bodySize > kMaxBody || FrameSpan(bodySize) > size - at) break;
        body.resize(bodySize);
        bool ok;
        {
#if defined(_WIN32)
            std::lock_guard<std::mutex> io(ioMu_);
#endif
            ok = pack_->ReadAt(at + kFrameHeader, body.data(), bodySize);
        }
        if (!ok) break;
        uint32_t pc = 0;
        uint64_t request = 0;
        if (Hash64(body.data(), bodySize, fingerprint_) != Rd64(h + 8) ||
            !PeekRecordKey(body.data(), bodySize, &pc, &request)) {
            // Intact framing, damaged contents: skip the frame (a torn write fails the framing checks instead).
            std::lock_guard<std::mutex> lock(mu_);
            ++stats_.badFrames;
            at += FrameSpan(bodySize);
            continue;
        }
        Entry e;
        e.requestHash = request;
        e.offset = at;
        e.size = bodySize;
        out.push_back({pc, e});
        at += FrameSpan(bodySize);
    }
    if (at != size) {
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.badFrames;
    }
    return at;
}

void DiskCache::AddLocked(uint32_t pc, const Entry& e) {
    std::vector<Entry>& v = map_[pc];
    for (const Entry& x : v)
        if (x.offset == e.offset) return;
    v.push_back(e);
    ++entries_;
}

bool DiskCache::KnownLocked(uint32_t pc, uint64_t requestHash) const {
    auto it = map_.find(pc);
    if (it == map_.end()) return false;
    for (const Entry& e : it->second)
        if (e.requestHash == requestHash) return true;
    return false;
}

void DiskCache::Refresh() {
    FileLock fl(fileMu_, *lock_, false);
    if (!fl.ok()) return;
    const int64_t size = pack_->Size();
    if (!HeaderValid(size)) return;  // nothing usable yet (the first writer initializes the pack)
    uint64_t from;
    {
        std::lock_guard<std::mutex> lock(mu_);
        from = knownEnd_;
    }
    std::vector<std::pair<uint32_t, Entry>> found;
    if (from < kPackHeader || from > static_cast<uint64_t>(size)) {
        LoadIndexFile(found, &from, size);
        std::lock_guard<std::mutex> lock(mu_);
        map_.clear();
        entries_ = 0;
    }
    const uint64_t end = Scan(from, static_cast<uint64_t>(size), found);
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [pc, e] : found) AddLocked(pc, e);
    knownEnd_ = end;
}

bool DiskCache::HasPc(uint32_t pc) const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return map_.find(pc) != map_.end();
}

void DiskCache::Candidates(uint32_t pc, std::vector<Entry>& out) const {
    out.clear();
    std::lock_guard<std::mutex> lock(mu_);
    auto it = map_.find(pc);
    if (it != map_.end()) out = it->second;
}

bool DiskCache::ReadBody(const Entry& e, std::vector<uint8_t>& body) {
    if (e.size > kMaxBody) return false;
    body.resize(size_t{kFrameHeader} + e.size);
    bool ok;
    {
#if defined(_WIN32)
        std::lock_guard<std::mutex> io(ioMu_);
#endif
        ok = pack_->ReadAt(e.offset, body.data(), body.size());
    }
    ok = ok && Rd32(body.data()) == kFrameMagic && Rd32(body.data() + 4) == e.size &&
         Hash64(body.data() + kFrameHeader, e.size, fingerprint_) == Rd64(body.data() + 8);
    if (!ok) {
        // Forget it, so the region compiled instead is stored again.
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.badFrames;
        for (auto& [pc, v] : map_) {
            for (size_t i = 0; i < v.size(); ++i)
                if (v[i].offset == e.offset) {
                    v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
                    --entries_;
                    break;
                }
        }
        return false;
    }
    body.erase(body.begin(), body.begin() + kFrameHeader);
    return true;
}

void DiskCache::Put(uint32_t pc, uint64_t requestHash, std::vector<uint8_t>&& body) {
    if (body.size() > kMaxBody) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_) return;
    if (KnownLocked(pc, requestHash)) {
        ++stats_.duplicates;
        return;
    }
    auto& qv = queued_[pc];
    for (uint64_t h : qv)
        if (h == requestHash) return;
    qv.push_back(requestHash);
    queue_.push_back({pc, requestHash, std::move(body)});
    if (!writer_.joinable()) writer_ = std::thread([this] { WriterLoop(); });
    wake_.notify_one();
}

void DiskCache::Flush() {
    std::unique_lock<std::mutex> lock(mu_);
    if (!writer_.joinable()) return;
    flushReq_ = true;
    wake_.notify_one();
    idle_.wait(lock, [&] { return (queue_.empty() && !writing_ && !indexDirty_) || !writer_.joinable(); });
}

DiskCache::Stats DiskCache::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    Stats s = stats_;
    s.entries = entries_;
    return s;
}

void DiskCache::WriterLoop() {
    std::unique_lock<std::mutex> lock(mu_);
    constexpr size_t kCoalesceCount = 256;
    constexpr auto kCoalesceWait = std::chrono::milliseconds(25);
    constexpr auto kIndexDelay = std::chrono::milliseconds(150);
    for (;;) {
        if (queue_.empty() && indexDirty_ && !stop_ && !flushReq_) {
            wake_.wait_for(lock, kIndexDelay, [&] { return stop_ || flushReq_ || !queue_.empty(); });
            if (queue_.empty() && indexDirty_) {
                writing_ = true;
                indexDirty_ = false;
                lock.unlock();
                {
                    FileLock fl(fileMu_, *lock_, true);
                    if (fl.ok()) WriteIndex();
                }
                lock.lock();
                writing_ = false;
                idle_.notify_all();
                continue;
            }
        }
        wake_.wait(lock, [&] { return stop_ || !queue_.empty() || (flushReq_ && indexDirty_); });
        if (queue_.empty()) {
            if (indexDirty_) {
                writing_ = true;
                indexDirty_ = false;
                lock.unlock();
                {
                    FileLock fl(fileMu_, *lock_, true);
                    if (fl.ok()) WriteIndex();
                }
                lock.lock();
                writing_ = false;
                idle_.notify_all();
            }
            if (stop_) break;
            flushReq_ = false;
            idle_.notify_all();
            continue;
        }
        if (!stop_ && !flushReq_ && queue_.size() < kCoalesceCount) {
            wake_.wait_for(lock, kCoalesceWait,
                           [&] { return stop_ || flushReq_ || queue_.size() >= kCoalesceCount; });
        }
        std::vector<Pending> batch = std::move(queue_);
        queue_.clear();
        queued_.clear();
        writing_ = true;
        const bool flushNow = stop_ || flushReq_;
        const bool forceIdx = flushNow && indexDirty_;
        if (flushNow) indexDirty_ = false;
        lock.unlock();
        const bool wrote = WriteBatch(batch, /*writeIndex=*/flushNow, /*forceIndex=*/forceIdx);
        lock.lock();
        if (wrote && !flushNow) indexDirty_ = true;
        if (flushNow && queue_.empty()) flushReq_ = false;
        writing_ = false;
        idle_.notify_all();
    }
    idle_.notify_all();
}

bool DiskCache::WriteBatch(std::vector<Pending>& batch, bool writeIndex, bool forceIndex) {
    FileLock fl(fileMu_, *lock_, true);
    const auto fail = [&] {
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.writeFailures;
        return false;
    };
    if (!fl.ok()) return fail();
    int64_t size = pack_->Size();
    if (size < 0) return fail();
    if (!HeaderValid(size)) {
        // Empty, foreign or damaged pack: start over (records of this fingerprint only ever live in this file).
        uint8_t h[kPackHeader] = {};
        Wr64(h, kPackMagic);
        Wr64(h + 8, fingerprint_);
        bool ok;
        {
#if defined(_WIN32)
            std::lock_guard<std::mutex> io(ioMu_);
#endif
            ok = pack_->Truncate(0) && pack_->WriteAt(0, h, sizeof h);
        }
        if (!ok) return fail();
        size = kPackHeader;
        std::lock_guard<std::mutex> lock(mu_);
        map_.clear();
        entries_ = 0;
        knownEnd_ = kPackHeader;
    }
    uint64_t from;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (knownEnd_ < kPackHeader || knownEnd_ > static_cast<uint64_t>(size)) {
            map_.clear();  // the file changed under us beyond what appending explains: rescan it
            entries_ = 0;
            knownEnd_ = kPackHeader;
        }
        from = knownEnd_;
    }
    std::vector<std::pair<uint32_t, Entry>> found;
    const uint64_t valid = Scan(from, static_cast<uint64_t>(size), found);
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [pc, e] : found) AddLocked(pc, e);
        knownEnd_ = valid;
    }
    if (valid != static_cast<uint64_t>(size)) {
        bool ok;
        {
#if defined(_WIN32)
            std::lock_guard<std::mutex> io(ioMu_);
#endif
            ok = pack_->Truncate(valid);
        }
        if (!ok) return fail();
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.truncations;
    }
    std::vector<uint8_t> buf;
    std::vector<std::pair<uint32_t, Entry>> added;
    std::unordered_map<uint32_t, std::vector<uint64_t>> addedKeys;
    uint64_t skipped = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (Pending& p : batch) {
            if (KnownLocked(p.pc, p.requestHash)) {
                ++skipped;
                continue;
            }
            auto& ak = addedKeys[p.pc];
            bool dup = false;
            for (uint64_t h : ak) dup |= (h == p.requestHash);
            if (dup) continue;
            ak.push_back(p.requestHash);
            Entry e;
            e.requestHash = p.requestHash;
            e.offset = valid + buf.size();
            e.size = static_cast<uint32_t>(p.body.size());
            uint8_t h[kFrameHeader];
            Wr32(h, kFrameMagic);
            Wr32(h + 4, e.size);
            Wr64(h + 8, Hash64(p.body.data(), p.body.size(), fingerprint_));
            buf.insert(buf.end(), h, h + kFrameHeader);
            buf.insert(buf.end(), p.body.begin(), p.body.end());
            buf.resize(e.offset - valid + FrameSpan(e.size), 0);
            added.push_back({p.pc, e});
        }
        stats_.duplicates += skipped;
    }
    if (!buf.empty()) {
        bool ok;
        {
#if defined(_WIN32)
            std::lock_guard<std::mutex> io(ioMu_);
#endif
            ok = pack_->WriteAt(valid, buf.data(), buf.size());
            if (!ok) pack_->Truncate(valid);
        }
        if (!ok) return fail();
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [pc, e] : added) AddLocked(pc, e);
        knownEnd_ = valid + buf.size();
        stats_.appended += added.size();
    }
    const bool dirty = !buf.empty() || !found.empty();
    if (writeIndex && (dirty || forceIndex)) WriteIndex();
    return dirty;
}

void DiskCache::WriteIndex() {
    std::vector<uint8_t> d(kIndexHeader);
    uint64_t end;
    {
        std::lock_guard<std::mutex> lock(mu_);
        end = knownEnd_;
        d.reserve(kIndexHeader + entries_ * kIndexEntry);
        for (const auto& [pc, v] : map_) {
            for (const Entry& e : v) {
                uint8_t x[kIndexEntry];
                Wr32(x, pc);
                Wr32(x + 4, e.size);
                Wr64(x + 8, e.requestHash);
                Wr64(x + 16, e.offset);
                d.insert(d.end(), x, x + kIndexEntry);
            }
        }
    }
    Wr64(d.data(), kIndexMagic);
    Wr64(d.data() + 8, fingerprint_);
    Wr64(d.data() + 16, end);
    Wr32(d.data() + 24, static_cast<uint32_t>((d.size() - kIndexHeader) / kIndexEntry));
    Wr32(d.data() + 28, 0);
    Wr64(d.data() + 32, Hash64(d.data() + kIndexHeader, d.size() - kIndexHeader, fingerprint_ ^ end));
    const std::string tmp = io::JoinPath(dir_, "index.tmp");
    if (!io::WriteWholeFile(tmp, d.data(), d.size()) || !io::ReplaceFileAtomic(tmp, io::JoinPath(dir_, "index"))) {
        io::RemoveFile(tmp);
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.writeFailures;
    }
}

}  // namespace poyopc::rt
