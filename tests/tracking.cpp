#include "../tracking.hpp"
#include <cstdio>
#include <cstdlib>
#include <thread>

#define CHECK(x) do { if(!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::exit(1); } } while(0)
using Set=struct SetT*;
using Pool=struct PoolT*;
struct Data { int value=0; };
// Handles and their records are per type, as in the layer: one instance each.
// Small levels, so that the last part fills more than one of them.
sotr::PoolRecords<Set,Pool,Data,6,64> records;

Set set(uintptr_t i) { return reinterpret_cast<Set>(0x10000+i*64); }
Pool pool(uintptr_t i) { return reinterpret_cast<Pool>(i); }

int main() {
    Set a[]{set(1),set(2)};
    CHECK(!records.find(nullptr));
    records.allocate(pool(1),2,a);
    CHECK(!records.find(a[0])); // Allocated, never written.
    records.update(a[0])->value=5;
    CHECK(records.find(a[0])->value==5 && !records.find(a[1]));
    // The same handle after a pool reset must not show its previous contents.
    records.reset(pool(1));
    records.allocate(pool(1),1,a);
    CHECK(!records.find(a[0]));
    CHECK(records.update(a[0])->value==0);
    // A destroyed pool's handle can return from another one, on another thread.
    records.destroy(pool(1));
    std::thread([&] {
        records.allocate(pool(2),1,a);
        records.update(a[0])->value=7;
    }).join();
    CHECK(records.find(a[0])->value==7);
    records.destroy(pool(1)); // No longer owns it.
    CHECK(records.find(a[0])->value==7);
    // A driver that never reuses handles must not grow the table forever.
    for(uintptr_t i=0;i<100;++i) {
        Set fresh=set(1000+i);
        records.allocate(pool(3),1,&fresh);
        records.update(fresh)->value=1;
    }
    records.reset(pool(3));
    CHECK(!records.find(set(1000)));
    // Workers own their pools; only the table is shared.
    std::thread workers[8];
    for(uintptr_t w=0;w<8;++w)workers[w]=std::thread([w] {
        for(int round=0;round<200;++round) {
            for(uintptr_t i=0;i<50;++i) {
                Set s=set(5000+1000*w+i);
                records.allocate(pool(10+w),1,&s);
                if(records.find(s))std::exit(2);
                const auto data=records.update(s);
                if(!data)std::exit(4);
                data->value=int(w*1000+i);
            }
            for(uintptr_t i=0;i<50;++i){
                const auto data=records.find(set(5000+1000*w+i));
                if(!data || data->value!=int(w*1000+i))std::exit(3);
            }
            if(round%50==49)records.destroy(pool(10+w));
            else records.reset(pool(10+w));
        }
    });
    for(auto& w:workers)w.join();
    // Out of slots: untracked, not wrong.
    Set lost{};
    for(uintptr_t i=0;i<4000 && !lost;++i) {
        Set s=set(100000+i);
        records.allocate(pool(50),1,&s);
        if(!records.update(s))lost=s;
    }
    CHECK(lost && !records.find(lost) && records.update(set(100000)));
}
