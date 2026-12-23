#include "culling.hpp"
#include "memory.hpp"
#include "casters.hpp"
#include "menu.hpp"
#include "profile.hpp"
#include "sync.hpp"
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
constexpr uint32_t maxTriangles = 7'200'000, samples = 32;
constexpr uint32_t geometryCount = 2*shadowCascades;
constexpr VkExtent2D referenceSize{3840,2160};
constexpr VkDeviceSize sceneBudget(VkDeviceSize heap, bool shared) {
    if(shared || heap <= (16ull << 30))return std::min<VkDeviceSize>(1856ull << 20,heap/12);
    return std::min<VkDeviceSize>(3ull << 30,heap/8);
}
constexpr VkDeviceSize listBudget(VkDeviceSize heap) { return std::min<VkDeviceSize>(128ull << 20,heap/104); }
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
constexpr VkDeviceSize tableBytes=indexBytes+maxDraws*(sizeof(CutoutDraw)+materialBytes);
bool enabled(const char* key) {
    auto v=std::getenv(key);
    return !v || std::strcmp(v,"0");
}
// Changes the frames that would otherwise fall back to the cascade's shadow map.
const bool holdFarCascade=enabled("SOTR_SHADOW_HOLD");
bool cullingAllowed() { return !abOff(); }
constexpr uint32_t minCulled=200'000;
struct Stream {
    uint32_t capacity{}, count{};
    VkDeviceSize offset{};
    uint64_t wanted{}, peak{}; // Triangles, including those that did not fit.
};
// The distant cascade stays raster. Its solid ID identifies the sun grid;
// its unused cutout slot holds a mutually exclusive standalone spot mesh.
constexpr uint32_t receiverSlot=shadowCascades-1, meshSlot=geometryCount-1, topSlot=geometryCount;
struct Structure {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress reference{};
    VkDeviceSize size{};
};
struct Need { // Of one build, aligned.
    VkDeviceSize structure{}, scratch{};
};
struct Demand { // Of one frame.
    VkDeviceSize bytes{}, least{}; // The least slows a frame down, but loses nothing.
    bool urgent{};
    void add(VkDeviceSize n,bool now=false) {
        bytes=std::max(bytes,n);
        urgent|=now;
    }
};
constexpr auto xfbStage = VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT;
constexpr auto xfbWrite = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT;
constexpr VkPipelineStageFlags geometryStage = VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
constexpr VkDescriptorType meshBindings[] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
constexpr uint32_t maxStrips=64;
constexpr VkDeviceSize counterBytes=maxStrips*sizeof(uint32_t);
// The farthest cascade is drawn every other frame and sampled with its older
// matrix in between. Its last capture stays valid for exactly that long.
struct Kept {
    uint32_t layer{}, solids{}, cutouts{}, captured{};
    uint64_t frame{};
    bool usable{}, incomplete{}, whole{}; // Whole: its structures hold every caster.
    std::vector<CapturedCutout> pending;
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
    Device gpu{};
    VkPipelineStageFlags captureStages{}; // Every stage that can write caster vertices.
    Block lasting; // The TLAS, then the filter's history.
    VkDeviceSize budget{}, scratchAlignment{}, maxFeedbackBytes{}, counterOffset{}, historyOffset{}, historyBytes{};
    VkAccelerationStructureKHR tlas{};
    Structure structures[topSlot]{};
    VkDeviceSize placed{}; // End of the sun structures. Free storage follows.
    Demand captureDemand, storageDemand, workDemand;
    uint32_t weights[geometryCount]{}, limits[geometryCount]{}, triangleLimit{}, gridCapacity{}, lampGridCapacity{};
    uint32_t used{}, draws{};
    Stream streams[geometryCount]{}; // solids first, then cutouts, each near to far
    ShadowMaterials tables[2]{};
    ShadowMaterials& materials() { return tables[epochIndex]; }
    uint32_t epochIndex{}, finished{}, missing{}, unavailable{};
    uint32_t workers[shadowCascades]{}, previousWorkers[shadowCascades]{};
    bool ahead{}, cleared[shadowCascades]{};
    std::vector<CapturedCutout> pending[shadowCascades];
    std::vector<CutoutDraw> cutouts;
    std::vector<VkDescriptorBufferInfo> uniforms;
    std::vector<VkBufferCopy> copies;
    uint32_t incomplete{};
    FrameArena::Slice table; // This frame's block ranges, flags, draws and material rows.
    uint32_t flags[shadowCascades]{}; // The flags in the table, which the CPU must not read back.
    VkDeviceAddress instances{};
    VkDeviceSize culledOffset{}, culledBytes{}, copyPeak{}; // The culled copies, and what they needed lately.
    // The sun build uses these copies while set.
    CulledStream plan[geometryCount]{};
    bool planned{}, culled{};
    uint64_t surprise{}, lampHold{}, surprises{}; // Frames with a lamp the culling did not expect.
    uint32_t gridMaxVertex{};
    Kept kept;
    uint32_t history[shadowCascades]{}, reused{}; // One bit per frame: was this layer drawn?
    uint32_t held{}; // Reused layers whose whole structures are still in place.
    uint64_t meshFrame{}, reuses{}, historyFrame{};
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
    bool meshUnavailable{}, meshOverlaps{}; // The lamp mesh shares storage with the sun.
    VkCommandBuffer meshCommand{};
    VkImageView meshDepth{};
    VkDescriptorBufferInfo meshCamera{};
    uint32_t meshStep{};
    uint64_t meshBuilds{};
};
Scene scene;
// Captured casters, their culled copies and the surface grids.
ResizableBlock captures;
ResizableBlock storage; // Bottom level structures.
// Build scratch first. Once the structures stand, the same bytes hold the shadow
// filter's samples and the ray lists. No build and filter of one frame can overlap:
// the filter needs the rays, and the rays need the structures.
ResizableBlock workspace;
FrameArena arena;
std::mutex mutex;
std::condition_variable castersClosed;
std::atomic<uint64_t> epoch{};

auto passFor(VkCommandBuffer cb) {
    return std::find_if(scene.passes.begin(),scene.passes.end(),[cb](const Pass& p){ return p.cb==cb; });
}
// The device is idle.
void release() {
    auto device=scene.device;
    destroyCulling();
    if(scene.stripPipeline)vkDestroyPipeline(device,scene.stripPipeline,nullptr);
    if(scene.meshPipeline)vkDestroyPipeline(device,scene.meshPipeline,nullptr);
    if(scene.meshLayout)vkDestroyPipelineLayout(device,scene.meshLayout,nullptr);
    if(scene.meshSet)vkDestroyDescriptorSetLayout(device,scene.meshSet,nullptr);
    if(scene.sampleReady)vkDestroyEvent(device,scene.sampleReady,nullptr);
    if(scene.queries)vkDestroyQueryPool(device,scene.queries,nullptr);
    for(const auto& s:scene.structures)
        if(s.handle)vkDestroyAccelerationStructureKHR(device,s.handle,nullptr);
    if(scene.tlas)vkDestroyAccelerationStructureKHR(device,scene.tlas,nullptr);
    if(scene.lasting.buffer)destroyBlock(device,scene.lasting);
    for(auto* block:{&captures,&storage,&workspace})block->close();
    arena.close();
    scene={};
}
// Every way a caster pass can write vertices on this device.
Use captureWrite() {
    Use use{scene.captureStages,xfbWrite|VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT};
    if(scene.captureStages&geometryStage)use.access|=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    return use;
}
struct Build {
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildRangeInfoKHR range{};

    VkAccelerationStructureBuildGeometryInfoKHR describe(uint32_t slot,VkDeviceAddress address,uint32_t count,
                                                         uint32_t gridMaxVertex=0) {
        VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type=slot==topSlot?VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR:VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        info.flags=VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        info.mode=VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount=1;
        info.pGeometries=&geometry;
        info.dstAccelerationStructure=slot==topSlot?scene.tlas:scene.structures[slot].handle;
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

Need needOf(const VkAccelerationStructureBuildGeometryInfoKHR& info,uint32_t count) {
    VkAccelerationStructureBuildSizesInfoKHR req{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(scene.device,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&info,&count,&req);
    return {alignUp(req.accelerationStructureSize,256),alignUp(req.buildScratchSize,scene.scratchAlignment)};
}
Need needOf(uint32_t slot,uint32_t count,uint32_t gridMaxVertex=0) {
    if(!count)return {};
    Build build;
    return needOf(build.describe(slot,0,count,gridMaxVertex),count);
}
bool createStructure(uint32_t slot,VkDeviceSize offset,VkDeviceSize size) {
    auto& structure=scene.structures[slot];
    retire(scene.gpu,structure.handle);
    structure={};
    if(!size)return true;
    VkAccelerationStructureCreateInfoKHR create{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    create.buffer=storage->buffer;
    create.type=VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    create.offset=offset;
    create.size=size;
    VkAccelerationStructureKHR handle;
    if(vkCreateAccelerationStructureKHR(scene.device,&create,nullptr,&handle)!=VK_SUCCESS)return false;
    VkAccelerationStructureDeviceAddressInfoKHR ref{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    ref.accelerationStructure=handle;
    structure={handle,vkGetAccelerationStructureDeviceAddressKHR(scene.device,&ref),size};
    return true;
}
// The structures stay where they are while every build fits. Otherwise all move,
// and a held cascade is built again from its capture, which is still in place.
bool placeStructures(const Need (&needs)[meshSlot]) {
    bool fits=true;
    VkDeviceSize sizes[meshSlot],total=0;
    for(uint32_t i=0;i<meshSlot;++i) {
        fits&=needs[i].structure<=scene.structures[i].size;
        sizes[i]=alignUp(std::max(scene.structures[i].size,needs[i].structure*9/8),256);
        total+=sizes[i];
    }
    if(fits)return true;
    scene.held=0;
    const bool spare=total<=storage->size;
    VkDeviceSize offset=0;
    bool created=createStructure(meshSlot,0,0);
    for(uint32_t i=0;i<meshSlot;++i) {
        const auto size=spare?sizes[i]:needs[i].structure;
        created=created && createStructure(i,offset,size);
        offset+=size;
    }
    scene.placed=offset;
    return created;
}
VkAccelerationStructureInstanceKHR instanceOf(uint32_t slot) {
    VkAccelerationStructureInstanceKHR instance{};
    instance.accelerationStructureReference=scene.structures[slot].reference;
    // One transform per instance instead of transforming every outer vertex.
    // The sun grid has its own mask so XFB spot queries never visit it.
    instance.instanceCustomIndex=slot==meshSlot?0:slot;
    instance.mask=slot==meshSlot?0xff:1u<<slot;
    if(slot>=receiverSlot)instance.flags=VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    for(unsigned axis=0;axis<3;++axis)instance.transform.matrix[axis][axis]=1.f;
    if(slot!=receiverSlot && slot!=meshSlot)instance.transform.matrix[2][3]=8.f*(slot%shadowCascades);
    return instance;
}
bool placeInstances(const VkAccelerationStructureInstanceKHR* instances,uint32_t count) {
    const auto slice=arena.take(count*sizeof(*instances));
    if(!slice.data)return false;
    std::memcpy(slice.data,instances,count*sizeof(*instances));
    scene.instances=slice.address;
    return true;
}

VkDeviceSize gridBytes() { return alignUp(Grid{scene.gridCapacity,gridVertexLimit(scene.gridCapacity)}.bytes(),256); }
constexpr VkDeviceSize streamStride(uint32_t slot) { return triangleBytes*(slot<shadowCascades?1:2); }
uint32_t neededTriangles(uint32_t slot) { return uint32_t(std::min<uint64_t>(scene.streams[slot].peak,scene.limits[slot])); }
// Divide the capture between the streams of the coming frame. The culled copies
// go behind the cutouts: one binding must reach both. A stream whose copy does
// not fit is built whole, which costs far more than the memory.
void arrangeStreams() {
    StreamShare shares[2*receiverSlot];
    uint32_t capacity[2*receiverSlot];
    const auto slotOf=[](uint32_t i){ return i<receiverSlot?i:i-receiverSlot+shadowCascades; };
    VkDeviceSize needed=0;
    for(uint32_t i=0;i<std::size(shares);++i) {
        const auto slot=slotOf(i);
        shares[i]={neededTriangles(slot),scene.weights[slot],uint32_t(streamStride(slot))};
        needed+=VkDeviceSize(shares[i].needed)*shares[i].bytes;
    }
    const auto available=captures->size-gridBytes()-counterBytes-1024;
    needed+=needed/16; // The next frame can draw a little more.
    const auto copies=std::clamp(scene.copyPeak,available/5,std::max(available/5,available-std::min(available,needed)));
    shareStreams(available-copies,scene.triangleLimit,uint64_t(blockCount)<<blockShift,shares,capacity);
    for(uint32_t i=0;i<std::size(shares);++i)scene.streams[slotOf(i)].capacity=std::min(capacity[i],scene.limits[slotOf(i)]);
    VkDeviceSize offset=0;
    for(uint32_t i=0;i<geometryCount;++i) {
        auto& stream=scene.streams[i];
        stream.offset=offset;
        if(i==receiverSlot) {
            stream.capacity=scene.gridCapacity;
            offset+=gridBytes();
            continue;
        }
        offset+=stream.capacity*streamStride(i);
    }
    scene.counterOffset=offset;
    scene.culledOffset=alignUp(offset+counterBytes,256);
    scene.culledBytes=(captures->size-scene.culledOffset)&~255ull;
}
VkDeviceSize roomFor(const ResizableBlock& block) {
    const auto others=scene.lasting.size+captures.reserved()+storage.reserved()+workspace.reserved()-block.reserved();
    return scene.budget>others?(scene.budget-others)/256*256:0;
}
// Between two frames: pass on what the last one needed, and adopt larger or
// smaller blocks that are ready. The GPU keeps the old ones until it is done.
void renewMemory(uint64_t frame) {
    if(!captures->buffer)return;
    VkDeviceSize wanted=0,triangles=0;
    for(uint32_t i=0;i<geometryCount;++i) {
        auto& stream=scene.streams[i];
        if(i%shadowCascades==receiverSlot)continue;
        stream.peak=std::max(stream.wanted,stream.peak-stream.peak/256);
        stream.wanted=0;
        const auto needed=neededTriangles(i),count=needed+streamMargin(needed);
        triangles+=count;
        wanted+=count*streamStride(i);
    }
    if(triangles>scene.triangleLimit)wanted=wanted*scene.triangleLimit/triangles;
    VkDeviceSize copies=0;
    for(uint32_t i=0;i<geometryCount;++i)copies+=scene.plan[i].wanted*streamStride(i);
    scene.copyPeak=std::max(copies/8*9+1024,scene.copyPeak-scene.copyPeak/256);
    std::fill(std::begin(scene.plan),std::end(scene.plan),CulledStream{});
    if(wanted)scene.captureDemand.add(wanted+std::max(wanted/4,scene.copyPeak)+gridBytes()+counterBytes+1024,scene.dropped);
    // Without room for the structures casters are missing. Then the captures give up
    // spare room, and the scratch as well: builds in several batches and shorter ray
    // lists only cost time.
    if(scene.storageDemand.bytes)storage.demand(scene.storageDemand.bytes,roomFor(storage),scene.storageDemand.urgent);
    const auto missing=std::max(scene.storageDemand.bytes,storage.reserved())-storage.reserved();
    if(const auto& capture=scene.captureDemand;capture.bytes) {
        const auto room=roomFor(captures);
        const bool yield=missing+captures->size>room;
        // Two margins of a quarter are in the demand: for the next frame and for growth.
        captures.demand(yield?capture.bytes/5*4:capture.bytes,room-std::min(room,missing),capture.urgent && !yield,yield);
    }
    if(const auto& work=scene.workDemand;work.bytes) {
        const auto room=roomFor(workspace);
        const bool yield=missing+workspace->size>room;
        const auto needed=std::min(room,work.least/4*5+Sizing::step);
        workspace.demand(yield?work.least:work.bytes,std::max(needed,room-std::min(room,missing)),work.urgent,yield);
    }
    scene.captureDemand=scene.storageDemand=scene.workDemand={};
    workspace.adopt();
    if(storage.adopt()) {
        for(uint32_t i=0;i<topSlot;++i)createStructure(i,0,0);
        scene.placed=0;
    }
    // A cascade that may be held keeps its capture for one more frame.
    if(!scene.kept.usable || scene.kept.frame+1!=frame) {
        captures.adopt();
        arrangeStreams();
    }
    collectRetired();
}
void setFlag(uint32_t index,uint32_t value) {
    std::memcpy(scene.table.data+(blockCount+index)*sizeof(value),&value,sizeof(value));
    scene.flags[index]=value;
}
bool startTable() {
    scene.kept.captured=scene.flags[scene.kept.layer];
    scene.table={};
    if(!arena.next())return false;
    scene.table=arena.take(tableBytes);
    if(!scene.table.data)return false;
    for(uint32_t i=0;i<shadowCascades;++i)setFlag(i,0);
    return true;
}

bool openMemory(const Device& d,VkDeviceSize budget,VkDeviceSize largest,VkExtent2D extent) {
    scene.device=d.device;
    scene.gpu=d;
    scene.budget=budget;
    scene.captureStages=xfbStage|(d.geometry?geometryStage:0u);
    for(auto& table:scene.tables)table.textureLimit=d.cutouts;
    constexpr VkBufferUsageFlags shader=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    constexpr VkBufferUsageFlags input=VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    // History persists across AS builds: one sample pair per pixel plus the camera.
    const auto pixels=std::min(VkDeviceSize(extent.width)*extent.height,VkDeviceSize(referenceSize.width)*referenceSize.height);
    scene.historyBytes=(pixels+10)*8;
    const auto top=needOf(topSlot,meshSlot);
    scene.historyOffset=top.structure;
    if(!createBlock(d,scene.historyOffset+scene.historyBytes,shader|VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,scene.lasting))return false;
    VkAccelerationStructureCreateInfoKHR create{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    create.buffer=scene.lasting.buffer;
    create.type=VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    create.size=top.structure;
    if(vkCreateAccelerationStructureKHR(d.device,&create,nullptr,&scene.tlas)!=VK_SUCCESS) {
        scene.tlas={};
        return false;
    }
    if(!arena.open(d,tableBytes+4096,shader|input|VK_BUFFER_USAGE_TRANSFER_DST_BIT))return false;
    if(budget<scene.lasting.size+(64ull<<20))return false;
    // A change of size can cost a slow frame. So start with enough for every scene that
    // was measured, and on a small card with nearly all of the budget.
    const auto room=budget-scene.lasting.size;
    if(!captures.open(d,shader|input|VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT|VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT|
                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,std::min<VkDeviceSize>(512ull<<20,room/100*27)&~255ull,largest) ||
       !storage.open(d,VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     std::min<VkDeviceSize>(880ull<<20,room/100*53)&~255ull,largest) ||
       !workspace.open(d,shader|VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       std::min<VkDeviceSize>(336ull<<20,room/100*18)&~255ull,largest))return false;
    if(captures->address%16 || captures->size<=gridBytes()+(1ull<<20))return false;
    arrangeStreams();
    std::fprintf(stderr,"[SOTR] RT scene: %.0f MiB for captures, %.0f structures, %.0f scratch and filter, %.0f history; may grow to %.0f MiB\n",
                 double(captures->size)/(1<<20),double(storage->size)/(1<<20),double(workspace->size)/(1<<20),
                 double(scene.lasting.size)/(1<<20),double(budget)/(1<<20));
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
       as.maxInstanceCount<meshSlot || !as.minAccelerationStructureScratchOffsetAlignment ||
       xfb.maxTransformFeedbackBufferDataStride<2*stride || xfb.maxTransformFeedbackBufferDataSize<2*stride ||
       xfb.maxTransformFeedbackStreamDataSize<2*stride)return false;
    VkDeviceSize localHeap=0;
    for(uint32_t i=0;i<memory.memoryHeapCount;++i)
        if(memory.memoryHeaps[i].flags&VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            localHeap=std::max(localHeap,memory.memoryHeaps[i].size);
    const bool shared=props.properties.deviceType==VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    const auto budget=sceneBudget(localHeap,shared)+listBudget(localHeap);
    // One descriptor covers the cutouts and their copies, or the ray lists.
    const auto largest=std::min({budget,alloc.maxMemoryAllocationSize,buffers.maxBufferSize?buffers.maxBufferSize:budget,
                                 VkDeviceSize(props.properties.limits.maxStorageBufferRange)})&~255ull;
    // The swapchain bounds a changing internal render scale for this scene's lifetime.
    const auto extent=d.outputExtent.width && d.outputExtent.height?d.outputExtent:referenceSize;
    auto limit=std::min<uint64_t>(budget>(1856ull<<20)?maxTriangles:4'100'000,as.maxPrimitiveCount);
    if(shared) {
        // Output pixels bound the grid; the caster LOD is independent of
        // render scale. Reserve space for both near layers even at 720p.
        const auto pixels=uint64_t(extent.width)*extent.height;
        limit=std::min(limit,std::clamp<uint64_t>((pixels+1919)/1920*1920,1'440'000,1'500'000));
    }
    std::fprintf(stderr,"[SOTR] RT budget: %s, %ux%u, %s, %lu triangles, %.1f MiB, %u B scratch alignment\n",
                 props.properties.deviceName,extent.width,extent.height,shared?"integrated":"desktop",
                 limit,double(budget)/(1024*1024),as.minAccelerationStructureScratchOffsetAlignment);
    // Shares of the room that no stream asked for: the outer foliage alone can
    // exceed both inner cascades together, and dense settlements have 2.3M solids
    // in the outer projection. Integrated GPUs trace the two near layers only.
    constexpr uint32_t desktop[]={10,24,40,0,5,11,21,0},integrated[]={23,49,0,0,10,31,0,0};
    static_assert(std::size(desktop)==geometryCount && std::size(integrated)==geometryCount);
    for(auto bytes=budget;bytes>=(96ull<<20);bytes=bytes/5*4) {
        scene.device=d.device;
        scene.scratchAlignment=as.minAccelerationStructureScratchOffsetAlignment;
        for(uint32_t i=0;i<geometryCount;++i)
            scene.weights[i]=i>=shadowCascades && !d.cutouts?0:(shared?integrated:desktop)[i];
        scene.triangleLimit=uint32_t(limit);
        // Night crowds exceed this near the camera. Tracing all of them cost 7% of the frame
        // rate and showed no difference, so the game's shadow map covers what is over.
        // Up to 16 GB the same holds for all cascades: tracing the rest cost 2 to 3%.
        const bool large=limit==maxTriangles;
        const auto crowd=large?maxTriangles:std::min<uint64_t>(limit,sceneBudget(localHeap,shared)/512);
        for(uint32_t i=0;i<geometryCount;++i)
            scene.limits[i]=uint32_t(shared || (large && i%shadowCascades==2)?limit:crowd*desktop[i]/120);
        // The spacing of the surface grid follows from this limit, and with it the
        // picture. Keep it independent of how much memory the casters take.
        scene.gridCapacity=shared?84'000:uint32_t(std::min<uint64_t>(540'000,sceneBudget(localHeap,shared)/4267))&~15u;
        scene.lampGridCapacity=shared?scene.gridCapacity:uint32_t(std::min<uint64_t>(1'500'000,limit));
        if(openMemory(d,bytes,largest,extent)) {
            scene.epochIndex=casterFrame()%std::size(scene.tables);
            scene.maxFeedbackBytes=xfb.maxTransformFeedbackBufferSize;
            if(!startTable())scene.invalid=true;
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
    return captures->buffer && scene.device==d.device;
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
void sealMaterials() {
    auto& m=scene.materials();
    scene.cutouts.clear();
    scene.uniforms.clear();
    const auto base=scene.streams[shadowCascades].offset;
    auto bindTexture=[&](const VkDescriptorImageInfo& image) {
        for(uint32_t i=0;i<m.textureCount;++i)
            if(m.textures[i].imageView==image.imageView && m.textures[i].sampler==image.sampler)return i;
        if(m.textureCount==m.textureLimit)return maxCutoutTextures;
        m.textures[m.textureCount]=image;
        return m.textureCount++;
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
            const auto before=m.textureCount;
            uint32_t texture=bindTexture(draw.data.image);
            if(draw.data.mask.imageView && texture!=maxCutoutTextures) {
                const auto mask=bindTexture(draw.data.mask);
                if(mask==maxCutoutTextures) {
                    m.textureCount=before;
                    texture=maxCutoutTextures;
                } else texture|=mask<<16;
            }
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
    }
    m.drawCount=uint32_t(scene.cutouts.size());
}

// A restart token consumes an index without emitting a triangle. Never let
// the BLAS see stale positions from an earlier frame.
void finishStrips(VkCommandBuffer cb) {
    barrier(cb,captureWrite(),computeRead|computeWrite);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,scene.stripPipeline);
    const VkDescriptorBufferInfo counters{captures->buffer,scene.counterOffset,counterBytes};
    for(uint32_t i=0;i<scene.stripCount;++i) {
        const auto& strip=scene.strips[i];
        const auto& stream=scene.streams[strip.layer];
        if(!stream.count)continue;
        const VkDescriptorBufferInfo vertices{captures->buffer,stream.offset,stream.count*triangleBytes};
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

void recordBuilds(VkCommandBuffer cb,uint32_t gridMaxVertex=0,uint32_t meshTriangles=0,const ShadowFrame* culling=nullptr) {
    if(!meshTriangles && scene.stripCount)finishStrips(cb);
    Build builds[meshSlot];
    VkAccelerationStructureBuildGeometryInfoKHR infos[meshSlot];
    const VkAccelerationStructureBuildRangeInfoKHR* ranges[meshSlot];
    VkDeviceSize scratch[meshSlot],total=0;
    uint32_t count=0,instances=meshTriangles?1:0;
    for(uint32_t i=meshTriangles?meshSlot:0;i<(meshTriangles?topSlot:meshSlot);++i) {
        const auto triangles=meshTriangles?meshTriangles:scene.streams[i].count;
        if(!triangles)continue;
        if(!meshTriangles)++instances;
        if(!meshTriangles && scene.held>>(i%shadowCascades)&1)continue;
        const auto& copy=scene.plan[i];
        const bool culled=culling && copy.reserved;
        const auto address=captures->address+(culled?scene.culledOffset+copy.target*stride
                                                    :meshTriangles?scene.culledOffset:scene.streams[i].offset);
        infos[count]=builds[count].describe(i,address,culled?copy.reserved:triangles,gridMaxVertex);
        ranges[count]=&builds[count].range;
        scratch[count]=needOf(infos[count],builds[count].range.primitiveCount).scratch;
        total+=scratch[count];
        ++count;
    }
    scene.workDemand.add(total+scene.scratchAlignment);
    // Wait for vertex writes and previous queries before reusing AS storage and scratch.
    // The scratch held an earlier light's filter samples and ray lists. The culling first clears its tiles.
    const Use building=buildInput|buildRead|buildWrite;
    barrier(cb,captureWrite()|transferWrite|buildWrite|computeWrite|indirectRead,culling?building|transferWrite:building);
    if(culling) {
        cullCasters(cb,casterFrame(),*culling,{captures->buffer,0,scene.culledOffset,scene.culledOffset,
            scene.culledBytes,{arena.buffer(),scene.table.offset,tableBytes}},scene.plan,scene.materials().drawCount);
        barrier(cb,computeWrite,buildInput|computeRead);
    }
    // All at once, unless a rare frame needs more scratch than there is.
    const auto scratchBase=alignUp(workspace->address,scene.scratchAlignment);
    const auto scratchEnd=workspace->address+workspace->size;
    auto at=scratchBase;
    for(uint32_t i=0,first=0;i<count;++i) {
        if(i>first && scratch[i]>scratchEnd-at) {
            vkCmdBuildAccelerationStructuresKHR(cb,i-first,infos+first,ranges+first);
            barrier(cb,buildWrite,buildRead|buildWrite);
            first=i;
            at=scratchBase;
        }
        infos[i].scratchData.deviceAddress=at;
        at+=scratch[i];
        if(i+1==count)vkCmdBuildAccelerationStructuresKHR(cb,count-first,infos+first,ranges+first);
    }
    if(!meshTriangles) {
        const auto far=scene.kept.layer;
        scene.kept.whole=!culling || !(scene.plan[far].reserved || scene.plan[shadowCascades+far].reserved);
    }
    if(profileLevel()) {
        profileEffect(cb,"companion: BLAS");
        profileCount(cb,Counter::BlasBuilds,count);
        profileCount(cb,Counter::TlasInstances,instances);
        for(uint32_t i=0;i<count;++i)profileCount(cb,Counter::BlasTriangles,ranges[i]->primitiveCount);
    }
    barrier(cb,buildWrite,buildRead|buildWrite);
    Build top;
    auto info=top.describe(topSlot,scene.instances,instances);
    info.scratchData.deviceAddress=scratchBase;
    const auto* range=&top.range;
    vkCmdBuildAccelerationStructuresKHR(cb,1,&info,&range);
    if(profileLevel())profileEffect(cb,"companion: TLAS");
    barrier(cb,buildWrite,traceRead|computeRead|computeWrite);
}

// For the game's uniform writes, and for rays that still read the table.
void waitForTransfers(VkCommandBuffer cb) {
    barrier(cb,anyWrite,transferRead|transferWrite);
}

// Leave out what no visible surface can see towards the sun or a known lamp.
// A held cascade is culled again for this frame's surfaces, unless its structures are whole.
void planCasters(const Device& d,uint64_t frame) {
    std::fill(std::begin(scene.plan),std::end(scene.plan),CulledStream{});
    scene.planned=scene.culled=false;
    if(!cullingAllowed() || scene.sunDeferred || !scene.materials().drawCount || frame<scene.lampHold || !knowsLamps(frame))return;
    const auto base=scene.streams[shadowCascades].offset;
    for(uint32_t i=0;i<meshSlot;++i) {
        const auto layer=i%shadowCascades;
        if(layer==receiverSlot || scene.held>>layer&1)continue;
        scene.plan[i]={scene.streams[i].count,uint32_t(scene.streams[i].offset/stride),
                       i<shadowCascades?0:scene.materials().offsets[layer]};
        scene.plan[i].held=scene.reused>>layer&1 || (scene.kept.usable && scene.kept.layer==layer);
    }
    // The receiver tiles cost the same for any scene. Small ones build faster than that.
    uint32_t triangles=0;
    for(const auto& stream:scene.plan)triangles+=stream.count;
    if(triangles<minCulled)return;
    // Whole cutout triangles from the capture's base to their copies.
    const auto phase=uint32_t((2*triangleBytes-(scene.culledOffset-base)%(2*triangleBytes))%(2*triangleBytes)/stride);
    scene.planned=planCulling(d,frame,scene.plan,uint32_t(scene.culledBytes/stride),phase);
    if(!scene.planned)return;
    for(const auto& copy:scene.plan)scene.culled|=copy.reserved!=0;
}
// Tell the ray shader which cutout streams are copies, and where they start.
uint32_t placeCopies(bool culled) {
    uint32_t mask=0;
    auto& m=scene.materials();
    const auto base=scene.streams[shadowCascades].offset;
    for(uint32_t layer=0;layer<receiverSlot;++layer) {
        const auto& stream=scene.streams[shadowCascades+layer];
        const auto& copy=scene.plan[shadowCascades+layer];
        const bool use=culled && copy.reserved;
        const auto at=use?scene.culledOffset+copy.target*stride:stream.offset;
        m.offsets[layer]=uint32_t((at-base)/(2*triangleBytes));
        mask|=uint32_t(use)<<layer;
    }
    return mask;
}

bool buildGeometry(VkCommandBuffer cb,ShadowFrame& target,uint32_t gridMaxVertex,uint32_t meshTriangles=0) {
    if(meshTriangles) {
        const auto instance=instanceOf(meshSlot);
        if(!placeInstances(&instance,1))return false;
        scene.meshFrame=casterFrame();
    } else {
        VkAccelerationStructureInstanceKHR instances[meshSlot];
        uint32_t count=0;
        for(uint32_t i=0;i<meshSlot;++i)
            if(scene.streams[i].count)instances[count++]=instanceOf(i);
        if(!placeInstances(instances,count))return false;
        auto& materials=scene.materials();
        if(materials.drawCount) {
            uint32_t ranges[blockCount];
            const uint32_t blocks=1+((scene.cutouts.back().end-1)>>blockShift);
            for(uint32_t block=0,lo=0,hi=0;block<blocks;++block) {
                while(scene.cutouts[lo].end<=(block<<blockShift))++lo;
                while(hi+1<materials.drawCount && scene.cutouts[hi].end<((block+1)<<blockShift))++hi;
                ranges[block]=lo|(hi<<16);
            }
            const auto& table=scene.table;
            std::memcpy(table.data,ranges,blocks*sizeof(uint32_t));
            std::memcpy(table.data+indexBytes,scene.cutouts.data(),materials.drawCount*sizeof(CutoutDraw));
            // Scatter the game's device-local rows behind the sorted draw index.
            auto pos=table.offset+indexBytes+maxDraws*sizeof(CutoutDraw);
            VkBuffer source{};
            auto flush=[&]{
                if(scene.copies.empty())return;
                vkCmdCopyBuffer(cb,source,arena.buffer(),scene.copies.size(),scene.copies.data());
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
            materials.draws={arena.buffer(),table.offset,pos-table.offset};
            const auto base=scene.streams[shadowCascades].offset;
            materials.vertices={captures->buffer,base,scene.culledOffset+scene.culledBytes-base};
            std::fill(materials.textures+materials.textureCount,materials.textures+materials.textureLimit,materials.textures[0]);
            target.materials=&materials;
            setFlag(receiverSlot,placeCopies(scene.culled));
        }
        // Preserve the material snapshot, but Medium has no sun ray dispatch.
        // Only a matching local light later in this CB will need the AS.
        if(scene.sunDeferred)return true;
    }
    recordBuilds(cb,gridMaxVertex,meshTriangles,!meshTriangles && scene.planned?&target:nullptr);
    target.scene=scene.tlas;
    return true;
}
// Behind the filter's samples, in the scratch of the finished builds.
VkDescriptorBufferInfo listRoom(VkExtent2D size) {
    const auto first=alignUp(filterBytes(size.width,size.height),256);
    const auto wanted=rayListBytes(size);
    scene.workDemand.add(first+wanted,first>workspace->size);
    scene.workDemand.least=std::max(scene.workDemand.least,first+wanted/4);
    if(first>=workspace->size)return {};
    return {workspace->buffer,first,std::min(wanted,workspace->size-first)};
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
    scene.epochIndex=++epoch%std::size(scene.tables);
    renewMemory(epoch);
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
    scene.reused=scene.held=0;
    scene.materials().drawCount=scene.materials().textureCount=0;
    scene.dropped=0;
    scene.atlas={};
    scene.sunCommand={};
    scene.meshCommand={};
    scene.sealed=false;
    scene.invalid=!scene.passes.empty();
    if(captures->buffer && !startTable())scene.invalid=true;
}
void advanceCasterFrame() {
    std::lock_guard lock(mutex);
    if(scene.ahead)scene.ahead=false;
    else nextCapture();
}
bool beginCasters(const Device& d,VkCommandBuffer cb,VkImage atlas,uint32_t layer,bool clear,VkSubpassContents contents) {
    if(layer>=cascadeCount(shadowQuality()))return false;
    std::lock_guard lock(mutex);
    if(!ensureScene(d) || scene.invalid || !scene.streams[layer].capacity)return false;
    if(scene.sealed) {
        // Split workers can still load the sealed layer after the receiver.
        if(!clear) {
            // Atlas loads execute after their clear and before the receiver even when
            // the CPU records them last. Revoke only that layer's permission to relight.
            // The receiver reads the table when it executes, after this frame's submission.
            if(atlas==scene.atlas && scene.cleared[layer])setFlag(layer,0);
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
    // A repeated clear without a seal would merge two frames into one capture.
    if((clear && scene.cleared[layer]) || contents!=VK_SUBPASS_CONTENTS_INLINE ||
       (scene.atlas && scene.atlas!=atlas)) {
        scene.invalid=true;
        castersClosed.notify_one();
        return false;
    }
    if(clear) {
        scene.cleared[layer]=true;
        setFlag(layer,1u<<layer);
    }
    scene.atlas=atlas;
    auto& pass=scene.passes.emplace_back(Pass{cb,frame,layer});
    // The last frame wrote and traced the same memory.
    barrier(cb,buildInput|captureWrite()|computeWrite,captureWrite());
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
bool beginStream(VkCommandBuffer cb,FeedbackStream& feedback,const CasterPipeline& caster,uint64_t triangles,
                 uint32_t instances,uint32_t firstInstance,const Cutout* cutout,bool restart) {
    const auto perInstance=triangles;
    // Without an instance index every instance draws the same triangles.
    // Let them all store one copy, unless each needs its own alpha cutoff.
    if(!caster.direct || caster.instanced || (cutout && cutout->instanceCount))triangles*=instances;
    if(!triangles)return false;
    std::unique_lock lock(mutex);
    auto pass=passFor(cb);
    if(pass==scene.passes.end() || pass->frame!=casterFrame() || scene.sealed || scene.invalid)return false;
    pass->drew=true;
    auto& stream=scene.streams[pass->layer+(cutout?shadowCascades:0)];
    const auto size=triangleBytes*(cutout?2:1);
    const uint32_t bit=1u<<pass->layer;
    stream.wanted+=triangles;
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
        feedback.counter=captures->buffer;
        feedback.counterOffset=scene.counterOffset+scene.stripCount*sizeof(uint32_t);
        scene.strips[scene.stripCount++]={pass->layer,stream.count,uint32_t(triangles)};
    }
    const VkDeviceSize offset=stream.offset+stream.count*size;
    const CapturePush push{captures->address+offset,uint32_t(perInstance),firstInstance};
    if(!caster.direct) {
        // Restart-free lists and strips have an exact post-assembly length. Keep
        // capturing consecutive draws until another worker reserves a gap, the
        // binding runs out, or the caller changes graphics pipeline.
        pass->expected+=uint32_t(triangles);
        const VkDeviceSize end=offset+triangles*size;
        if(feedback.next!=offset || end>feedback.limit) {
            if(!restart)feedback.end(cb);
            const auto bytes=restart?triangles*size:std::min(scene.maxFeedbackBytes,(stream.capacity-stream.count)*size);
            vkCmdBindTransformFeedbackBuffersEXT(cb,0,1,&captures->buffer,&offset,&bytes);
            vkCmdBeginTransformFeedbackEXT(cb,0,0,nullptr,nullptr);
            feedback.limit=offset+bytes;
        }
        feedback.next=end;
    }
    stream.count+=uint32_t(triangles);
    scene.used+=uint32_t(triangles);
    ++scene.draws;
    // Every worker queues for this lock. Record outside it.
    lock.unlock();
    if(caster.direct)caster.push(cb,push);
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
// The finest grid within the capacity, with at least step pixels between its corners.
static Grid gridFor(VkExtent2D size,uint32_t capacity,uint32_t& step) {
    if(scene.meshUnavailable || !vkCmdPushDescriptorSetKHR || capacity<2 || size.width<2 || size.height<2)return {};
    for(;;++step) {
        const uint32_t columns=1+(size.width-2)/step,rows=1+(size.height-2)/step;
        const auto triangles=2ull*columns*rows;
        if(triangles<=capacity)return {uint32_t(triangles),(columns+1)*(rows+1)};
    }
}
// The raster caster pass can omit visible relief. Add those surfaces to the
// same BLAS, without replacing off-screen, animated or alpha-tested casters.
static bool writeGrid(VkCommandBuffer cb,const ShadowFrame& light,VkDeviceSize offset,
                      const Grid& mesh,uint32_t cascades,uint32_t step) {
    const auto& depth=light.depth;
    const auto& camera=light.constants[0];
    const uint32_t columns=1+(depth.size.width-2)/step,rows=1+(depth.size.height-2)/step;
    if(!scene.meshPipeline) {
        auto result=createMeshPipeline();
        if(result!=VK_SUCCESS) {
            scene.meshUnavailable=true;
            std::fprintf(stderr,"[SOTR] receiver mesh pipeline failed (%d)\n",result);
            return false;
        }
    }
    const VkDescriptorBufferInfo vertices{captures->buffer,offset,mesh.bytes()};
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
    barrier(cb,buildInput|captureWrite()|computeWrite,computeWrite);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,scene.meshPipeline);
    vkCmdPushDescriptorSetKHR(cb,VK_PIPELINE_BIND_POINT_COMPUTE,scene.meshLayout,0,std::size(writes),writes);
    const uint32_t grid[]={step,cascades};
    vkCmdPushConstants(cb,scene.meshLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(grid),grid);
    vkCmdDispatch(cb,(columns+7)/8,(rows+7)/8,1);
    if(profileLevel())profileEffect(cb,"companion: receiver grid");
    return true;
}
// Place this frame's builds with every caster, as a lamp can ask for all of them
// after the culling. Until more memory arrives, the farthest cascades stay out.
static bool fitStructures(const Grid& grid) {
    Need needs[meshSlot];
    VkDeviceSize total=0,largest=0;
    for(uint32_t i=0;i<meshSlot;++i) {
        needs[i]=i==receiverSlot?needOf(i,grid.triangles,grid.maxVertex):needOf(i,scene.streams[i].count);
        total+=needs[i].structure;
        largest=std::max(largest,needs[i].scratch);
    }
    const auto scratchRoom=workspace->size-scene.scratchAlignment;
    scene.storageDemand.add(total,total>storage->size);
    scene.workDemand.add(largest+scene.scratchAlignment,largest>scratchRoom);
    scene.workDemand.least=std::max(scene.workDemand.least,largest+scene.scratchAlignment);
    for(uint32_t layer=receiverSlot;layer--;) {
        auto& solid=needs[layer];
        auto& cutout=needs[shadowCascades+layer];
        if(total<=storage->size && std::max(solid.scratch,cutout.scratch)<=scratchRoom)continue;
        total-=solid.structure+cutout.structure;
        solid=cutout={};
        for(auto* stream:{&scene.streams[layer],&scene.streams[shadowCascades+layer]}) {
            scene.used-=stream->count;
            scene.dropped+=stream->count;
            stream->count=0;
        }
        scene.pending[layer].clear();
        scene.incomplete|=1u<<layer;
    }
    return total<=storage->size && needs[receiverSlot].scratch<=scratchRoom && placeStructures(needs);
}
bool buildScene(const Device& d,VkCommandBuffer cb,uint64_t frame,uint32_t cascades,ShadowFrame& sun) {
    std::unique_lock lock(mutex);
    if(frame!=casterFrame() || scene.sealed)return false;
    // The receiver thread clears the atlas in an empty pass. A different
    // worker records the geometry, sometimes only after that clear closes.
    const bool early=scene.passes.empty() && !scene.used;
    const auto quality=shadowQuality();
    const auto available=scene.device && !scene.weights[2]?2u:receiverSlot;
    const auto requested=(1u<<std::min(cascadeCount(quality),available))-1;
    const auto active=requested&((1u<<cascades)-1);
    // An off frame of the alternating cascade, once eight frames in a row have
    // shown the pattern. A cut must not carry the last scene's rhythm along.
    if(scene.historyFrame+1!=frame)std::fill_n(scene.history,shadowCascades,0u);
    scene.historyFrame=frame;
    const auto last=uint32_t(std::bit_width(active))-1;
    const bool resting=active && (scene.history[last]&255)==0x55 && !scene.cleared[last];
    const auto expected=active&~scene.unavailable&~(resting?1u<<last:0u);
    const auto closed=[expected]{
        return scene.invalid || (scene.passes.empty() && !(expected&~scene.finished));
    };
    std::optional<StallTimer> stall;
    if(!closed()) {
        stall.emplace(Stall::Casters);
        constexpr auto budget=std::chrono::milliseconds(6);
        // A worker starting just before the deadline still needs time to close.
        // Slices arrive in few long passes; dropping a frame costs more than waiting.
        if(!castersClosed.wait_for(lock,budget,closed) && !scene.passes.empty())
            castersClosed.wait_for(lock,2*budget,closed);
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
        scene.held=kept.whole?scene.reused:0;
        setFlag(last,kept.captured);
        ++scene.reuses;
        shorter&=~scene.reused;
        scene.streams[last].count=kept.solids;
        scene.streams[shadowCascades+last].count=kept.cutouts;
        scene.used+=kept.solids+kept.cutouts;
        scene.pending[last].swap(kept.pending);
        if(kept.incomplete)scene.incomplete|=scene.reused;
    }
    kept.usable=false;
    if((!scene.used) || d.device!=scene.device || scene.atlas!=sun.atlas)return false;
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
    }
    const auto bytes=filterBytes(sun.mask.size.width,sun.mask.size.height);
    sun.lists=listRoom(sun.mask.size);
    scene.sunDeferred=quality<2 || bytes>workspace->size;
    Grid grid;
    uint32_t step=5-quality;
    if(!scene.sunDeferred && (scene.streams[0].count || scene.streams[shadowCascades].count))
        grid=gridFor(sun.depth.size,scene.streams[receiverSlot].capacity,step);
    if(!fitStructures(grid)) {
        scene.used=0;
        return false;
    }
    // The material pass below may drop or merge draws. Keep what was captured.
    if(active && !scene.reused) {
        kept.layer=last;
        kept.frame=frame;
        kept.whole=false;
        kept.solids=scene.streams[last].count;
        kept.cutouts=scene.streams[shadowCascades+last].count;
        if((scene.history[last]&7)==5) {
            kept.pending=scene.pending[last];
            kept.usable=true;
        }
    }
    sealMaterials();
    if(!scene.used)return false;
    kept.incomplete=active && scene.incomplete>>last&1;
    if(scene.meshCommand==cb)scene.meshCommand={};
    sun.tracedLayers=0;
    for(unsigned layer=0;layer<shadowCascades;++layer) {
        if(scene.streams[layer].count || scene.streams[shadowCascades+layer].count)sun.tracedLayers|=1u<<layer;
    }
    // Only textured passes bind the GPU completion flags. A load without
    // a matching clear cannot prove that the entire atlas was captured.
    if(scene.materials().drawCount) {
        for(unsigned i=0;i<receiverSlot;++i)
            if(!scene.cleared[i] && !(scene.reused>>i&1))scene.incomplete|=1u<<i;
    } else scene.incomplete|=shorter;
    sun.completeLayers=sun.tracedLayers&~scene.incomplete;
    if(scene.materials().drawCount)waitForTransfers(cb);
    if(!(sun.tracedLayers&1u) || (grid.triangles && !writeGrid(cb,sun,scene.streams[receiverSlot].offset,grid,cascades,step)))grid={};
    scene.streams[receiverSlot].count=grid.triangles;
    scene.used+=grid.triangles;
    const bool overflow=scene.dropped || scene.unbound || scene.excessDraws;
    if(++scene.builds==1 || scene.builds%600==0 || (overflow && !scene.reportedOverflow)) {
        std::fprintf(stderr,"[SOTR] sun RT frame %lu: %u XFB draws, %u BLAS triangles, %u skipped draws, %u unbound cutouts, %u draw table overflow, %lu triangles over capacity, %lu overlaps, %lu early receivers recovered, %lu late passes, %lu caster timeouts\n",
                     frame,scene.draws,scene.used,scene.skipped,scene.unbound,scene.excessDraws,scene.dropped,scene.overlaps,scene.early,scene.late,scene.timeouts);
        const auto& s=scene.streams;
        std::fprintf(stderr,"[SOTR] sun geometry solid+cutout: L0 %u+%u L1 %u+%u L2 %u+%u, %u surface triangles, %u textures, %u records, requested/traced/complete masks %x/%x/%x\n",
                     s[0].count,s[4].count,s[1].count,s[5].count,s[2].count,s[6].count,s[receiverSlot].count,
                     scene.materials().textureCount,scene.materials().drawCount,requested,sun.tracedLayers,sun.completeLayers);
        if(scene.stripCount)std::fprintf(stderr,"[SOTR] bounded restart strips: %u\n",scene.stripCount);
        if(scene.reuses)std::fprintf(stderr,"[SOTR] far cascade held in %lu frames\n",scene.reuses);
        std::fprintf(stderr,"[SOTR] RT memory: captures %.0f MiB, structures %.0f of %.0f, scratch and filter %.0f\n",
                     double(captures->size)/(1<<20),double(scene.placed)/(1<<20),double(storage->size)/(1<<20),
                     double(workspace->size)/(1<<20));
        scene.reportedOverflow|=overflow;
    }
    scene.gridMaxVertex=grid.maxVertex;
    planCasters(d,frame);
    if(!buildGeometry(cb,sun,grid.maxVertex))return false;
    if(!scene.sunDeferred)sun.filter={workspace->buffer,0,bytes};
    sun.history={scene.lasting.buffer,scene.historyOffset,scene.historyBytes};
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
    light.lists=listRoom(light.mask.size);
    // Recording order across workers is not submission order. Only the same
    // command buffer proves the matching XFB build precedes these queries.
    if(scene.sunCommand==cb && scene.sunDepth==depth.image && scene.tracedLayers) {
        noteLamp(frame,light.lamp);
        const bool whole=scene.culled && !coversLamp(light.lamp);
        if(scene.sunDeferred || whole) {
            // A lamp that the culling did not expect gets every caster again.
            if(whole) {
                // Two in a row cost more than culling saves.
                if(scene.surprise && frame-scene.surprise<60)scene.lampHold=frame+60;
                scene.surprise=frame;
                if(++scene.surprises==1 || scene.surprises%100==0)
                    std::fprintf(stderr,"[SOTR] sun build repeated for %lu unexpected lamps\n",scene.surprises);
                // The sun's rays in this command buffer read the first value.
                waitForTransfers(cb);
                const auto mask=placeCopies(false);
                vkCmdUpdateBuffer(cb,arena.buffer(),scene.table.offset+(blockCount+receiverSlot)*sizeof(mask),sizeof(mask),&mask);
            }
            recordBuilds(cb,scene.gridMaxVertex);
            scene.sunDeferred=scene.culled=false;
        }
        light.scene=scene.tlas;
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
        light.scene=scene.tlas;
        light.meshStep=scene.meshStep;
        return true;
    }
    uint32_t step=5-shadowQuality();
    const auto grid=gridFor(depth.size,scene.lampGridCapacity,step);
    const auto need=needOf(meshSlot,grid.triangles,grid.maxVertex);
    if(!grid.triangles)return false;
    // The captures of this frame may already be in place. The culled copies are
    // not: only the sun's command buffer writes and reads them.
    const bool gridFits=grid.bytes()<=scene.culledBytes;
    const auto workspaceNeed=need.scratch+scene.scratchAlignment;
    scene.captureDemand.add((grid.bytes()+1024)*5+gridBytes(),!gridFits);
    scene.storageDemand.add(need.structure,need.structure>storage->size);
    scene.workDemand.add(workspaceNeed,workspaceNeed>workspace->size);
    scene.workDemand.least=std::max(scene.workDemand.least,workspaceNeed);
    if(!gridFits || need.structure>storage->size || workspaceNeed>workspace->size)return false;
    if(scene.structures[meshSlot].size<need.structure) {
        // Behind the sun's structures when there is room, else in their place.
        // Then the next frame cannot hold a cascade, and this one must not either.
        const auto size=std::min(alignUp(need.structure*9/8,256),storage->size);
        const bool apart=scene.placed+size<=storage->size;
        if(!createStructure(meshSlot,apart?scene.placed:0,size))return false;
        scene.meshOverlaps=!apart;
    }
    if(scene.meshOverlaps && scene.held)return false;
    if(!writeGrid(cb,light,scene.culledOffset,grid,0,step) || !buildGeometry(cb,light,grid.maxVertex,grid.triangles))return false;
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
    finishMemory();
    release();
}
} // namespace sotr
