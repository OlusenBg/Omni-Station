// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/unordered/unordered_flat_map.hpp>

#include "common/container/unordered_map.h"

namespace Dynarmic {

/// 0.6.0 (agent M, PS4 jit-sharded-tables; /data/switch-emu/jit-sharded-tables-off turns it off):
/// a ::Common::unordered_map (boost::unordered_flat_map) split into a power-of-two number of
/// independent maps ("shards") by a hash of the key.
///
/// Why: a flat map keeps all its elements in ONE allocation that doubles when it fills - and,
/// because of boost's anti-drift rule, is also re-allocated at the SAME size after many erases
/// (the JIT's ring cache erases a quarter of its entries at every segment reuse). The emitter's
/// fastmem site table (64 bytes an entry, 300-600k entries per core in Zelda TotK) then asks the
/// app heap for 30.5 MiB (2^15 groups) or 61 MiB (2^16 groups) in one piece, while the old array
/// is still alive. With the heaps nearly full that failed: operator new(31981568) -> bad_alloc
/// inside A64EmitX64::Emit (noexcept) -> abort (reg060, 1 Zelda run in 3). Split into 64 shards the
/// same entries need 64 arrays of ~0.5-1 MiB, each re-allocated on its own.
///
/// With one shard (the default, and the off switch) this is exactly one flat map, as before.
/// Lookups add one multiply; iterators are invalidated like a flat map's (by any insert into the
/// same shard), so code written for the flat map stays correct.
template<class Key, class T, class Hash = std::hash<Key>>
class PS4ShardedMap {
public:
    using Shard = ::Common::unordered_map<Key, T, Hash>;
    using key_type = Key;
    using mapped_type = T;
    using value_type = typename Shard::value_type;
    using size_type = std::size_t;
    static constexpr std::size_t max_shards = 256;

    template<bool Const>
    class Iter {
        using Owner = std::conditional_t<Const, const PS4ShardedMap, PS4ShardedMap>;
        using Inner = std::conditional_t<Const, typename Shard::const_iterator, typename Shard::iterator>;

    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = typename Shard::value_type;
        using difference_type = std::ptrdiff_t;
        using reference = std::conditional_t<Const, const value_type&, value_type&>;
        using pointer = std::conditional_t<Const, const value_type*, value_type*>;

        Iter() = default;
        Iter(Owner* owner_, std::size_t shard_, Inner it_)
                : owner{owner_}, shard{shard_}, it{it_} {}
        /// iterator -> const_iterator
        template<bool C = Const, typename = std::enable_if_t<C>>
        Iter(const Iter<false>& o)
                : owner{o.owner}, shard{o.shard}, it{o.it} {}

        reference operator*() const { return *it; }
        pointer operator->() const { return &*it; }
        Iter& operator++() {
            ++it;
            SkipEmpty();
            return *this;
        }
        Iter operator++(int) {
            Iter old = *this;
            ++*this;
            return old;
        }
        /// end() is (any owner, shard == shard count); its inner iterator is never compared.
        friend bool operator==(const Iter& a, const Iter& b) {
            if (a.shard != b.shard)
                return false;
            if (a.owner == nullptr || a.shard >= a.owner->shards.size())
                return true;
            return a.it == b.it;
        }
        friend bool operator!=(const Iter& a, const Iter& b) { return !(a == b); }

        // (Public: the map and the iterator <-> const_iterator conversion use them.)
        /// Moves past the end of empty (or finished) shards to the next element, or to end().
        void SkipEmpty() {
            while (it == owner->shards[shard].end()) {
                if (++shard >= owner->shards.size())
                    return;
                it = owner->shards[shard].begin();
            }
        }

        Owner* owner = nullptr;
        std::size_t shard = 0;
        Inner it{};
    };
    using iterator = Iter<false>;
    using const_iterator = Iter<true>;

    PS4ShardedMap()
            : shards(1) {}

    /// Sets the number of shards (rounded up to a power of two, 1 to max_shards). Only while the
    /// map is empty (at emitter creation); anything in it is dropped.
    void SetShardCount(std::size_t n) {
        std::size_t count = 1;
        unsigned bits = 0;
        while (count < n && count < max_shards) {
            count <<= 1;
            bits++;
        }
        std::vector<Shard> fresh(count);
        shards.swap(fresh);
        shift = bits ? 64 - bits : 0;
    }
    std::size_t ShardCount() const { return shards.size(); }

    iterator begin() {
        iterator i{this, 0, shards[0].begin()};
        i.SkipEmpty();
        return i;
    }
    iterator end() { return iterator{this, shards.size(), typename Shard::iterator{}}; }
    const_iterator begin() const {
        const_iterator i{this, 0, shards[0].begin()};
        i.SkipEmpty();
        return i;
    }
    const_iterator end() const { return const_iterator{this, shards.size(), typename Shard::const_iterator{}}; }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }

    iterator find(const Key& key) {
        const std::size_t s = ShardOf(key);
        const auto it = shards[s].find(key);
        return it == shards[s].end() ? end() : iterator{this, s, it};
    }
    const_iterator find(const Key& key) const {
        const std::size_t s = ShardOf(key);
        const auto it = shards[s].find(key);
        return it == shards[s].end() ? end() : const_iterator{this, s, it};
    }
    size_type count(const Key& key) const { return shards[ShardOf(key)].count(key); }
    bool contains(const Key& key) const { return shards[ShardOf(key)].contains(key); }

    T& operator[](const Key& key) { return shards[ShardOf(key)][key]; }

    /// emplace(key, mapped-value constructor arguments...), like the flat map's.
    template<class... Args>
    std::pair<iterator, bool> emplace(const Key& key, Args&&... args) {
        const std::size_t s = ShardOf(key);
        auto [it, inserted] = shards[s].emplace(key, std::forward<Args>(args)...);
        return {iterator{this, s, it}, inserted};
    }

    size_type erase(const Key& key) { return shards[ShardOf(key)].erase(key); }

    /// Erases every element for which pred(element) is true; returns how many.
    template<class Pred>
    size_type erase_if(Pred pred) {
        size_type n = 0;
        for (Shard& shard : shards)
            n += boost::unordered::erase_if(shard, pred);
        return n;
    }

    void clear() {
        for (Shard& shard : shards)
            shard.clear();
    }
    size_type size() const {
        size_type n = 0;
        for (const Shard& shard : shards)
            n += shard.size();
        return n;
    }
    bool empty() const { return size() == 0; }
    /// Element slots allocated over all shards (for the cache statistics).
    size_type bucket_count() const {
        size_type n = 0;
        for (const Shard& shard : shards)
            n += shard.bucket_count();
        return n;
    }

private:
    std::size_t ShardOf(const Key& key) const {
        if (shift == 0)
            return 0;
        // The upper bits of a mixed hash (murmur3's finaliser steps): independent of the bits
        // boost's own post-mixing uses to place the key inside the shard.
        std::uint64_t h = static_cast<std::uint64_t>(Hash{}(key));
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ull;
        h ^= h >> 33;
        return static_cast<std::size_t>(h >> shift);
    }

    std::vector<Shard> shards;
    unsigned shift = 0;  ///< 64 - log2(shard count); 0 = one shard
};

}  // namespace Dynarmic
