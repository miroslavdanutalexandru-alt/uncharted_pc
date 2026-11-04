// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <mutex>
#include <unordered_map>
namespace VideoCore {
// Keep clear notifications across depth-image replacement, never across guest unmapping.
class RetiredHtiles {
    struct Entry { uint64_t depth, size; bool cleared; };
    std::mutex mutex;
    std::unordered_map<uint64_t, Entry> entries;
    static bool Overlaps(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
        return n && m && (a <= b ? b - a < n : a - b < m);
    }
public:
    void Retire(uint64_t htile, uint64_t depth, uint64_t size) {
        std::scoped_lock lock{mutex};
        if (entries.size() >= 256) entries.clear();
        entries[htile] = {depth, size, false};
    }
    void Clear(uint64_t htile) {
        std::scoped_lock lock{mutex};
        auto it = entries.find(htile);
        if (it != entries.end()) it->second.cleared = true;
    }
    bool TakeClear(uint64_t htile, uint64_t depth, bool live) {
        std::scoped_lock lock{mutex};
        auto it = entries.find(htile);
        if (it == entries.end()) return false;
        const bool apply = it->second.cleared && it->second.depth == depth && !live;
        entries.erase(it);
        return apply;
    }
    void Forget(uint64_t address, uint64_t size) {
        std::scoped_lock lock{mutex};
        for (auto it = entries.begin(); it != entries.end();) {
            if (Overlaps(address, size, it->first, 1) ||
                Overlaps(address, size, it->second.depth, it->second.size))
                it = entries.erase(it);
            else ++it;
        }
    }
};
}
