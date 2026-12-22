#include "culling.hpp"
#include "geometry.hpp"
#include "menu.hpp"
#include "profile.hpp"
#include "receiver_mesh.comp.h"
#include "strip_tail.comp.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <vector>

namespace sotr {
namespace {
constexpr VkDeviceSize stride = 4 * sizeof(float), triangleBytes = 3 * stride;
constexpr VkDeviceSize gridStride=3*sizeof(float);
struct Grid {
    uint32_t triangles{}, maxVertex{};
    VkDeviceSize bytes() const {
        return triangles*3*sizeof(uint32_t)+(maxVertex+1)*gridStride;
    }
};
// For C x R cells, (C+1)(R+1) <= 2CR+2, with equality on single-cell-wide grids.
// Index zero is reserved, so the last corner index equals the corner count.
constexpr uint32_t gridVertexLimit(uint32_t triangles) { return triangles+2; }
// Partition by cascade and material so parallel recording order cannot
// crowd out nearby geometry. Alpha vertices include a second vec4 (UV).
constexpr uint32_t maxTriangles = 7'200'000, slots = 2, samples = 32;
constexpr uint32_t geometryCount = 2*shadowCascades;
constexpr VkExtent2D referenceSize{3840,2160};
constexpr VkDeviceSize sceneBudget(VkDeviceSize heap, bool shared) {
    if(shared || heap <= (16ull << 30))return std::min<VkDeviceSize>(1856ull << 20,heap/12);
    return std::min<VkDeviceSize>(3ull << 30,heap/8);
}
// Keep the final cascade of a four-cascade view on the game's distant map.
constexpr uint32_t cascadeCount(unsigned quality) {
    return std::min(quality,shadowCascades-1);
}
constexpr VkDeviceSize filterBytes(uint32_t width,uint32_t height) {
    const VkDeviceSize w=width,h=height;
    return 8*(w*h+2*((w+1)/2)*((h+1)/2));
}
struct CapturedCutout {
    uint32_t end;
    CutoutMaterial data;
    uint32_t draws=1;
};
bool sameMaterial(const CutoutMaterial& a,const CutoutMaterial& b) {
    return a.image.imageView==b.image.imageView && a.image.sampler==b.image.sampler &&
           a.mask.imageView==b.mask.imageView &&
           a.constants.buffer==b.constants.buffer && a.constants.offset==b.constants.offset &&
           a.material==b.material && a.cutoff==b.cutoff;
}
struct CutoutDraw {
    uint32_t end, texture;
    CasterMaterial material;
    float cutoff;
};
static_assert(sizeof(CutoutDraw)==16);
// One inclusive material range per 2048 primitives. Most foliage hits
// resolve from this single load, even when a cascade has hundreds of draws.
constexpr uint32_t blockShift=11, blockCount=2048-shadowCascades;
constexpr VkDeviceSize indexBytes=(blockCount+shadowCascades)*sizeof(uint32_t);
static_assert(maxDraws<=65536);
static_assert(uint32_t(CasterMaterial::MaskedAlpha)==6);
static_assert(uint32_t(CasterMaterial::LayeredTerrain)==9);
constexpr VkDeviceSize materialBytes=64;
// Cached meshes follow a fixed block for the streams, whose instance indices
// the cutout shader tells apart. Each cached cutout has a material and a first vertex.
constexpr uint32_t firstCached=8, maxInstances=8192;
struct CachedCutout { uint32_t material, vertex; };
constexpr VkDeviceSize tableBytes=indexBytes+maxDraws*(sizeof(CutoutDraw)+materialBytes);
constexpr VkDeviceSize instanceBytes=(firstCached+maxInstances)*sizeof(VkAccelerationStructureInstanceKHR);
bool enabled(const char* key) {
    auto v=std::getenv(key);
    return !v || std::strcmp(v,"0");
}
// Placed meshes match a fresh capture. Holding the far cascade does change
// frames that would otherwise fall back to its shadow map.
const bool cacheMeshes=enabled("SOTR_SHADOW_CACHE"), holdFarCascade=enabled("SOTR_SHADOW_HOLD");
bool cullingAllowed() { return !abOff(); }
constexpr uint32_t minCulled=400'000;
struct Stream {
    uint32_t capacity{}, count{};
    VkDeviceSize offset{};
};
// The distant cascade stays raster. Its solid ID identifies the sun grid;
// its unused cutout slot holds a mutually exclusive standalone spot mesh.
constexpr uint32_t receiverSlot=shadowCascades-1, meshSlot=geometryCount-1, topSlot=geometryCount;
struct Structure {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress scratch{};
    VkAccelerationStructureInstanceKHR instance{};
};
constexpr auto xfbStage = VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT;
constexpr auto xfbWrite = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT;
constexpr VkPipelineStageFlags geometryStage = VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
constexpr auto buildStage = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
constexpr auto asRead = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
constexpr auto asWrite = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
constexpr auto computeStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
constexpr VkDescriptorType meshBindings[] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
constexpr uint32_t maxStrips=64;
constexpr VkDeviceSize counterBytes=maxStrips*sizeof(uint32_t);
// A layer's cached meshes, already placed in its light clip space.
struct Placed {
    std::vector<VkAccelerationStructureInstanceKHR> solids, cutouts;
    struct Source { CutoutMaterial data; VkDeviceSize vertices; };
    std::vector<Source> materials; // One per cutout.
    bool empty() const { return solids.empty() && cutouts.empty(); }
    void clear() { solids.clear(); cutouts.clear(); materials.clear(); }
};
// The farthest cascade is drawn every other frame and sampled with its older
// matrix in between. Its last capture stays valid for exactly that long.
struct Kept {
    uint32_t layer{}, solids{}, cutouts{};
    uint64_t frame{};
    bool usable{}, incomplete{};
    std::vector<CapturedCutout> pending;
    Placed placed;
};
struct Strip {
    uint32_t layer, first, reserved;
};
constexpr VkDeviceSize cameraBytes=83*4*sizeof(float);

// Workers can record the receiver before another worker closes the caster pass.
struct Pass {
    VkCommandBuffer cb;
    uint64_t frame;
    uint32_t layer;
    uint32_t query = samples, expected{};
    bool drew{}, variable{};
};
struct Scene {
    VkDevice device{};
    VkPipelineStageFlags captureStages{}; // Every stage that can write caster vertices.
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    VkDeviceAddress address{};
    VkDeviceSize slotBytes{}, maxFeedbackBytes{}, filterOffset{}, filterCapacity{}, historyOffset{}, historyBytes{};
    Structure structures[topSlot+1]{};
    VkAccelerationStructureKHR tlas() const { return structures[topSlot].handle; }
    uint32_t capacity{}, used{}, draws{};
    Stream streams[geometryCount]{}; // solids first, then cutouts, each near to far
    ShadowMaterials tables[slots]{};
    ShadowMaterials& materials() { return tables[epochIndex]; }
    uint32_t epochIndex{}, finished{}, missing{}, unavailable{};
    uint32_t workers[shadowCascades]{}, previousWorkers[shadowCascades]{};
    bool ahead{}, cleared[shadowCascades]{};
    std::vector<CapturedCutout> pending[shadowCascades];
    std::vector<CutoutDraw> cutouts;
    std::vector<VkDescriptorBufferInfo> uniforms;
    std::vector<VkBufferCopy> copies;
    uint32_t incomplete{};
    VkDeviceSize materialOffset{}, instanceOffset{}, arenaOffset{}, arenaBytes{};
    VkDeviceSize culledOffset{}, solidBytes{}, cutoutBytes{};
    // The sun build uses these copies while set. Lamps shine in other directions.
    CulledStream plan[geometryCount]{};
    bool planned{}, culled{};
    uint32_t gridMaxVertex{};
    uint64_t lampFrame{};
    bool cachedCutouts{}; // The cutout binding reaches the mesh arena.
    Placed placed[shadowCascades];
    std::vector<CachedCutout> cachedTable;
    std::vector<VkAccelerationStructureInstanceKHR> instances;
    uint32_t placedCount{}, cachedDraws{}, topCount{};
    Kept kept;
    uint32_t history[shadowCascades]{}, reused{}; // One bit per frame: was this layer drawn?
    uint64_t meshFrame{}, reuses{};
    VkImage atlas{};
    uint64_t dropped{}, builds{}, overlaps{}, early{}, late{}, timeouts{};
    uint32_t skipped{}, unbound{}, excessDraws{};
    bool sealed{}, invalid{};
    std::vector<Pass> passes;
    VkQueryPool queries{};
    VkEvent sampleReady{};
    uint32_t issued{}, selected=samples, expected{};
    bool reportedOverflow{};
    VkCommandBuffer sunCommand{};
    bool sunDeferred{};
    VkImage sunDepth{};
    VkDescriptorBufferInfo sunCamera{};
    uint32_t tracedLayers{}, completeLayers{};
    uint64_t spotQueries{};
    VkDescriptorSetLayout meshSet{};
    VkPipelineLayout meshLayout{};
    VkPipeline meshPipeline{}, stripPipeline{};
    Strip strips[maxStrips]{};
    uint32_t stripCount{};
    bool meshUnavailable{};
    VkCommandBuffer meshCommand{};
    VkImageView meshDepth{};
    VkDescriptorBufferInfo meshCamera{};
    uint32_t meshStep{};
    uint64_t meshBuilds{};
};
Scene scene;
std::mutex mutex;
std::condition_variable castersClosed;
std::atomic<uint64_t> epoch{};

auto passFor(VkCommandBuffer cb) {
    return std::find_if(scene.passes.begin(),scene.passes.end(),[cb](const Pass& p){ return p.cb==cb; });
}
void release() {
    auto device=scene.device;
    destroyMeshes();
    destroyCulling();
    if(scene.stripPipeline)vkDestroyPipeline(device,scene.stripPipeline,nullptr);
    if(scene.meshPipeline)vkDestroyPipeline(device,scene.meshPipeline,nullptr);
    if(scene.meshLayout)vkDestroyPipelineLayout(device,scene.meshLayout,nullptr);
    if(scene.meshSet)vkDestroyDescriptorSetLayout(device,scene.meshSet,nullptr);
    if(scene.sampleReady)vkDestroyEvent(device,scene.sampleReady,nullptr);
    if(scene.queries)vkDestroyQueryPool(device,scene.queries,nullptr);
    for(const auto& s:scene.structures)
        if(s.handle)vkDestroyAccelerationStructureKHR(device,s.handle,nullptr);
    if(scene.buffer)vkDestroyBuffer(device,scene.buffer,nullptr);
    if(scene.memory)vkFreeMemory(device,scene.memory,nullptr);
    scene={};
}
void barrier(VkCommandBuffer cb,VkPipelineStageFlags src,VkPipelineStageFlags dst,
             VkAccessFlags writes,VkAccessFlags accesses) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask=writes;
    b.dstAccessMask=accesses;
    vkCmdPipelineBarrier(cb,src,dst,0,1,&b,0,nullptr,0,nullptr);
}
struct Build {
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildRangeInfoKHR range{};

    VkAccelerationStructureBuildGeometryInfoKHR describe(uint32_t slot,VkDeviceAddress address,uint32_t count,
                                                         uint32_t gridMaxVertex=0) {
        VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type=slot==topSlot?VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR:VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        // A few thousand overlapping meshes need a good top level, and one is cheap.
        info.flags=slot==topSlot?VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR
                                :VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        info.mode=VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount=1;
        info.pGeometries=&geometry;
        info.dstAccelerationStructure=scene.structures[slot].handle;
        info.scratchData.deviceAddress=scene.structures[slot].scratch;
        range.primitiveCount=count;
        if(slot==topSlot) {
            geometry.geometryType=VK_GEOMETRY_TYPE_INSTANCES_KHR;
            auto& instances=geometry.geometry.instances;
            instances={VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
            instances.data.deviceAddress=address;
        } else {
            geometry.geometryType=VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geometry.flags=slot<receiverSlot || slot==meshSlot?VK_GEOMETRY_OPAQUE_BIT_KHR:0;
            auto& data=geometry.geometry.triangles;
            data={VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
            data.vertexFormat=VK_FORMAT_R32G32B32_SFLOAT;
            if(slot==receiverSlot || slot==meshSlot) {
                data.indexType=VK_INDEX_TYPE_UINT32;
                data.indexData.deviceAddress=address;
                data.vertexData.deviceAddress=address+3*count*sizeof(uint32_t);
                data.vertexStride=gridStride;
                data.maxVertex=gridMaxVertex;
            } else {
                data.vertexStride=slot>=shadowCascades?2*stride:stride;
                data.vertexData.deviceAddress=address;
                data.maxVertex=3*count-1;
                data.indexType=VK_INDEX_TYPE_NONE_KHR;
            }
        }
        return info;
    }
};
VkDeviceSize alignUp(VkDeviceSize n,VkDeviceSize alignment) {
    return (n+alignment-1)&~(alignment-1);
}

bool allocate(const Device& d,const VkPhysicalDeviceMemoryProperties& memory,uint32_t capacity,
              const VkPhysicalDeviceLimits& limits,VkDeviceSize scratchAlignment,VkDeviceSize maxBytes,
              VkExtent2D extent,bool shared,VkDeviceSize cacheBytes) {
    scene.device=d.device;
    scene.captureStages=xfbStage|(d.geometry?geometryStage:0u);
    for(auto& table:scene.tables)table.textureLimit=d.cutouts;
    // Keep the near solids budget independent of the surface grid. The
    // outer foliage alone can exceed both inner cascades together. Overflow
    // drops different casters as worker ordering changes, even at rest.
    constexpr uint32_t desktop[]={9,24,36,15,4,10,22,0};
    // Dense settlements can exceed 1.3M and 2.3M solids in the outer projections.
    constexpr uint32_t large[]={10,24,40,9,5,11,21,0};
    // Leave room for a restarted terrain strip in each near layer as well
    // as the 78,814-triangle receiver grid at 752x470.
    constexpr uint32_t integrated[]={23,49,0,7,10,31,0,0};
    static_assert(std::size(desktop)==geometryCount && std::size(integrated)==geometryCount);
    const auto& weight=shared?integrated:capacity>5'000'000?large:desktop;
    const uint32_t unit=capacity/120/16*16;
    capacity=0;
    for(unsigned i=0;i<geometryCount;++i) {
        const uint32_t count=i>=shadowCascades && !d.cutouts?0:weight[i]*unit;
        scene.streams[i]={count,0,scene.slotBytes};
        if(i==receiverSlot)scene.slotBytes+=alignUp(Grid{count,gridVertexLimit(count)}.bytes(),256);
        else scene.slotBytes+=count*triangleBytes*(i>=shadowCascades?2:1);
        capacity+=count;
    }
    const auto alphaBytes=scene.slotBytes-scene.streams[shadowCascades].offset;
    if(alphaBytes>limits.maxStorageBufferRange || alphaBytes/(2*triangleBytes)>(blockCount<<blockShift))return false;
    // Each stream starts on a 256-byte boundary (16 triangles per unit).
    // Keep restart counters independent of the other in-flight slot.
    scene.slotBytes+=counterBytes;
    const uint32_t meshLimit=shared?scene.streams[receiverSlot].capacity:1'500'000u;
    scene.capacity=std::min({meshLimit,capacity,uint32_t(limits.maxStorageBufferRange/triangleBytes)});
    // Behind the streams, so that one binding addresses fresh, culled and cached cutouts.
    scene.culledOffset=alignUp(slots*scene.slotBytes,256);
    scene.solidBytes=scene.cutoutBytes=0;
    for(unsigned i=0;i<receiverSlot;++i) {
        scene.solidBytes+=scene.streams[i].capacity/4*triangleBytes;
        scene.cutoutBytes+=scene.streams[shadowCascades+i].capacity/4*2*triangleBytes;
    }
    scene.arenaOffset=alignUp(scene.culledOffset+scene.solidBytes+scene.cutoutBytes,256);
    scene.arenaBytes=cacheBytes;
    scene.cachedCutouts=scene.arenaOffset+cacheBytes-scene.streams[shadowCascades].offset<=limits.maxStorageBufferRange;
    scene.instanceOffset=scene.arenaOffset+cacheBytes;
    scene.materialOffset=alignUp(scene.instanceOffset+instanceBytes,256);
    VkDeviceSize end=alignUp(scene.materialOffset+tableBytes+maxInstances*sizeof(CachedCutout),256);
    MeshRegion region{{},0,scene.arenaOffset,cacheBytes,end,cacheBytes/8,end+cacheBytes/8,cacheBytes/8,scratchAlignment};
    end=alignUp(region.scratch+region.scratchBytes,256);
    VkDeviceSize offsets[topSlot+1]{}, sizes[topSlot+1]{}, scratchBytes=0;
    for(uint32_t i=0;i<=topSlot;++i) {
        const auto count=i==topSlot?firstCached+maxInstances:i==meshSlot?scene.capacity:scene.streams[i].capacity;
        if(!count)continue;
        Build build;
        const auto info=build.describe(i,0,count,gridVertexLimit(count));
        VkAccelerationStructureBuildSizesInfoKHR req{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vkGetAccelerationStructureBuildSizesKHR(d.device,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&info,&count,&req);
        // The standalone mesh replaces the sun scene, never coexists with it.
        // Give it a distinct address within the same BLAS arena.
        offsets[i]=i==meshSlot?offsets[0]+256:end;
        sizes[i]=req.accelerationStructureSize;
        end=std::max(end,alignUp(offsets[i]+sizes[i],256));
        // Only the batched sun BLAS builds run concurrently.
        const auto scratch=i<meshSlot?alignUp(scratchBytes,scratchAlignment):0;
        scene.structures[i].scratch=scratch;
        scratchBytes=std::max(scratchBytes,scratch+req.buildScratchSize);
    }
    scene.filterOffset=alignUp(end,limits.minStorageBufferOffsetAlignment);
    const auto filter=std::min(filterBytes(extent.width,extent.height),filterBytes(referenceSize.width,referenceSize.height));
    const auto workspace=std::max(filter,scratchAlignment-1+scratchBytes);
    scene.filterCapacity=std::min<VkDeviceSize>(workspace,limits.maxStorageBufferRange);
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    // History persists across AS builds: one sample pair per pixel plus the camera.
    scene.historyOffset=alignUp(scene.filterOffset+workspace,limits.minStorageBufferOffsetAlignment);
    const auto pixels=std::min(VkDeviceSize(extent.width)*extent.height,VkDeviceSize(referenceSize.width)*referenceSize.height);
    scene.historyBytes=(pixels+10)*8;
    b.size=scene.historyOffset+scene.historyBytes;
    if(b.size>maxBytes)return false;
    b.usage=VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
    VkBuffer buffer;
    if(vkCreateBuffer(d.device,&b,nullptr,&buffer)!=VK_SUCCESS)return false;
    scene.buffer=buffer;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d.device,scene.buffer,&req);
    if(req.size>maxBytes)return false;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags=VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&flags};
    alloc.allocationSize=req.size;
    for(uint32_t i=0;i<memory.memoryTypeCount;i++) {
        const auto& type=memory.memoryTypes[i];
        if(!(req.memoryTypeBits&(1u<<i)) || !(type.propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
           req.size>sceneBudget(memory.memoryHeaps[type.heapIndex].size,shared)+2*cacheBytes)continue;
        alloc.memoryTypeIndex=i;
        if(vkAllocateMemory(d.device,&alloc,nullptr,&scene.memory)==VK_SUCCESS)break;
        scene.memory={};
    }
    if(!scene.memory || vkBindBufferMemory(d.device,scene.buffer,scene.memory,0)!=VK_SUCCESS)return false;
    VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    address.buffer=scene.buffer;
    scene.address=vkGetBufferDeviceAddress ? vkGetBufferDeviceAddress(d.device,&address)
                                          : vkGetBufferDeviceAddressKHR(d.device,&address);
    if(!scene.address || scene.address%16)return false;
    const auto scratchBase=alignUp(scene.address+scene.filterOffset,scratchAlignment);
    for(uint32_t i=0;i<=topSlot;++i) {
        if(!sizes[i])continue;
        auto& structure=scene.structures[i];
        structure.scratch+=scratchBase;
        VkAccelerationStructureCreateInfoKHR create{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        create.buffer=scene.buffer;
        create.type=i==topSlot?VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR:VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        create.offset=offsets[i];
        create.size=sizes[i];
        VkAccelerationStructureKHR handle;
        if(vkCreateAccelerationStructureKHR(d.device,&create,nullptr,&handle)!=VK_SUCCESS)return false;
        structure.handle=handle;
        if(i==topSlot)continue;
        VkAccelerationStructureDeviceAddressInfoKHR ref{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        ref.accelerationStructure=handle;
        auto& instance=structure.instance;
        instance.accelerationStructureReference=vkGetAccelerationStructureDeviceAddressKHR(d.device,&ref);
        if(!instance.accelerationStructureReference)return false;
        // One transform per instance instead of transforming every outer vertex.
        // The sun grid has its own mask so XFB spot queries never visit it.
        instance.instanceCustomIndex=i==meshSlot?0:i;
        instance.mask=i==meshSlot?0xff:1u<<i;
        if(i>=receiverSlot)instance.flags=VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        for(unsigned axis=0;axis<3;++axis)instance.transform.matrix[axis][axis]=1.f;
        if(i!=receiverSlot && i!=meshSlot)instance.transform.matrix[2][3]=8.f*(i%shadowCascades);
    }
    region.buffer=scene.buffer;
    region.address=scene.address;
    configureMeshes(d.device,d.physical,region);
    std::fprintf(stderr,"[SOTR] RT scene: %u triangle capacity, %.1f MiB incl. XFB, BLAS, TLAS, scratch and %.0f MiB mesh cache\n",
                 capacity,double(req.size)/(1024*1024),double(cacheBytes)/(1024*1024));
    return true;
}
bool initialize(const Device& d) {
    if((!vkGetBufferDeviceAddress && !vkGetBufferDeviceAddressKHR) || !vkCmdBeginTransformFeedbackEXT ||
       !vkCmdBuildAccelerationStructuresKHR || !vkGetPhysicalDeviceProperties2)return false;
    VkPhysicalDeviceMaintenance4Properties buffers{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
    VkPhysicalDeviceMaintenance3Properties alloc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES,&buffers};
    VkPhysicalDeviceTransformFeedbackPropertiesEXT xfb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT,&alloc};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR as{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR,&xfb};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&as};
    vkGetPhysicalDeviceProperties2(d.physical,&props);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(d.physical,&memory);
    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(d.physical,VK_FORMAT_R32G32B32_SFLOAT,&format);
    if(!(format.bufferFeatures&VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR) ||
       as.maxInstanceCount<firstCached+maxInstances || !as.minAccelerationStructureScratchOffsetAlignment ||
       xfb.maxTransformFeedbackBufferDataStride<2*stride || xfb.maxTransformFeedbackBufferDataSize<2*stride ||
       xfb.maxTransformFeedbackStreamDataSize<2*stride)return false;
    VkDeviceSize localHeap=0;
    for(uint32_t i=0;i<memory.memoryHeapCount;++i)
        if(memory.memoryHeaps[i].flags&VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            localHeap=std::max(localHeap,memory.memoryHeaps[i].size);
    const bool shared=props.properties.deviceType==VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    const auto budget=sceneBudget(localHeap,shared);
    const auto cacheBytes=cacheMeshes?meshCacheBytes(localHeap,shared):0;
    auto maxBytes=std::min({budget,alloc.maxMemoryAllocationSize,
                            buffers.maxBufferSize?buffers.maxBufferSize:budget});
    const auto largest=std::min(alloc.maxMemoryAllocationSize,buffers.maxBufferSize?buffers.maxBufferSize:budget);
    // The swapchain bounds a changing internal render scale for this scene's lifetime.
    const auto extent=d.outputExtent.width && d.outputExtent.height?d.outputExtent:referenceSize;
    auto limit=std::min<uint64_t>(budget>(1856ull<<20)?maxTriangles:4'100'000,as.maxPrimitiveCount);
    if(shared) {
        // Output pixels bound the grid; the caster LOD is independent of
        // render scale. Reserve space for both near layers even at 720p.
        const auto pixels=uint64_t(extent.width)*extent.height;
        limit=std::min(limit,std::clamp<uint64_t>((pixels+1919)/1920*1920,1'440'000,1'500'000));
    }
    std::fprintf(stderr,"[SOTR] RT budget: %s, %ux%u, %s, %lu triangles, %.1f MiB allocation limit, %u B scratch alignment\n",
                 props.properties.deviceName,extent.width,extent.height,shared?"integrated":"desktop",
                 limit,double(maxBytes)/(1024*1024),as.minAccelerationStructureScratchOffsetAlignment);
    for(uint32_t cap=uint32_t(limit);cap>=65536;cap=cap*4/5) {
        // Give up the cache before any capture capacity.
        bool allocated=false;
        for(auto cache:{cacheBytes,VkDeviceSize(0)}) {
            allocated=allocate(d,memory,cap,props.properties.limits,as.minAccelerationStructureScratchOffsetAlignment,
                               std::min(largest,maxBytes+2*cache),extent,shared,cache);
            if(allocated || !cache)break;
            release();
        }
        if(allocated) {
            scene.epochIndex=casterFrame()%slots;
            scene.maxFeedbackBytes=xfb.maxTransformFeedbackBufferSize;
            if(xfb.transformFeedbackQueries) {
                VkQueryPoolCreateInfo q{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                q.queryType=VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT;
                q.queryCount=samples;
                VkEventCreateInfo event{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
                if(vkCreateQueryPool(d.device,&q,nullptr,&scene.queries)!=VK_SUCCESS)scene.queries={};
                else if(vkCreateEvent(d.device,&event,nullptr,&scene.sampleReady)!=VK_SUCCESS)scene.sampleReady={};
            }
            return true;
        }
        release();
    }
    return false;
}

bool ensureScene(const Device& d) {
    if(!scene.device && !initialize(d)) {
        release();
        scene.device=d.device;
        std::fprintf(stderr,"[SOTR] RT triangle scene unavailable\n");
    }
    return scene.buffer && scene.device==d.device;
}

VkResult createMeshPipeline() {
    const auto device=scene.device;
    VkDescriptorSetLayoutBinding bindings[std::size(meshBindings)]{};
    for(uint32_t i=0;i<std::size(bindings);++i)bindings[i]={i,meshBindings[i],1,VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags=VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set.bindingCount=std::size(bindings);
    set.pBindings=bindings;
    auto result=vkCreateDescriptorSetLayout(device,&set,nullptr,&scene.meshSet);
    if(result!=VK_SUCCESS)return result;
    const VkPushConstantRange step{VK_SHADER_STAGE_COMPUTE_BIT,0,3*sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount=1;
    layout.pSetLayouts=&scene.meshSet;
    layout.pushConstantRangeCount=1;
    layout.pPushConstantRanges=&step;
    result=vkCreatePipelineLayout(device,&layout,nullptr,&scene.meshLayout);
    if(result!=VK_SUCCESS)return result;
    auto compile=[device](const auto& code,VkPipeline& pipeline) {
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize=sizeof(code);
        module.pCode=code;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout=scene.meshLayout;
        ci.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.pName="main";
        auto status=vkCreateShaderModule(device,&module,nullptr,&ci.stage.module);
        if(status!=VK_SUCCESS)return status;
        status=vkCreateComputePipelines(device,VK_NULL_HANDLE,1,&ci,nullptr,&pipeline);
        vkDestroyShaderModule(device,ci.stage.module,nullptr);
        return status;
    };
    result=compile(receiver_mesh,scene.meshPipeline);
    if(result!=VK_SUCCESS)return result;
    result=compile(strip_tail,scene.stripPipeline);
    if(result!=VK_SUCCESS)std::fprintf(stderr,"[SOTR] strip cleanup pipeline failed (%d)\n",result);
    return VK_SUCCESS;
}

// Resolve shared descriptor and draw limits only after all workers close.
// A distant worker finishing first must not take a single slot from a nearer one.
void sealMaterials(uint32_t slot) {
    auto& m=scene.materials();
    scene.cutouts.clear();
    scene.uniforms.clear();
    scene.cachedTable.clear();
    const auto base=scene.streams[shadowCascades].offset;
    auto bindTexture=[&](const VkDescriptorImageInfo& image) {
        for(uint32_t i=0;i<m.textureCount;++i)
            if(m.textures[i].imageView==image.imageView && m.textures[i].sampler==image.sampler)return i;
        if(m.textureCount==m.textureLimit)return maxCutoutTextures;
        m.textures[m.textureCount]=image;
        return m.textureCount++;
    };
    auto bindMaterial=[&](const CutoutMaterial& data) {
        const auto before=m.textureCount;
        uint32_t texture=bindTexture(data.image);
        if(data.mask.imageView && texture!=maxCutoutTextures) {
            const auto mask=bindTexture(data.mask);
            if(mask==maxCutoutTextures) {
                m.textureCount=before;
                texture=maxCutoutTextures;
            } else texture|=mask<<16;
        }
        return texture;
    };
    for(uint32_t layer=0;layer<shadowCascades;++layer) {
        auto& stream=scene.streams[shadowCascades+layer];
        m.offsets[layer]=uint32_t((stream.offset-base)/(2*triangleBytes));
        const auto first=scene.cutouts.size();
        for(const auto& draw:scene.pending[layer]) {
            if(scene.cutouts.size()==maxDraws) {
                scene.incomplete|=1u<<layer;
                scene.excessDraws+=draw.draws;
                continue;
            }
            const auto texture=bindMaterial(draw.data);
            const auto end=m.offsets[layer]+draw.end;
            if(texture==maxCutoutTextures) {
                // Preserve the primitive indices of later draws that reuse a
                // bound texture. The shader rejects this sentinel before sampling.
                scene.incomplete|=1u<<layer;
                scene.unbound+=draw.draws;
                if(scene.cutouts.size()>first && scene.cutouts.back().texture==maxCutoutTextures) {
                    scene.cutouts.back().end=end;
                    continue;
                }
            }
            scene.cutouts.push_back({end,texture,draw.data.material,draw.data.cutoff});
            scene.uniforms.push_back(draw.data.constants);
        }
        // Drop an unavailable suffix altogether rather than tracing holes.
        if(scene.cutouts.size()>first && scene.cutouts.back().texture==maxCutoutTextures) {
            scene.cutouts.pop_back();
            scene.uniforms.pop_back();
        }
        const auto count=scene.cutouts.size()==first?0u:scene.cutouts.back().end-m.offsets[layer];
        scene.used-=stream.count-count;
        stream.count=count;
        // Cached cutouts share the material table through entries that own no
        // stream primitives, which the range search therefore steps over.
        auto& placed=scene.placed[layer];
        const auto end=scene.cutouts.empty()?0u:scene.cutouts.back().end;
        const auto base=(slot*scene.slotBytes+scene.streams[shadowCascades].offset);
        const CutoutMaterial* last{};
        size_t kept=0;
        for(size_t i=0;i<placed.cutouts.size();++i) {
            const auto& source=placed.materials[i];
            if(!last || !sameMaterial(*last,source.data)) {
                const auto before=m.textureCount;
                const auto texture=bindMaterial(source.data);
                if(texture==maxCutoutTextures || scene.cutouts.size()==maxDraws) {
                    m.textureCount=before;
                    scene.incomplete|=1u<<layer;
                    ++(texture==maxCutoutTextures?scene.unbound:scene.excessDraws);
                    continue;
                }
                scene.cutouts.push_back({end,texture,source.data.material,source.data.cutoff});
                scene.uniforms.push_back(source.data.constants);
                last=&source.data;
            }
            scene.cachedTable.push_back({uint32_t(scene.cutouts.size()-1),uint32_t((source.vertices-base)/stride)});
            placed.cutouts[kept++]=placed.cutouts[i];
        }
        placed.cutouts.resize(kept);
    }
    m.drawCount=uint32_t(scene.cutouts.size());
}

// A restart token consumes an index without emitting a triangle. Never let
// the BLAS see stale positions from the preceding use of this slot.
void finishStrips(VkCommandBuffer cb,VkDeviceSize offset) {
    barrier(cb,scene.captureStages,computeStage,
            xfbWrite|VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT|VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,scene.stripPipeline);
    const VkDescriptorBufferInfo counters{scene.buffer,offset+scene.slotBytes-counterBytes,counterBytes};
    for(uint32_t i=0;i<scene.stripCount;++i) {
        const auto& strip=scene.strips[i];
        const auto& stream=scene.streams[strip.layer];
        if(!stream.count)continue;
        const VkDescriptorBufferInfo vertices{scene.buffer,offset+stream.offset,stream.count*triangleBytes};
        const VkWriteDescriptorSet writes[]={
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,{},2,0,1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,nullptr,&vertices},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,{},3,0,1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,nullptr,&counters}};
        vkCmdPushDescriptorSetKHR(cb,VK_PIPELINE_BIND_POINT_COMPUTE,scene.meshLayout,0,std::size(writes),writes);
        const uint32_t params[]={i,strip.first,strip.reserved};
        vkCmdPushConstants(cb,scene.meshLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(params),params);
        vkCmdDispatch(cb,1,1,1);
    }
    if(profileLevel())profileEffect(cb,"companion: strip tails");
}

void recordBuilds(VkCommandBuffer cb,VkDeviceSize offset,uint32_t gridMaxVertex=0,uint32_t meshTriangles=0,
                  const ShadowFrame* culling=nullptr) {
    if(!meshTriangles && scene.stripCount)finishStrips(cb,offset);
    Build builds[meshSlot];
    VkAccelerationStructureBuildGeometryInfoKHR infos[meshSlot];
    const VkAccelerationStructureBuildRangeInfoKHR* ranges[meshSlot];
    uint32_t count=0;
    for(uint32_t i=meshTriangles?meshSlot:0;i<(meshTriangles?topSlot:meshSlot);++i) {
        const auto triangles=meshTriangles?meshTriangles:scene.streams[i].count;
        // The structures of a reused layer still hold its last capture.
        if(!triangles || (!meshTriangles && scene.reused>>(i%shadowCascades)&1 && i!=receiverSlot))continue;
        const auto& copy=scene.plan[i];
        const bool culled=culling && copy.reserved;
        const auto address=scene.address+(culled?scene.culledOffset+copy.target*stride
                                               :offset+(meshTriangles?0:scene.streams[i].offset));
        infos[count]=builds[count].describe(i,address,culled?copy.reserved:triangles,gridMaxVertex);
        ranges[count]=&builds[count].range;
        ++count;
    }
    const auto built=count;
    // Wait for vertex writes and previous queries before reusing AS storage and scratch.
    barrier(cb,scene.captureStages|VK_PIPELINE_STAGE_TRANSFER_BIT|buildStage|computeStage,
            buildStage|computeStage|VK_PIPELINE_STAGE_TRANSFER_BIT,
            xfbWrite|VK_ACCESS_TRANSFER_WRITE_BIT|asWrite|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_SHADER_READ_BIT,
            VK_ACCESS_SHADER_READ_BIT|asRead|asWrite|VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT);
    if(!meshTriangles)copyMeshes(cb,casterFrame());
    if(culling) {
        cullCasters(cb,casterFrame(),*culling,{scene.buffer,offset,scene.slotBytes,scene.culledOffset,
            scene.solidBytes+scene.cutoutBytes,scene.materialOffset,tableBytes},scene.plan,scene.materials().drawCount);
        barrier(cb,computeStage,buildStage|computeStage,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
    }
    if(count)vkCmdBuildAccelerationStructuresKHR(cb,count,infos,ranges);
    if(!meshTriangles) {
        buildMeshes(cb);
        count=scene.topCount;
    }
    if(profileLevel()) {
        profileEffect(cb,"companion: BLAS");
        profileCount(cb,Counter::BlasBuilds,built);
        profileCount(cb,Counter::TlasInstances,count);
        for(uint32_t i=0;i<built;++i)profileCount(cb,Counter::BlasTriangles,ranges[i]->primitiveCount);
    }
    barrier(cb,buildStage,buildStage,asWrite,asRead|asWrite);
    if(!meshTriangles)measureMeshes(cb);
    Build top;
    const auto info=top.describe(topSlot,scene.address+scene.instanceOffset,count);
    const auto* range=&top.range;
    vkCmdBuildAccelerationStructuresKHR(cb,1,&info,&range);
    if(profileLevel())profileEffect(cb,"companion: TLAS");
    barrier(cb,buildStage,computeStage,asRead|asWrite,asRead|VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
}

void waitForTransfers(VkCommandBuffer cb,bool materials) {
    // Protect shared TLAS input and material storage in either submission order.
    // Also wait for game uniform writes, but not the independent grid dispatch.
    if(materials)
        barrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT);
    else
        barrier(cb,buildStage|computeStage|VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
}

// Leave out what no visible surface can see towards the sun. A held cascade
// outlives this frame's surfaces, and a lamp needs casters from every side.
void planCasters(const Device& d,VkDeviceSize offset,uint64_t frame) {
    std::fill(std::begin(scene.plan),std::end(scene.plan),CulledStream{});
    scene.planned=scene.culled=false;
    if(!cullingAllowed() || scene.sunDeferred || !scene.materials().drawCount || (scene.lampFrame && scene.lampFrame+30>frame))return;
    const auto base=offset+scene.streams[shadowCascades].offset;
    for(uint32_t i=0;i<meshSlot;++i) {
        const auto layer=i%shadowCascades;
        if(layer==receiverSlot || scene.reused>>layer&1 || (scene.kept.usable && scene.kept.layer==layer))continue;
        scene.plan[i]={scene.streams[i].count,uint32_t(scene.streams[i].offset/stride),
                       i<shadowCascades?0:scene.materials().offsets[layer]};
    }
    // The receiver tiles cost the same for any scene. Small ones build faster than that.
    uint32_t triangles=0;
    for(const auto& stream:scene.plan)triangles+=stream.count;
    if(triangles<minCulled)return;
    // Whole cutout triangles from the capture's base to their copies.
    const auto cutouts=scene.culledOffset+scene.solidBytes;
    const auto phase=uint32_t((2*triangleBytes-(cutouts-base)%(2*triangleBytes))%(2*triangleBytes)/stride);
    scene.planned=planCulling(d,frame,scene.plan,uint32_t(scene.solidBytes/stride),uint32_t(scene.cutoutBytes/stride),phase);
    if(!scene.planned)return;
    for(const auto& copy:scene.plan)scene.culled|=copy.reserved!=0;
}
// Tell the ray shader which cutout streams are copies, and where they start.
void placeCopies(VkCommandBuffer cb,VkDeviceSize offset,bool culled) {
    uint32_t mask=0;
    auto& m=scene.materials();
    const auto base=offset+scene.streams[shadowCascades].offset;
    for(uint32_t layer=0;layer<receiverSlot;++layer) {
        const auto& stream=scene.streams[shadowCascades+layer];
        const auto& copy=scene.plan[shadowCascades+layer];
        const bool use=culled && copy.reserved;
        const auto at=use?scene.culledOffset+copy.target*stride:offset+stream.offset;
        m.offsets[layer]=uint32_t((at-base)/(2*triangleBytes));
        mask|=uint32_t(use)<<layer;
    }
    vkCmdUpdateBuffer(cb,scene.buffer,scene.materialOffset+(blockCount+receiverSlot)*sizeof(mask),sizeof(mask),&mask);
}

void buildGeometry(VkCommandBuffer cb,VkDeviceSize offset,ShadowFrame& target,uint32_t gridMaxVertex,
                   uint32_t meshTriangles=0) {
    const auto instanceOffset=scene.instanceOffset;
    if(meshTriangles) {
        scene.meshFrame=casterFrame();
        const auto& instance=scene.structures[meshSlot].instance;
        vkCmdUpdateBuffer(cb,scene.buffer,instanceOffset,sizeof(instance),&instance);
    } else {
        // Empty slots keep a null reference, which makes them inactive.
        auto& instances=scene.instances;
        instances.assign(firstCached,{});
        for(uint32_t i=0;i<meshSlot;++i)
            if(scene.streams[i].count)instances[i]=scene.structures[i].instance;
        for(const auto& placed:scene.placed)instances.insert(instances.end(),placed.cutouts.begin(),placed.cutouts.end());
        for(const auto& placed:scene.placed)instances.insert(instances.end(),placed.solids.begin(),placed.solids.end());
        scene.topCount=uint32_t(instances.size());
        constexpr size_t chunk=65536/sizeof(instances[0]);
        for(size_t i=0;i<instances.size();i+=chunk)
            vkCmdUpdateBuffer(cb,scene.buffer,instanceOffset+i*sizeof(instances[0]),
                              std::min(chunk,instances.size()-i)*sizeof(instances[0]),&instances[i]);
        if(!scene.cachedTable.empty())
            vkCmdUpdateBuffer(cb,scene.buffer,scene.materialOffset+tableBytes,
                              scene.cachedTable.size()*sizeof(CachedCutout),scene.cachedTable.data());
        auto& materials=scene.materials();
        if(materials.drawCount) {
            uint32_t ranges[blockCount];
            const auto last=scene.cutouts.back().end;
            const uint32_t blocks=last?1+((last-1)>>blockShift):0;
            for(uint32_t block=0,lo=0,hi=0;block<blocks;++block) {
                while(scene.cutouts[lo].end<=(block<<blockShift))++lo;
                while(hi+1<materials.drawCount && scene.cutouts[hi].end<((block+1)<<blockShift))++hi;
                ranges[block]=lo|(hi<<16);
            }
            if(blocks)vkCmdUpdateBuffer(cb,scene.buffer,scene.materialOffset,blocks*sizeof(uint32_t),ranges);
            const auto draws=scene.materialOffset+indexBytes;
            vkCmdUpdateBuffer(cb,scene.buffer,draws,materials.drawCount*sizeof(CutoutDraw),scene.cutouts.data());
            // Scatter the game's device-local rows behind the sorted draw index.
            auto pos=draws+maxDraws*sizeof(CutoutDraw);
            VkBuffer source{};
            auto flush=[&]{
                if(scene.copies.empty())return;
                vkCmdCopyBuffer(cb,source,scene.buffer,scene.copies.size(),scene.copies.data());
                scene.copies.clear();
            };
            for(size_t i=0;i<scene.uniforms.size();++i) {
                const auto& u=scene.uniforms[i];
                if(source!=u.buffer)flush();
                source=u.buffer;
                // Keep the same four-row stride even for sparse uniforms.
                // Pack the two adjacent scale rows and the alpha UV selector.
                const auto kind=scene.cutouts[i].material;
                if(kind==CasterMaterial::LayeredDetail || kind==CasterMaterial::LayeredTerrain) {
                    const bool detail=kind==CasterMaterial::LayeredDetail;
                    scene.copies.push_back({u.offset+16*(detail?5u:8u),pos,32});
                    scene.copies.push_back({u.offset+16*(detail?12u:20u),pos+32,16});
                } else scene.copies.push_back({u.offset,pos,std::min(u.range,materialBytes)});
                pos+=materialBytes;
            }
            flush();
            materials.draws={scene.buffer,scene.materialOffset,tableBytes+maxInstances*sizeof(CachedCutout)};
            const auto base=scene.streams[shadowCascades].offset;
            materials.vertices={scene.buffer,offset+base,scene.cachedCutouts
                ?scene.arenaOffset+scene.arenaBytes-offset-base:scene.slotBytes-counterBytes-base};
            std::fill(materials.textures+materials.textureCount,materials.textures+materials.textureLimit,materials.textures[0]);
            target.materials=&materials;
            placeCopies(cb,offset,scene.culled);
        }
        // Preserve the material snapshot, but Medium has no sun ray dispatch.
        // Only a matching local light later in this CB will need the AS.
        if(scene.sunDeferred)return;
    }
    recordBuilds(cb,offset,gridMaxVertex,meshTriangles,!meshTriangles && scene.planned?&target:nullptr);
    target.scene=scene.tlas();
}

// A recorded query may not even have been submitted yet. The event proves its
// reset and end executed before the host polls, without waiting for the GPU.
void reportSample() {
    if(!scene.expected || vkGetEventStatus(scene.device,scene.sampleReady)!=VK_EVENT_SET)return;
    uint64_t result[2];
    if(vkGetQueryPoolResults(scene.device,scene.queries,scene.selected,1,sizeof(result),result,
                             sizeof(result),VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS)return;
    std::fprintf(stderr,"[SOTR] GPU XFB sample: %lu triangles written, %lu needed, %u reserved\n",
                 result[0],result[1],scene.expected);
    scene.expected=0;
}
} // namespace

uint64_t casterFrame() {
    return epoch.load(std::memory_order_relaxed);
}
static void nextCapture() {
    scene.epochIndex=++epoch%slots;
    if(!scene.sealed || scene.invalid)scene.missing=scene.unavailable=0;
    scene.finished=0;
    scene.stripCount=0;
    std::fill_n(scene.workers,shadowCascades,0u);
    std::fill_n(scene.cleared,shadowCascades,false);
    // A missing sun draw or a disabled effect must not carry geometry forward.
    scene.used=scene.draws=scene.skipped=scene.unbound=scene.excessDraws=0;
    scene.incomplete=0;
    for(auto& stream:scene.streams)stream.count=0;
    for(auto& pending:scene.pending)pending.clear();
    for(auto& placed:scene.placed)placed.clear();
    scene.placedCount=scene.cachedDraws=scene.reused=0;
    dropOffers();
    scene.materials().drawCount=scene.materials().textureCount=0;
    scene.dropped=0;
    scene.atlas={};
    scene.sunCommand={};
    scene.meshCommand={};
    scene.sealed=false;
    scene.invalid=!scene.passes.empty();
}
void advanceCasterFrame() {
    std::lock_guard lock(mutex);
    if(scene.ahead)scene.ahead=false;
    else nextCapture();
}
// Atlas loads execute after their clear and before the receiver even when
// the CPU records them last. Revoke only that layer's permission to relight.
static void markLayer(VkCommandBuffer cb,uint32_t layer,bool captured) {
    if(!scene.materials().textureLimit)return;
    constexpr auto transfer=VK_PIPELINE_STAGE_TRANSFER_BIT;
    barrier(cb,computeStage|transfer,transfer,VK_ACCESS_TRANSFER_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
    const uint32_t bit=captured?1u<<layer:0;
    vkCmdUpdateBuffer(cb,scene.buffer,scene.materialOffset+(blockCount+layer)*sizeof(bit),sizeof(bit),&bit);
}
bool beginCasters(const Device& d,VkCommandBuffer cb,VkImage atlas,uint32_t layer,bool clear,VkSubpassContents contents) {
    if(layer>=cascadeCount(shadowQuality()))return false;
    std::lock_guard lock(mutex);
    if(scene.invalid || !ensureScene(d) || !scene.streams[layer].capacity)return false;
    if(scene.sealed) {
        // Split workers can still load the sealed layer after the receiver.
        if(!clear) {
            if(atlas==scene.atlas && scene.cleared[layer])markLayer(cb,layer,false);
            scene.missing&=~(1u<<layer);
            scene.unavailable&=~(1u<<layer);
            ++scene.previousWorkers[layer];
            ++scene.late;
            return false;
        }
        // The receiver can time out before even the first clear. Only a
        // second clear of the same layer proves N+1 started before Present.
        if(!scene.cleared[layer]) {
            scene.cleared[layer]=true;
            return false;
        }
        if(scene.ahead || !scene.passes.empty())return false;
        nextCapture();
        scene.ahead=true;
    }
    const auto frame=casterFrame();
    // A repeated clear without a seal would merge two frames into one slot.
    if((clear && scene.cleared[layer]) || contents!=VK_SUBPASS_CONTENTS_INLINE ||
       (scene.atlas && scene.atlas!=atlas)) {
        scene.invalid=true;
        castersClosed.notify_one();
        return false;
    }
    if(clear) {
        scene.cleared[layer]=true;
        markLayer(cb,layer,true);
    }
    scene.atlas=atlas;
    auto& pass=scene.passes.emplace_back(Pass{cb,frame,layer});
    // Even a discarded frame can have issued feedback writes into this slot.
    constexpr auto writes=xfbWrite|VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT;
    barrier(cb,buildStage|scene.captureStages|computeStage,scene.captureStages,writes|VK_ACCESS_SHADER_WRITE_BIT,
            writes|(scene.captureStages&geometryStage?VkAccessFlags(VK_ACCESS_SHADER_WRITE_BIT):0u));
    if(scene.sampleReady && scene.selected==samples && scene.issued<samples) {
        pass.query=scene.issued++;
        vkCmdResetQueryPool(cb,scene.queries,pass.query,1);
        vkCmdBeginQueryIndexedEXT(cb,scene.queries,pass.query,0,0);
    }
    return true;
}
void skipCaster(VkCommandBuffer cb) {
    std::lock_guard lock(mutex);
    auto pass=passFor(cb);
    if(pass!=scene.passes.end() && pass->frame==casterFrame()) {
        pass->drew=true;
        ++scene.skipped;
        if(profileLevel())profileCount(cb,Counter::SkippedDraws);
        scene.incomplete|=1u<<pass->layer;
    }
}
// Below this a mesh costs the rays more as an instance than it saves in the build.
constexpr uint64_t minCached=8;
bool drawCached(VkCommandBuffer cb,const RigidDraw& draw,const Cutout* cutout) {
    if(!cacheMeshes || abOff())return false;
    std::lock_guard lock(mutex);
    if(cutout && !scene.cachedCutouts)return false;
    auto pass=passFor(cb);
    if(pass==scene.passes.end() || pass->frame!=casterFrame() || scene.sealed || scene.invalid)return false;
    const auto* mesh=findMesh(draw,pass->frame);
    if(!mesh || wantsCheck(*mesh,pass->frame) || draw.toClip.size()>maxInstances-scene.placedCount)return false;
    const auto layer=pass->layer;
    auto& placed=scene.placed[layer];
    for(size_t i=0;i<draw.toClip.size();++i) {
        const float cutoff=!cutout?0:cutout->instanceCount?cutout->cutoffs[i]:cutout->cutoff;
        if(cutoff<0)continue; // Hidden half of a fading pair.
        const auto t=compose(draw.toClip[i],mesh->fromClip);
        VkAccelerationStructureInstanceKHR instance{};
        for(int r=0;r<3;++r)
            for(int c=0;c<4;++c)instance.transform.matrix[r][c]=float(t.m[r][c]);
        instance.transform.matrix[2][3]=float(t.m[2][3]+8.0*layer);
        instance.accelerationStructureReference=mesh->reference;
        instance.instanceCustomIndex=cutout?shadowCascades+layer:layer;
        instance.mask=1u<<instance.instanceCustomIndex;
        const auto& m=t.m;
        const bool mirrored=m[0][0]*(m[1][1]*m[2][2]-m[1][2]*m[2][1])-m[0][1]*(m[1][0]*m[2][2]-m[1][2]*m[2][0])+
                            m[0][2]*(m[1][0]*m[2][1]-m[1][1]*m[2][0])<0;
        // Facing is decided in the mesh's own space.
        instance.flags=cutout?VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR
                             :mirrored?VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR:0;
        if(cutout) {
            CutoutMaterial material=*cutout;
            material.cutoff=cutoff;
            placed.materials.push_back({material,mesh->vertices});
            placed.cutouts.push_back(instance);
        } else placed.solids.push_back(instance);
        ++scene.placedCount;
    }
    pass->drew=true;
    ++scene.cachedDraws;
    return true;
}
bool beginStream(VkCommandBuffer cb,FeedbackStream& feedback,const CasterPipeline& caster,uint64_t triangles,
                 uint32_t instances,uint32_t firstInstance,const Cutout* cutout,bool restart,const RigidDraw* source) {
    const auto perInstance=triangles;
    // Without an instance index every instance draws the same triangles.
    // Let them all store one copy, unless each needs its own alpha cutoff.
    if(!caster.direct || caster.instanced || (cutout && cutout->instanceCount))triangles*=instances;
    if(!triangles)return false;
    std::lock_guard lock(mutex);
    auto pass=passFor(cb);
    if(pass==scene.passes.end() || pass->frame!=casterFrame() || scene.sealed || scene.invalid)return false;
    pass->drew=true;
    auto& stream=scene.streams[pass->layer+(cutout?shadowCascades:0)];
    const auto size=triangleBytes*(cutout?2:1);
    const uint32_t bit=1u<<pass->layer;
    if(triangles>stream.capacity-stream.count || (!caster.direct && triangles*size>scene.maxFeedbackBytes)) {
        scene.dropped+=triangles;
        scene.incomplete|=bit;
        return false;
    }
    if(cutout) {
        auto& pending=scene.pending[pass->layer];
        // Consecutive batches with identical shader inputs need only one
        // primitive endpoint and one copy of the material constants.
        const auto end=stream.count+uint32_t(triangles);
        if(cutout->instanceCount) {
            // XFB packs instances in draw order, including hidden LODs.
            if(pending.size()+cutout->instanceCount>maxDraws) {
                scene.incomplete|=bit;
                ++scene.excessDraws;
                return false;
            }
            const uint32_t perInstance=uint32_t(triangles/cutout->instanceCount);
            for(uint32_t i=0;i<cutout->instanceCount;++i) {
                CutoutMaterial part=*cutout;
                part.cutoff=cutout->cutoffs[i];
                const auto next=stream.count+(i+1)*perInstance;
                if(!pending.empty() && sameMaterial(pending.back().data,part))pending.back().end=next;
                else pending.push_back({next,part});
            }
        } else if(!pending.empty() && sameMaterial(pending.back().data,*cutout)) {
            pending.back().end=end;
            ++pending.back().draws;
        } else if(pending.size()<maxDraws) {
            pending.push_back({end,*cutout});
        } else {
            scene.incomplete|=bit;
            ++scene.excessDraws;
            return false;
        }
    }
    if(restart) {
        if(!scene.meshPipeline && !scene.meshUnavailable)scene.meshUnavailable=createMeshPipeline()!=VK_SUCCESS;
        if(!scene.stripPipeline || scene.stripCount==maxStrips) {
            scene.incomplete|=bit;
            ++scene.skipped;
            return false;
        }
        feedback.end(cb);
        pass->variable=true;
        feedback.counter=scene.buffer;
        feedback.counterOffset=(pass->frame%slots+1)*scene.slotBytes-counterBytes+scene.stripCount*sizeof(uint32_t);
        scene.strips[scene.stripCount++]={pass->layer,stream.count,uint32_t(triangles)};
    }
    const VkDeviceSize offset=pass->frame%slots*scene.slotBytes+stream.offset+stream.count*size;
    if(source && cacheMeshes) {
        if(const auto* mesh=findMesh(*source,pass->frame)) {
            if(mesh->triangles==perInstance && wantsCheck(*mesh,pass->frame))
                checkMesh(source->key,*mesh,compose(source->toClip.front(),mesh->fromClip),offset,pass->frame);
        } else if(perInstance>=minCached)offerMesh(*source,pass->frame,offset,uint32_t(perInstance));
    }
    if(caster.direct)caster.push(cb,{scene.address+offset,uint32_t(perInstance),firstInstance});
    else {
        // Restart-free lists and strips have an exact post-assembly length. Keep
        // capturing consecutive draws until another worker reserves a gap, the
        // binding runs out, or the caller changes graphics pipeline.
        pass->expected+=uint32_t(triangles);
        const VkDeviceSize end=offset+triangles*size;
        if(feedback.next!=offset || end>feedback.limit) {
            if(!restart)feedback.end(cb);
            const auto bytes=restart?triangles*size:std::min(scene.maxFeedbackBytes,(stream.capacity-stream.count)*size);
            vkCmdBindTransformFeedbackBuffersEXT(cb,0,1,&scene.buffer,&offset,&bytes);
            vkCmdBeginTransformFeedbackEXT(cb,0,0,nullptr,nullptr);
            feedback.limit=offset+bytes;
        }
        feedback.next=end;
    }
    stream.count+=uint32_t(triangles);
    scene.used+=uint32_t(triangles);
    ++scene.draws;
    if(profileLevel())profileCount(cb,Counter::CapturedDraws);
    return true;
}
void endCasters(VkCommandBuffer cb) {
    std::lock_guard lock(mutex);
    auto pass=passFor(cb);
    if(pass==scene.passes.end())return;
    if(pass->query<samples)vkCmdEndQueryIndexedEXT(cb,scene.queries,pass->query,0);
    if(pass->query<samples && pass->expected && !pass->variable && scene.selected==samples) {
        scene.selected=pass->query;
        scene.expected=pass->expected;
        vkCmdSetEvent(cb,scene.sampleReady,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
    // An atlas clear alone must not wake the receiver ahead of the real pass.
    if(pass->drew && pass->frame==casterFrame()) {
        scene.finished|=1u<<pass->layer;
        ++scene.workers[pass->layer];
    }
    scene.passes.erase(pass);
    if(scene.passes.empty())castersClosed.notify_one();
}
// The raster caster pass can omit visible relief. Add those surfaces to the
// same BLAS, without replacing off-screen, animated or alpha-tested casters.
static Grid writeGrid(VkCommandBuffer cb,const ShadowFrame& light,VkDeviceSize offset,
                      uint32_t capacity,uint32_t cascades,uint32_t& step) {
    if(scene.meshUnavailable || !vkCmdPushDescriptorSetKHR || capacity<2)return {};
    const auto& depth=light.depth;
    const auto& camera=light.constants[0];
    if(depth.size.width<2 || depth.size.height<2)return {};
    uint32_t columns,rows;
    uint64_t triangles;
    for(;;++step) {
        columns=1+(depth.size.width-2)/step;
        rows=1+(depth.size.height-2)/step;
        triangles=2ull*columns*rows;
        if(triangles<=capacity)break;
    }
    if(!scene.meshPipeline) {
        auto result=createMeshPipeline();
        if(result!=VK_SUCCESS) {
            scene.meshUnavailable=true;
            std::fprintf(stderr,"[SOTR] receiver mesh pipeline failed (%d)\n",result);
            return {};
        }
    }
    const Grid mesh{uint32_t(triangles),(columns+1)*(rows+1)};
    const VkDescriptorBufferInfo vertices{scene.buffer,offset,mesh.bytes()};
    const VkDescriptorImageInfo source{VK_NULL_HANDLE,depth.view,
        cascades?VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:depth.layout};
    const VkDescriptorBufferInfo projection{camera.buffer,camera.offset,cameraBytes};
    VkWriteDescriptorSet writes[3]{};
    for(uint32_t i=0;i<std::size(writes);++i) {
        writes[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding=i;
        writes[i].descriptorCount=1;
        writes[i].descriptorType=meshBindings[i];
    }
    writes[0].pBufferInfo=&projection;
    writes[1].pImageInfo=&source;
    writes[2].pBufferInfo=&vertices;
    barrier(cb,buildStage|xfbStage|computeStage,computeStage,xfbWrite|VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,scene.meshPipeline);
    vkCmdPushDescriptorSetKHR(cb,VK_PIPELINE_BIND_POINT_COMPUTE,scene.meshLayout,0,std::size(writes),writes);
    const uint32_t grid[]={step,cascades};
    vkCmdPushConstants(cb,scene.meshLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(grid),grid);
    vkCmdDispatch(cb,(columns+7)/8,(rows+7)/8,1);
    if(profileLevel())profileEffect(cb,"companion: receiver grid");
    return mesh;
}
bool buildScene(const Device& d,VkCommandBuffer cb,uint64_t frame,uint32_t cascades,ShadowFrame& sun) {
    std::unique_lock lock(mutex);
    if(frame!=casterFrame() || scene.sealed)return false;
    // The receiver thread clears the atlas in an empty pass. A different
    // worker records the geometry, sometimes only after that clear closes.
    const bool early=scene.passes.empty() && !scene.used;
    const auto quality=shadowQuality();
    const auto available=scene.device && !scene.streams[2].capacity?2u:receiverSlot;
    const auto requested=(1u<<std::min(cascadeCount(quality),available))-1;
    const auto active=requested&((1u<<cascades)-1);
    // An off frame of the alternating cascade, once four frames have shown the pattern.
    const auto last=uint32_t(std::bit_width(active))-1;
    const bool resting=active && (scene.history[last]&15)==5 && !scene.cleared[last];
    const auto expected=active&~scene.unavailable&~(resting?1u<<last:0u);
    const auto closed=[expected]{
        return scene.invalid || (scene.passes.empty() && !(expected&~scene.finished));
    };
    std::optional<StallTimer> stall;
    if(!closed()) {
        stall.emplace(Stall::Casters);
        constexpr auto budget=std::chrono::milliseconds(6);
        // A worker starting just before the deadline still needs time to close.
        if(!castersClosed.wait_for(lock,budget,closed) && !scene.passes.empty())
            castersClosed.wait_for(lock,budget,closed);
        if(!closed())++scene.timeouts;
        else if(early && scene.used && !scene.invalid)++scene.early;
    }
    // An empty worker list can be a gap between batches of the same layer.
    // Use the previous split only as a bounded scheduling hint: LOD changes
    // can legitimately remove batches. Never reuse their actual geometry.
    const auto allBatches=[expected]{
        if(scene.invalid)return true;
        if(!scene.passes.empty())return false;
        for(unsigned i=0;i<receiverSlot;++i)
            if((expected&(1u<<i)) && scene.workers[i]<scene.previousWorkers[i])return false;
        return true;
    };
    if(closed() && !allBatches()) {
        if(!stall)stall.emplace(Stall::Casters);
        if(!castersClosed.wait_for(lock,std::chrono::microseconds(350),allBatches) && !scene.passes.empty())
            castersClosed.wait_for(lock,std::chrono::milliseconds(6),closed);
    }
    stall.reset();
    uint32_t shorter=0;
    for(unsigned i=0;i<shadowCascades;++i) {
        if(scene.workers[i]<scene.previousWorkers[i])shorter|=1u<<i;
        scene.previousWorkers[i]=scene.workers[i];
    }
    for(unsigned i=0;i<shadowCascades;++i)
        if(i<cascades)scene.history[i]=scene.history[i]<<1|(scene.finished>>i&1);
    scene.sealed=true;
    // Never trace an open stream or carry its partial mask into the next frame.
    if(!scene.passes.empty() || scene.invalid) {
        scene.invalid=true;
        if(++scene.overlaps==1 || scene.overlaps%600==0)
            std::fprintf(stderr,"[SOTR] sun RT: skipped %lu overlapping caster frames\n",scene.overlaps);
        return false;
    }
    // Some views don't redraw every cascade. Only stop waiting after two
    // consecutive absences; a single timeout must not train the next receiver.
    const auto missing=active&~scene.finished;
    scene.unavailable=scene.missing&missing;
    scene.missing=missing;
    auto& kept=scene.kept;
    if(holdFarCascade && !abOff() && resting && kept.usable && kept.layer==last && kept.frame+1==frame && scene.meshFrame+1<frame &&
       !(scene.finished>>last&1)) {
        scene.reused=1u<<last;
        ++scene.reuses;
        shorter&=~scene.reused;
        scene.streams[last].count=kept.solids;
        scene.streams[shadowCascades+last].count=kept.cutouts;
        scene.used+=kept.solids+kept.cutouts;
        scene.pending[last].swap(kept.pending);
        std::swap(scene.placed[last],kept.placed);
        if(kept.incomplete)scene.incomplete|=scene.reused;
    }
    kept.usable=false;
    if((!scene.used && !scene.placedCount && !scene.reused) || d.device!=scene.device || scene.atlas!=sun.atlas)return false;
    reportSample();
    // Both sun and local shaders stop at the camera's last active cascade.
    // Don't spend BLAS space or descriptor slots on other recorded layers.
    for(unsigned layer=0;layer<receiverSlot;++layer) {
        if(active&(1u<<layer))continue;
        auto& solid=scene.streams[layer];
        auto& cutout=scene.streams[shadowCascades+layer];
        scene.used-=solid.count+cutout.count;
        solid.count=cutout.count=0;
        scene.pending[layer].clear();
        scene.placed[layer].clear();
    }
    // The material pass below may drop or merge draws. Keep what was captured.
    if(active && !scene.reused) {
        kept.layer=last;
        kept.frame=frame;
        kept.solids=scene.streams[last].count;
        kept.cutouts=scene.streams[shadowCascades+last].count;
        if((scene.history[last]&7)==5) {
            kept.pending=scene.pending[last];
            kept.placed=scene.placed[last];
            kept.usable=true;
        }
    }
    sealMaterials(uint32_t(frame%slots));
    bool any=scene.used;
    for(const auto& placed:scene.placed)any|=!placed.empty();
    if(!any)return false;
    kept.incomplete=active && scene.incomplete>>last&1;
    if(scene.meshCommand==cb)scene.meshCommand={};
    sun.tracedLayers=0;
    for(unsigned layer=0;layer<shadowCascades;++layer) {
        if(scene.streams[layer].count || scene.streams[shadowCascades+layer].count || !scene.placed[layer].empty())
            sun.tracedLayers|=1u<<layer;
    }
    // Only textured passes bind the GPU completion flags. A load without
    // a matching clear cannot prove that the entire atlas was captured.
    if(scene.materials().drawCount) {
        for(unsigned i=0;i<receiverSlot;++i)
            if(!scene.cleared[i] && !(scene.reused>>i&1))scene.incomplete|=1u<<i;
    } else scene.incomplete|=shorter;
    sun.completeLayers=sun.tracedLayers&~scene.incomplete;
    const auto offset=frame%slots*scene.slotBytes;
    const auto bytes=filterBytes(sun.mask.size.width,sun.mask.size.height);
    scene.sunDeferred=quality<2 || bytes>scene.filterCapacity;
    waitForTransfers(cb,scene.materials().drawCount!=0 || scene.reused);
    if(scene.reused && scene.streams[shadowCascades+last].count) {
        // The texture coordinates of the reused layer are in the other slot.
        const auto& stream=scene.streams[shadowCascades+last];
        const VkBufferCopy copy{(frame+1)%slots*scene.slotBytes+stream.offset,offset+stream.offset,
                                stream.count*2*triangleBytes};
        vkCmdCopyBuffer(cb,scene.buffer,scene.buffer,1,&copy);
    }
    Grid grid;
    if(!scene.sunDeferred && (sun.tracedLayers&1u)) {
        auto& stream=scene.streams[receiverSlot];
        uint32_t step=5-quality;
        grid=writeGrid(cb,sun,offset+stream.offset,stream.capacity,cascades,step);
        stream.count=grid.triangles;
        scene.used+=grid.triangles;
    }
    const bool overflow=scene.dropped || scene.unbound || scene.excessDraws;
    if(++scene.builds==1 || scene.builds%600==0 || (overflow && !scene.reportedOverflow)) {
        std::fprintf(stderr,"[SOTR] sun RT frame %lu: %u XFB draws, %u BLAS triangles, %u skipped draws, %u unbound cutouts, %u draw table overflow, %lu triangles over capacity, %lu overlaps, %lu early receivers recovered, %lu late passes, %lu caster timeouts\n",
                     frame,scene.draws,scene.used,scene.skipped,scene.unbound,scene.excessDraws,scene.dropped,scene.overlaps,scene.early,scene.late,scene.timeouts);
        const auto& s=scene.streams;
        std::fprintf(stderr,"[SOTR] sun geometry solid+cutout: L0 %u+%u L1 %u+%u L2 %u+%u, %u surface triangles, %u textures, %u records, requested/traced/complete masks %x/%x/%x\n",
                     s[0].count,s[4].count,s[1].count,s[5].count,s[2].count,s[6].count,s[receiverSlot].count,
                     scene.materials().textureCount,scene.materials().drawCount,requested,sun.tracedLayers,sun.completeLayers);
        if(scene.stripCount)std::fprintf(stderr,"[SOTR] bounded restart strips: %u\n",scene.stripCount);
        std::fprintf(stderr,"[SOTR] cached: %u draws as %u instances, far cascade held in %lu frames\n",scene.cachedDraws,scene.placedCount,scene.reuses);
        reportMeshes(frame);
        scene.reportedOverflow|=overflow;
    }
    scene.gridMaxVertex=grid.maxVertex;
    planCasters(d,offset,frame);
    buildGeometry(cb,offset,sun,grid.maxVertex);
    if(!scene.sunDeferred)sun.filter={scene.buffer,scene.filterOffset,bytes};
    sun.history={scene.buffer,scene.historyOffset,scene.historyBytes};
    scene.tracedLayers=sun.tracedLayers;
    scene.completeLayers=sun.completeLayers;
    scene.sunCommand=cb;
    scene.sunDepth=sun.depth.image;
    scene.sunCamera=sun.constants[0];
    return true;
}

bool buildReceivers(const Device& d,VkCommandBuffer cb,uint64_t frame,ShadowFrame& light) {
    const auto& depth=light.depth;
    const auto& camera=light.constants[0];
    if(!vkCmdPushDescriptorSetKHR || !depth.view || depth.size.width<2 || depth.size.height<2 ||
       !camera.buffer || camera.range<cameraBytes)return false;
    std::lock_guard lock(mutex);
    if(frame!=casterFrame() || !ensureScene(d))return false;
    // Recording order across workers is not submission order. Only the same
    // command buffer proves the matching XFB build precedes these queries.
    if(scene.sunCommand==cb && scene.sunDepth==depth.image && scene.tracedLayers) {
        scene.lampFrame=frame;
        if(scene.sunDeferred || scene.culled) {
            // The first lamp after a while: give it every caster again.
            if(scene.culled) {
                waitForTransfers(cb,true);
                placeCopies(cb,frame%slots*scene.slotBytes,false);
            }
            recordBuilds(cb,frame%slots*scene.slotBytes,scene.gridMaxVertex);
            scene.sunDeferred=scene.culled=false;
        }
        light.scene=scene.tlas();
        light.meshStep=0; // Light clip spaces, not a camera-depth grid.
        light.constants[0]=scene.sunCamera; // Includes the cascade count at c[93].
        light.tracedLayers=scene.tracedLayers;
        light.completeLayers=scene.completeLayers;
        light.materials=scene.materials().drawCount?&scene.materials():nullptr;
        if(++scene.spotQueries==1 || scene.spotQueries%2400==0)
            std::fprintf(stderr,"[SOTR] local RT frame %lu: %lu spot passes using same-frame XFB\n",
                         frame,scene.spotQueries);
        return true;
    }
    light.materials=nullptr;
    light.tracedLayers=light.completeLayers=0;
    if(scene.meshUnavailable)return false;
    // A different worker's build may execute after this dispatch. Rebuild
    // there, but share the mesh across consecutive lights in the same CB.
    if(scene.meshCommand==cb && scene.meshDepth==depth.view &&
       scene.meshCamera.buffer==camera.buffer && scene.meshCamera.offset==camera.offset) {
        light.scene=scene.tlas();
        light.meshStep=scene.meshStep;
        return true;
    }
    // Leave the current frame's XFB slot free even if a sun worker starts later.
    const VkDeviceSize offset=(frame+1)%slots*scene.slotBytes;
    uint32_t step=5-shadowQuality();
    waitForTransfers(cb,false);
    const auto grid=writeGrid(cb,light,offset,scene.capacity,0,step);
    if(!grid.triangles)return false;
    buildGeometry(cb,offset,light,grid.maxVertex,grid.triangles);
    if(scene.sunCommand==cb)scene.sunCommand={};
    scene.meshCommand=cb;
    scene.meshDepth=depth.view;
    scene.meshCamera=camera;
    scene.meshStep=light.meshStep=step;
    if(++scene.meshBuilds==1 || scene.meshBuilds%600==0)
        std::fprintf(stderr,"[SOTR] local RT frame %lu: %ux%u depth, %u mesh triangles, %u px spacing\n",
                     frame,depth.size.width,depth.size.height,grid.triangles,step);
    return true;
}
void destroyScene() {
    std::lock_guard lock(mutex);
    ++epoch;
    reportSample();
    release();
}
} // namespace sotr
