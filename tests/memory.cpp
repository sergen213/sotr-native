// The memory manager on a fake device that counts what is alive and how much it holds.
#include "../memory.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#define CHECK(x) do { if(!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1); } } while(0)
using namespace sotr;
constexpr uint64_t mb=1ull<<20;

// Frames complete only when told to.
std::atomic<uint64_t> recorded{1},finished{0};
uint64_t sotr::frameValue() { return recorded; }
bool sotr::completed(uint64_t frame) { return frame<=finished; }

struct Memory { uint64_t size; uint32_t type; std::vector<std::byte> bytes; };
std::mutex guard;
std::map<uint64_t,Memory> memories;
std::map<uint64_t,uint64_t> buffers;
std::set<uint64_t> structures;
uint64_t handles,capacity=1024*mb;
template<class T> T handle(uint64_t n) { T out;static_assert(sizeof(out)==sizeof(n));std::memcpy(&out,&n,sizeof(n));return out; }
template<class T> uint64_t number(T h) { uint64_t n;std::memcpy(&n,&h,sizeof(n));return n; }
uint64_t held() { std::lock_guard lock(guard);uint64_t sum=0;for(const auto& [h,m]:memories)if(m.type==0)sum+=m.size;return sum; }
size_t alive() { std::lock_guard lock(guard);return memories.size()+buffers.size()+structures.size(); }

VKAPI_ATTR void VKAPI_CALL properties(VkPhysicalDevice,VkPhysicalDeviceMemoryProperties* m) {
    *m={};
    m->memoryHeapCount=2;
    m->memoryHeaps[0]={capacity,VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    m->memoryHeaps[1]={64ull<<30,0};
    m->memoryTypeCount=2;
    m->memoryTypes[0]={VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,0};
    m->memoryTypes[1]={VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,1};
}
VKAPI_ATTR void VKAPI_CALL properties2(VkPhysicalDevice p,VkPhysicalDeviceMemoryProperties2* m) {
    properties(p,&m->memoryProperties);
    auto* budget=static_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(m->pNext);
    budget->heapBudget[0]=capacity;
    budget->heapUsage[0]=held();
}
VKAPI_ATTR VkResult VKAPI_CALL extensions(VkPhysicalDevice,const char*,uint32_t* n,VkExtensionProperties* out) {
    if(out)std::strcpy(out->extensionName,VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    *n=1;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL allocate(VkDevice,const VkMemoryAllocateInfo* i,const VkAllocationCallbacks*,VkDeviceMemory* out) {
    if(i->memoryTypeIndex==0 && held()+i->allocationSize>capacity)return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    std::lock_guard lock(guard);
    memories[++handles]={i->allocationSize,i->memoryTypeIndex,{}};
    *out=handle<VkDeviceMemory>(handles);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL release(VkDevice,VkDeviceMemory m,const VkAllocationCallbacks*) {
    std::lock_guard lock(guard);
    if(number(m))CHECK(memories.erase(number(m))==1);
}
VKAPI_ATTR VkResult VKAPI_CALL create(VkDevice,const VkBufferCreateInfo* i,const VkAllocationCallbacks*,VkBuffer* out) {
    std::lock_guard lock(guard);
    buffers[++handles]=i->size;
    *out=handle<VkBuffer>(handles);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroy(VkDevice,VkBuffer b,const VkAllocationCallbacks*) {
    std::lock_guard lock(guard);
    if(number(b))CHECK(buffers.erase(number(b))==1);
}
VKAPI_ATTR void VKAPI_CALL destroyStructure(VkDevice,VkAccelerationStructureKHR s,const VkAllocationCallbacks*) {
    std::lock_guard lock(guard);
    CHECK(structures.erase(number(s))==1);
}
VKAPI_ATTR void VKAPI_CALL requirements(VkDevice,VkBuffer b,VkMemoryRequirements* r) {
    std::lock_guard lock(guard);
    *r={buffers.at(number(b)),256,3};
}
VKAPI_ATTR VkResult VKAPI_CALL bind(VkDevice,VkBuffer,VkDeviceMemory,VkDeviceSize) { return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL map(VkDevice,VkDeviceMemory m,VkDeviceSize,VkDeviceSize,VkMemoryMapFlags,void** out) {
    std::lock_guard lock(guard);
    auto& memory=memories.at(number(m));
    memory.bytes.resize(memory.size);
    *out=memory.bytes.data();
    return VK_SUCCESS;
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL address(VkDevice,const VkBufferDeviceAddressInfo* i) { return number(i->buffer)<<32; }

// The worker answers in its own time.
template<class F> bool soon(F done) {
    for(int i=0;i<5000;++i) {
        if(done())return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}
void nextFrame(uint64_t lag=2) {
    ++recorded;
    if(recorded>lag)finished=recorded-lag;
    collectRetired();
}

int main() {
    vkGetPhysicalDeviceMemoryProperties=properties;
    vkGetPhysicalDeviceMemoryProperties2=properties2;
    vkEnumerateDeviceExtensionProperties=extensions;
    vkAllocateMemory=allocate;
    vkFreeMemory=release;
    vkCreateBuffer=create;
    vkDestroyBuffer=destroy;
    vkDestroyAccelerationStructureKHR=destroyStructure;
    vkGetBufferMemoryRequirements=requirements;
    vkBindBufferMemory=bind;
    vkMapMemory=map;
    vkGetBufferDeviceAddress=address;
    Device d{};
    d.device=handle<VkDevice>(1);
    d.physical=handle<VkPhysicalDevice>(1);
    constexpr VkBufferUsageFlags usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    capacity=1024*mb;

    // Lifetimes: nothing goes while a recorded frame may still use it.
    Block block;
    CHECK(createBlock(d,10*mb,usage,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,block) && block.address);
    structures.insert(77);
    const auto use=frameValue();
    retire(d,block);
    retire(d,handle<VkAccelerationStructureKHR>(77));
    CHECK(!block.buffer && alive()==3);
    collectRetired();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(alive()==3); // The GPU is still busy with that frame.
    finished=use;
    collectRetired();
    CHECK(soon([] { return alive()==0; }));
    // Without a frame to wait for, finishing destroys what is left at once.
    CHECK(createBlock(d,10*mb,usage,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,block));
    ++recorded;
    retire(d,block);
    finishMemory();
    CHECK(alive()==0);

    // What the game destroys stays one frame longer, also when our own things go at once.
    const auto theirs=[&] {
        VkDeviceMemory memory{};
        VkBuffer buffer{};
        const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,mb,0};
        const VkBufferCreateInfo contents{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,nullptr,0,mb};
        CHECK(vkAllocateMemory(d.device,&info,nullptr,&memory)==VK_SUCCESS && vkCreateBuffer(d.device,&contents,nullptr,&buffer)==VK_SUCCESS);
        retire(d,VK_OBJECT_TYPE_DEVICE_MEMORY,number(memory));
        retire(d,VK_OBJECT_TYPE_BUFFER,number(buffer));
        return frameValue();
    };
    finished=theirs();
    collectRetired();
    finishMemory();
    CHECK(alive()==2 && !freeRetired());
    ++finished;
    collectRetired(); // Starts the thread again.
    CHECK(soon([] { return alive()==0; }));
    // At once when the game has no room left, and when the device goes.
    finished=theirs()+1;
    CHECK(freeRetired() && alive()==0);
    recorded+=5;
    theirs();
    finishMemory(true);
    CHECK(alive()==0);
    // From any thread, while ours are being finished.
    {
        std::vector<std::jthread> threads;
        for(int i=0;i<4;++i)threads.emplace_back([&] { for(int k=0;k<200;++k)theirs(); });
        for(int i=0;i<50;++i)finishMemory(),collectRetired();
    }
    finishMemory(true);
    CHECK(alive()==0);

    // The arena of the frames: wraps around, never into a part that is still read.
    FrameArena arena;
    CHECK(!arena.next() && arena.open(d,1000,usage));
    CHECK(!arena.take(16).data); // No frame has started.
    std::map<uint64_t,uint64_t> writtenIn; // Offset, and the frame that used it last.
    for(int i=0;i<100;++i) {
        nextFrame();
        CHECK(arena.next());
        const auto a=arena.take(300),b=arena.take(500);
        CHECK(a.data && b.data && b.offset>=a.offset+300 && a.offset%256==0 && b.offset%256==0);
        CHECK(a.address-a.offset==b.address-b.offset && a.data-a.offset==b.data-b.offset);
        CHECK(!arena.take(1).data); // 512 + 512 of 1024 bytes are gone.
        for(const auto& s:{a,b}) {
            if(const auto it=writtenIn.find(s.offset);it!=writtenIn.end())CHECK(completed(it->second));
            writtenIn[s.offset]=frameValue();
        }
        std::memset(a.data,1,300);
        std::memset(b.data,1,500);
    }
    CHECK(writtenIn.size()==16); // Eight parts, two slices each.
    // The GPU hangs behind: refuse rather than overwrite, and go on when it is back.
    int granted=0;
    for(int i=0;i<20;++i) {
        ++recorded;
        granted+=arena.next();
    }
    CHECK(granted>=5 && granted<=8 && !arena.take(16).data);
    finished=recorded-1;
    CHECK(arena.next() && arena.take(16).data);
    arena.close();
    // A part's users begin after the present that asked for it: it lasts one frame longer.
    CHECK(arena.open(d,1000,usage));
    for(int i=0;i<8;++i)CHECK(arena.next());
    finished=recorded.load();
    CHECK(!arena.next());
    ++finished;
    CHECK(arena.next());
    finished=recorded-1;
    arena.close();
    CHECK(alive()==0);

    // Growth: the old block serves until the new one is there, and lives until its last frame is done.
    ResizableBlock grown;
    CHECK(grown.open(d,usage,64*mb,2048*mb) && held()==64*mb);
    const auto first=grown->buffer;
    grown.demand(100*mb,512*mb,true);
    CHECK(grown->buffer==first && grown.reserved()==128*mb); // The budget of the others counts it already.
    CHECK(soon([&] { return grown.adopt(); }));
    CHECK(grown->size==128*mb && grown->buffer!=first && held()==192*mb);
    collectRetired();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(held()==192*mb);
    for(int i=0;i<3;++i)nextFrame();
    CHECK(soon([] { return held()==128*mb; }));
    // Enough for a while. After long disuse it goes back, but not below the start.
    for(uint32_t i=0;i<Sizing::patience+Sizing::rest+10 && grown->size>64*mb;++i) {
        nextFrame();
        grown.demand(20*mb,512*mb,false);
        if(grown.reserved()==128*mb && i>=Sizing::patience)std::this_thread::sleep_for(std::chrono::milliseconds(1));
        grown.adopt();
    }
    CHECK(soon([&] { grown.adopt();return grown->size==64*mb; }));
    for(int i=0;i<3;++i)nextFrame();
    CHECK(soon([] { return held()==64*mb; }));

    // Out of memory: keep what there is, leak nothing, and don't ask in every frame.
    capacity=150*mb;
    for(uint32_t i=0;i<Sizing::rest+1;++i)grown.demand(100*mb,512*mb,true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!grown.adopt() && grown->size==64*mb && held()==64*mb && alive()==2);
    grown.demand(100*mb,512*mb,true); // Learns of the failure.
    CHECK(grown.reserved()==64*mb);
    for(uint32_t i=0;i<Sizing::retry/2;++i)grown.demand(100*mb,512*mb,true);
    CHECK(grown.reserved()==64*mb);
    capacity=1024*mb;
    for(uint32_t i=0;i<Sizing::retry;++i)grown.demand(100*mb,512*mb,true);
    CHECK(soon([&] { return grown.adopt(); }) && grown->size==128*mb);
    // Closing with a request under way.
    for(uint32_t i=0;i<Sizing::rest+1;++i)grown.demand(200*mb,512*mb,true);
    CHECK(grown.reserved()==256*mb);
    finishMemory();
    grown.close();
    CHECK(alive()==0);
    // A block that does not fit at all leaves nothing behind, and the next one works.
    CHECK(!grown.open(d,usage,2000*mb,4096*mb) && alive()==0);
    CHECK(grown.open(d,usage,64*mb,2048*mb));
    finishMemory();
    grown.close();
    CHECK(alive()==0);
}
