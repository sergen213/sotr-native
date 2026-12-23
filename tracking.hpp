#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace sotr {
inline uint64_t mixHandle(const void* handle) { return reinterpret_cast<uint64_t>(handle)*0x9e3779b97f4a7c15u; }

// Direct-mapped lookup cache, one per thread. Owners bump the version before a
// key can change its meaning, so a hit needs neither a lock nor a hash table.
template<class Key,class Value,unsigned bits> class Recent {
    struct Entry { Key key; uint64_t version; Value value; } entries[1u<<bits]{};
public:
    template<class Load> Value find(Key key,uint64_t version,Load&& load) {
        auto& entry=entries[mixHandle(key)>>(64-bits)];
        if(entry.key!=key || entry.version!=version)entry={key,version,load()};
        return entry.value;
    }
};

// One record per descriptor set, for the life of the process. Sixteen workers allocate and write thousands of
// sets per frame, so nothing here may wait: Vulkan already forbids concurrent
// access to one pool, or to a set that is being updated, and that leaves only
// the table to share. Drivers hand out the same handles again after a pool
// reset. Records therefore stay for the life of the pool: a reset costs nothing,
// and allocation empties the record.
template<class Set,class Pool,class Data,unsigned bits=18,size_t limit=16384> class PoolRecords {
    struct Record { Data data{}; Pool pool{}; bool written{}; };
    struct Slot { std::atomic<Set> set; std::atomic<Record*> record; };
    // Each level is four times larger than the previous one, and allocated only
    // when that is half full. Slots are reused but never return to empty.
    static constexpr unsigned levels=3;
    struct Level { std::atomic<Slot*> slots; std::atomic<uint32_t> used; } table[levels]{};
    std::mutex mutex; // Pool ownership and growth. Rare once handles repeat.
    std::unordered_map<Pool,std::vector<Set>> pools;

    static Set removed() { return reinterpret_cast<Set>(~uintptr_t{}); }
    static uint32_t capacity(unsigned level) { return 1u<<(bits+2*level); }
    // Visits a key's probe sequence until the callback accepts a slot.
    template<class Visit> static Slot* probe(Slot* slots,unsigned level,Set set,Visit&& visit) {
        const uint32_t mask=capacity(level)-1;
        for(uint32_t i=mixHandle(set)>>(64-bits-2*level);;i=(i+1)&mask) {
            Set key=slots[i].set.load(std::memory_order_acquire);
            if(visit(slots[i],key))return &slots[i];
            if(!key)return nullptr;
        }
    }
    Slot* locate(Set set) {
        for(unsigned l=0;l<levels;++l) {
            const auto slots=table[l].slots.load(std::memory_order_acquire);
            if(!slots)break;
            if(auto slot=probe(slots,l,set,[&](Slot&,Set& key){ return key==set; }))return slot;
        }
        return nullptr;
    }
    // Only the thread that just allocated a set can insert it, so two threads
    // may compete for a slot but never for the same key.
    Record* insert(Set set) {
        for(unsigned l=0;l<levels;++l) {
            auto& level=table[l];
            auto slots=level.slots.load(std::memory_order_acquire);
            if(!slots) {
                std::lock_guard guard(mutex);
                slots=level.slots.load(std::memory_order_relaxed);
                if(!slots)level.slots.store(slots=new Slot[capacity(l)]{},std::memory_order_release);
            }
            const bool full=level.used.load(std::memory_order_relaxed)>=capacity(l)/2;
            const auto slot=probe(slots,l,set,[&](Slot& s,Set& key) {
                const bool fresh=!key;
                if(key!=removed() && (key || full))return false;
                // A failed exchange leaves the winner's key, so the search goes on.
                if(!s.set.compare_exchange_strong(key,set,std::memory_order_acq_rel))return false;
                if(fresh)level.used.fetch_add(1,std::memory_order_relaxed);
                return true;
            });
            if(!slot)continue;
            const auto record=new Record;
            slot->record.store(record,std::memory_order_release);
            return record;
        }
        return nullptr; // Untracked. Its users keep the game's own path.
    }
    Record* record(Set set) {
        const auto slot=set?locate(set):nullptr;
        return slot?slot->record.load(std::memory_order_acquire):nullptr;
    }
public:
    void allocate(Pool pool,uint32_t count,const Set* sets) {
        for(uint32_t i=0;i<count;++i) {
            auto r=record(sets[i]);
            if(r) {
                r->data={};
                r->written=false;
            } else if(!(r=insert(sets[i])))continue;
            if(r->pool==pool)continue;
            r->pool=pool;
            std::lock_guard guard(mutex);
            pools[pool].push_back(sets[i]);
        }
    }
    Data* update(Set set) {
        const auto r=record(set);
        if(!r)return nullptr;
        r->written=true;
        return &r->data;
    }
    // Null until the current allocation was written.
    const Data* find(Set set) {
        const auto r=record(set);
        return r && r->written?&r->data:nullptr;
    }
    void destroy(Pool pool) {
        std::vector<Set> sets;
        {
            std::lock_guard guard(mutex);
            if(auto node=pools.extract(pool))sets=std::move(node.mapped());
        }
        for(auto set:sets) {
            const auto slot=locate(set);
            const auto r=slot?slot->record.load(std::memory_order_acquire):nullptr;
            // A driver may have moved the handle to another live pool.
            if(!r || r->pool!=pool)continue;
            slot->record.store(nullptr,std::memory_order_relaxed);
            slot->set.store(removed(),std::memory_order_release);
            delete r;
        }
    }
    // Only a driver that never reuses handles gets past the limit.
    void reset(Pool pool) {
        {
            std::lock_guard guard(mutex);
            const auto it=pools.find(pool);
            if(it==pools.end() || it->second.size()<=limit)return;
        }
        destroy(pool);
    }
};
} // namespace sotr
