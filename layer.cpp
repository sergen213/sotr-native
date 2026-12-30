#include "casters.hpp"
#include "completion.hpp"
#include "cortao.hpp"
#include "disk.hpp"
#include "engine.hpp"
#include "frames.hpp"
#include "intel.hpp"
#include "light.hpp"
#include "memory.hpp"
#include "menu.hpp"
#include "probe_light.hpp"
#include "sun_mask.hpp"
#include "profile.hpp"
#include "residency.hpp"
#include "sync.hpp"
#include "tracking.hpp"
#include "world.hpp"
#include "xess/super_resolution.hpp"
#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <spirv/unified1/spirv.h>
#include <unistd.h>
#include <smmintrin.h>

namespace sotr {
namespace {
// Hash translated SPIR-V, not addresses or allocation order. An unknown permutation
// stays on the game's normal path. All matched resources are borrowed for recording only.
constexpr uint64_t taa = 0xf6f3af0eff144315, scale = 0x2b9901f511de669c, composite = 0xfad4bd8cd61168d5;
// The game selects this variant when compositing a second premultiplied
// layer before color grading. It still has the same final HUD and LUT.
constexpr uint64_t layeredComposite = 0x292fe47a42f0ea9f;
constexpr uint64_t resolve = 0xb698848aa5f62af5;
constexpr uint64_t sun = 0xa70a04b00438d141;
constexpr uint64_t spot = 0x05461c27c0fd8a86;
constexpr uint64_t btao = 0x3c67a6bb86b03a92;
// Both use idx_uniforms2_cs, including the exact jittered projection used by TAA.
constexpr uint64_t viewPass = flaggedApplyPass, depthPass = 0x85bf2f4f060340a4;
const bool trace = [] { auto v=std::getenv("SOTR_TRACE");return v && !std::strcmp(v,"1"); }();
bool enabled(const char* key) {
    auto value = std::getenv(key);
    return !value || std::strcmp(value,"0") != 0;
}
struct Buffer { VkDeviceMemory memory; VkDeviceSize offset, size; };
struct Mapping { const unsigned char* ptr; VkDeviceSize offset, size; };
struct ImageInfo { VkExtent2D size; bool single; };
struct View { Image image; uint32_t layer; bool sunDepth, sunMask, whole; };
struct SunLayouts { VkImageLayout mask, depth; };
struct Bindings {
    VkDescriptorImageInfo images[11]{};
    VkDescriptorBufferInfo buffers[8]{};
    std::array<unsigned,8> dynamicIndex{};
    uint32_t dynamicCount{};
};
struct Template {
    std::vector<VkDescriptorUpdateTemplateEntry> fields;
    std::array<unsigned,8> dynamicIndex{};
    unsigned dynamicCount{};
};
struct Targets {
    VkImage image{};
    uint32_t layer{};
    bool sunDepth{};
    VkImageView mask{};
    VkImage depth{};
};
struct BoundSet {
    VkDescriptorSet set{};
    VkPipelineLayout layout{};
    uint32_t count{};
    uint32_t offsets[16]{};
};
struct Command {
    VkPipeline compute{};
    VkPipeline graphicsPipe{};
    CasterPipeline caster{};
    FeedbackStream stream{};
    bool casting{};
    uint32_t activeQueries{};
    uint64_t cs{}, ps{};
    BoundSet computeSet{}, graphics[5]{};
    // Only used in the camera's first geometry pass.
    bool geometry{};
    uint8_t mesh{}; // As meshKind().
    VkBuffer indexBuffer{};
    VkDeviceSize indexOffset{};
    VkIndexType indexType{};
    uint32_t vertexStride{}; // In words.
    VkFramebuffer framebuffer{};
    VkRenderPass pass{};
    bool nativeResolve{};
    ShadowFrame directional{};
    uint32_t sunCascades{};
    uint64_t shadowFrame{}, recording{};
    VkRect2D shadowArea{};
    Image hud{}, lut{}, sceneOverlay{};
    VkDescriptorBufferInfo constants{};
};
struct Resources {
    // Recording only reads. Take it exclusively to change anything but sets,
    // which have their own rules. Never taken while tracking a set.
    std::shared_mutex mutex;
    std::unordered_map<VkImage, ImageInfo> images;
    std::unordered_map<VkImage,VkFormat> shadowImages;
    std::unordered_map<VkRenderPass,SunLayouts> sunLayouts;
    std::unordered_set<VkRenderPass> atlasClears;
    std::unordered_map<VkImageView, View> views;
    std::unordered_map<VkFramebuffer, Targets> targets;
    std::unordered_map<VkRenderPass,VkImageLayout> layouts;
    std::unordered_map<VkBuffer, Buffer> buffers;
    std::unordered_map<VkDeviceMemory, Mapping> maps;
    std::unordered_map<VkSampler,VkCompareOp> samplers;
    std::unordered_map<VkDescriptorUpdateTemplate, Template> templates;
    PoolRecords<VkDescriptorSet,VkDescriptorPool,Bindings> sets;
    std::unordered_map<VkCommandBuffer,VkCommandPool> commandPools;
    uint64_t nextRecording{};
    std::unordered_map<VkShaderModule,uint64_t> modules;
    std::unordered_map<VkShaderModule,uint64_t> hashes; // Every module, for diagnostics.
    std::unordered_map<VkPipeline,uint64_t> pipelines;
    // For traced light: the passes and pipelines that draw the level, and the pass that lights it.
    std::unordered_set<VkRenderPass> geometryPasses;
    std::unordered_map<VkPipeline,uint8_t> meshes;
    std::unordered_map<VkShaderModule,uint8_t> rigid; // As rigidMeshSet().
    std::unordered_set<VkShaderModule> discarding;
    struct SetLayout { VkDescriptorSetLayout set; std::vector<VkPushConstantRange> ranges; };
    std::unordered_map<VkPipelineLayout,SetLayout> setLayouts;
    std::unordered_map<VkShaderModule,std::vector<uint32_t>> applyCode;
    std::unordered_map<VkImage,VkImageView> motionViews;
    VkImageView motion{};
    std::unordered_map<VkQueue,uint32_t> queues;
    struct Projection {
        VkDescriptorBufferInfo constants{};
        uint32_t groupsX{}, groupsY{};
    } projection;
    std::unordered_set<uint64_t> reported;
};
Resources resources;
Device gpu{};
PFN_vkGetInstanceProcAddr nextInstance;
PFN_vkGetDeviceProcAddr nextDevice;
VkSwapchainKHR swapchain;
// The game replaces its swapchain between recording a frame and submitting it, for example when
// minimized. That frame still uses the effects, so they outlive a swapchain and wait for the
// next one. After a change of size they pause until frame resetAt has completed and start anew.
bool effectsKept{};
uint64_t resetAt{};
uint64_t temporalResetAt{}; // The same for the upscaler alone, after another version or render size.
uint64_t generationResetAt{}; // The same for frame generation alone, after it was switched off or to another one.
VkSwapchainCreateInfoKHR surface{};
uint32_t surfaceMinImages{}, pushLimit{};
// What the size of the swapchain depends on, besides the generator that it was made for.
struct { uint32_t game{}, most{}, asked{}; } sizing;
bool active{}, rtAvailable{}, fgAvailable{}, fsrAvailable{}, fsr4Available{}, xessAvailable{}, xessGenerationAvailable{}, antiLagAvailable{}, cortaoAvailable{}, lightAvailable{};
std::atomic<bool> rt{}, fg{}, tracedLight{};
std::atomic<unsigned> fsr{};
Generating generation{};
unsigned madeGenerator{}; // What frame generation was made for.
// The game records into independent command buffers on worker threads. Only
// identified passes enter the effects lock, never ordinary draws.
thread_local std::unordered_map<VkCommandBuffer,Command> commands;
// A worker records one buffer at a time, thousands of calls in a row.
thread_local struct { VkCommandBuffer cb; Command* cmd; } lastCommand;
Command& commandFor(VkCommandBuffer cb) {
    if(lastCommand.cb!=cb)lastCommand={cb,&commands[cb]};
    return *lastCommand.cmd;
}
std::mutex effects;
std::condition_variable framePresented;
std::thread::id presenter;
uint32_t presentFamily{};
uint64_t serial{}, scaled{}; // Upscaled frames. A gap in serial starts a new history.
VkExtent2D inputSize{};
unsigned inputUpscaler{};
// What the passes of one frame leave for its later passes and its present, by its number in
// gameFrames. The present comes last and from another thread, often while the next frame is
// recorded already: with one place for all, that frame lost its upscaler and generated image.
// UnregisterResourcesVK retires D's views when recording D+3. FSR 4 + FG
// imports two views per dispatch into seven slots; keep the same three frames.
struct Recorded {
    Output output{};
    Camera camera{};
    bool ready{}, displayed{}; // Upscaled, and copied into the game's picture.
    uint64_t done{}; // As waitFrame(): the GPU has finished with this slot.
};
std::array<Recorded,FrameQueue::size> recorded{};
uint64_t newest{}; // The frame whose passes are being recorded, zero without the upscaler.
// The upscaler replaces the game's TAA and its resolve once an earlier frame proved that
// the upscaled image reaches the screen. replaced holds for one frame, from TAA to TAA.
std::atomic<bool> proven{}, replaced{};
void updateOptions() {
    const unsigned wanted=generator();
    if(wanted!=madeGenerator){
        if(madeGenerator)generationResetAt=frameValue();
        madeGenerator=wanted;
    }
    // The game may composite front-end UI after the HUD draw we intercept.
    // Never interpolate a menu, loading screen, or the transition into one.
    const bool able=!resetAt && !generationResetAt && (!madeByXess(wanted) || intelFrames());
    generation=!wanted?Generating::Off:inGameplay() && able?Generating::On:Generating::Paused;
    fg=generation==Generating::On;
    if(resetAt){
        rt=tracedLight=false;
        fsr=0;
        return;
    }
    rt=selected(SunShadows);
    if(rt && rtAvailable && gpu.device)prepareShadows(gpu);
    tracedLight=selected(IndirectLight) || selected(Reflections);
    if(tracedLight && gpu.device)prepareLight(gpu);
    fsr=upscaler();
}

bool same(VkExtent2D a,VkExtent2D b) { return a.width==b.width && a.height==b.height; }
template<class Map> auto lookup(const Map& map,typename Map::key_type key) {
    auto i=map.find(key);
    return i==map.end()?typename Map::mapped_type{}:i->second;
}
Image image(const Bindings& b,unsigned slot) {
    auto in=b.images[slot];
    auto result=lookup(resources.views,in.imageView).image;
    result.layout=in.imageLayout;
    return result;
}
VkDescriptorBufferInfo buffer(const BoundSet& set,const Bindings& b,unsigned slot) {
    auto result=b.buffers[slot];
    if(const unsigned ordinal=b.dynamicIndex[slot]) {
        if(ordinal>set.count)return {};
        result.offset+=set.offsets[ordinal-1];
    }
    if(result.range==VK_WHOLE_SIZE) {
        const auto size=lookup(resources.buffers,result.buffer).size;
        if(result.offset>=size)return {};
        result.range=size-result.offset;
    }
    return result;
}
const unsigned char* mappedUniform(const VkDescriptorBufferInfo& info,VkDeviceSize bytes){
    if(!info.buffer || info.range<bytes)return nullptr;
    const auto buf=lookup(resources.buffers,info.buffer);
    const auto map=lookup(resources.maps,buf.memory);
    if(!map.ptr || buf.offset+info.offset<map.offset)return nullptr;
    const auto offset=buf.offset+info.offset-map.offset;
    if(offset>map.size || bytes>map.size-offset)return nullptr;
    return map.ptr+offset;
}
bool getCamera(const VkDescriptorBufferInfo& info,VkExtent2D size,Camera& camera) {
    // idx_uniforms2_cs: r18.zw are distances in centimetres. r75..78
    // contain this draw's projection, including the jitter actually applied.
    // r79..81 are the axes of the camera in the world, r82 its position.
    const auto* mapped=mappedUniform(info,83*16);
    if(!mapped)return false;
    auto value=[&](unsigned row,unsigned col) {
        float result;
        std::memcpy(&result,mapped+row*16+col*4,4);
        return result;
    };
    camera={value(77,0)*size.width*.5f,-value(77,1)*size.height*.5f,
            value(18,2)*.01f,value(18,3)*.01f,2.f*std::atan(1.f/value(76,1)),value(77,2)<0,{},{}};
    for(unsigned axis=0;axis<3;++axis)
        for(unsigned i=0;i<3;++i){
            camera.view[i*4+axis]=value(79+axis,i);
            camera.view[12+axis]-=value(82,i)*value(79+axis,i);
        }
    camera.view[15]=1;
    for(unsigned i=0;i<4;++i){
        for(unsigned k=0;k<4;++k)camera.projection[i*4+k]=value(75+i,k);
        // prepare.comp turns the depth of the game around, so that 0 is near.
        if(camera.reversed)camera.projection[i*4+2]=value(75+i,3)-value(75+i,2);
    }
    camera.projection[8]=camera.projection[9]=0;
    return camera.nearPlane>0 && camera.farPlane>camera.nearPlane && camera.verticalFov>0 && camera.verticalFov<3.14f &&
           std::abs(camera.jitterX)<1.1f && std::abs(camera.jitterY)<1.1f;
}
void resetTemporal() {
    waitForDevice(gpu.device);
    generationResetAt=0;
    gameFrames.forget();
    destroyPresentation();
    destroyTemporal();
    stopIntel();
    recorded={}; newest=0; inputSize={}; proven=false;
}
void resetEffects() {
    if(!swapchain && !effectsKept) return;
    effectsKept=false;
    resetTemporal();
    destroyCortao();
    destroyShadows();
    destroyScene();
}
void releaseSwapchain() {
    waitForDevice(gpu.device);
    releaseSwapchainCopies();
}
void restore(VkCommandBuffer cb,const Command& cmd) {
    const auto& s=cmd.computeSet;
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,cmd.compute);
    vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,s.layout,0,1,&s.set,s.count,s.offsets);
}
// Survival Instinct substitutes an unmapped 64 KiB buffer at the TAA pass.
// Retain the same frame's earlier view binding, never a previous camera/jitter.
void rememberProjection(const BoundSet& s,unsigned slot,uint32_t x,uint32_t y){
    std::lock_guard guard(resources.mutex);
    auto it=resources.sets.find(s.set);
    if(!it)return;
    auto info=buffer(s,*it,slot);
    if(info.range==112*16 && resources.maps.contains(lookup(resources.buffers,info.buffer).memory))
        resources.projection={info,x,y};
}
bool onTaa(VkCommandBuffer cb,Command& cmd,uint32_t x,uint32_t y) {
    TemporalFrame f{};
    {
        std::lock_guard guard(resources.mutex);
        // Consume it here: the previous frame presents on another thread, often
        // between this frame's view pass and TAA, so a present cannot expire it.
        const auto p=std::exchange(resources.projection,{});
        const auto& s=cmd.computeSet;
        auto it=resources.sets.find(s.set);
        if(!it)return false;
        auto& b=*it;
        f.color=image(b,2); f.velocity=image(b,4); f.depth=image(b,5);
        f.directColor=lookup(resources.views,f.color.view).whole;
        auto size=f.color.size;
        if(!size.width || !same(size,f.depth.size) || !same(size,f.velocity.size) || x!=(size.width+7)/8 || y!=(size.height+7)/8 ||
           f.color.format!=VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f.velocity.format!=VK_FORMAT_R16G16B16A16_UINT)return false;
        if(!getCamera(buffer(s,b,0),size,f.camera)){
            if(p.groupsX!=x || p.groupsY!=y || !getCamera(p.constants,size,f.camera))return false;
            if(trace){
                static unsigned recovered;
                if(++recovered==1 || recovered%240==0)
                    std::fprintf(stderr,"[SOTR] Same-frame view projection: %u frames\n",recovered);
            }
        }
    }
    std::unique_lock guard(effects);
    newest=0;
    // Feral records ahead of its presents. Without a free slot wait for one, but release effects
    // meanwhile. If that present depends on this recorder, or the frames never got that far, use the game's own TAA.
    if(gameFrames.full() && (presenter==std::this_thread::get_id() ||
       !framePresented.wait_for(guard,std::chrono::milliseconds(100),[]{return !gameFrames.full();}))){
        for(auto& frame:recorded)frame.done=frameValue();
        gameFrames.forget();
        return false;
    }
    const unsigned mode=fsr.load();
    f.outputSize=surface.imageExtent;
    if(!mode || !swapchain || temporalResetAt || f.color.size.width>f.outputSize.width || f.color.size.height>f.outputSize.height)return false;
    auto& slot=recorded[gameFrames.next()%recorded.size()];
    if(waitFrame(slot.done)!=VK_SUCCESS)return false;
    f.upscaler=mode;
    // Caster draws for this frame may already be recorded against the live scene.
    if(!same(inputSize,f.color.size) || inputUpscaler!=mode){
        if(inputSize.width){
            temporalResetAt=frameValue();
            return false;
        }
        std::fprintf(stderr,"[SOTR] Render size %ux%u -> %ux%u (direct color %d, FSR %u)\n",
                     f.color.size.width,f.color.size.height,f.outputSize.width,f.outputSize.height,f.directColor,mode);
    }
    inputSize=f.color.size;
    inputUpscaler=mode;
    if(madeByXess(madeGenerator) && !generationResetAt)startIntel(gpu,madeGenerator,f.outputSize,f.color.size,displayRefresh());
    f.serial=++serial; f.generator=fg?madeGenerator:NoGenerator;
    const auto output=temporal(gpu,cb,f);
    const bool ready=output.upscaled.image!=VK_NULL_HANDLE;
    slot={output,f.camera,ready,false,frameValue()};
    if(ready)newest=gameFrames.record(cb);
    restore(cb,cmd);
    if(!scaled || serial%600==0) std::fprintf(stderr,"[SOTR] TAA %lu: %ux%u -> %ux%u jitter %.3f %.3f clip %.3f..%.1f fov %.3f reverse %d; FSR %d FG %d\n",serial,inputSize.width,inputSize.height,f.outputSize.width,f.outputSize.height,f.camera.jitterX,f.camera.jitterY,f.camera.nearPlane,f.camera.farPlane,f.camera.verticalFov,f.camera.reversed,ready,output.generating);
    return ready;
}
bool onScale(VkCommandBuffer cb,const Command& cmd,bool native=false) {
    Image target;
    {
        std::shared_lock guard(resources.mutex);
        if(native){
            target.image=lookup(resources.targets,cmd.framebuffer).image;
            target.layout=lookup(resources.layouts,cmd.pass);
            target.size=lookup(resources.images,target.image).size;
            if(target.layout!=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)return false;
        }else{
            auto it=resources.sets.find(cmd.computeSet.set);
            if(!it)return false;
            target=image(*it,2);
            if(target.format!=VK_FORMAT_R8G8B8A8_UNORM || target.layout!=VK_IMAGE_LAYOUT_GENERAL)return false;
        }
    }
    std::lock_guard guard(effects);
    auto& frame=recorded[newest%recorded.size()];
    const auto& output=frame.output;
    if(!newest || !frame.ready || !target.image || !same(target.size,output.upscaled.size))return false;
    // Stand in for the game's own pass: its barriers wait for, and then read
    // from, a compute shader or a render target, never a copy.
    const Use owner=native?colorTarget:computeRead|computeWrite;
    const VkImageMemoryBarrier2 before[]{
        imageBarrier(target.image,target.layout,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,owner,transferWrite),
        imageBarrier(output.upscaled.image,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,computeWrite,transferRead)};
    barrier(cb,{},before);
    const VkImageSubresourceLayers level{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    if(native){
        VkImageBlit blit{};
        blit.srcSubresource=blit.dstSubresource=level;
        blit.srcOffsets[1]=blit.dstOffsets[1]={int(target.size.width),int(target.size.height),1};
        vkCmdBlitImage(cb,output.upscaled.image,before[1].newLayout,target.image,before[0].newLayout,1,&blit,VK_FILTER_NEAREST);
    }else{
        VkImageCopy copy{};
        copy.srcSubresource=copy.dstSubresource=level;
        copy.extent={target.size.width,target.size.height,1};
        vkCmdCopyImage(cb,output.upscaled.image,before[1].newLayout,target.image,before[0].newLayout,1,&copy);
    }
    const VkImageMemoryBarrier2 after[]{
        imageBarrier(target.image,before[0].newLayout,target.layout,transferWrite,owner),
        imageBarrier(output.upscaled.image,before[1].newLayout,VK_IMAGE_LAYOUT_GENERAL,transferRead,computeRead|computeWrite)};
    barrier(cb,{},after);
    if(profileLevel())profileEffect(cb,"companion: upscaled output copy");
    frame.ready=false;frame.displayed=true;proven=true;
    if(++scaled==1 || scaled%600==0)std::fprintf(stderr,"[SOTR] FSR outputs %lu\n",scaled);
    return true;
}
// Both callers hold resources.mutex. Only shadow recordings need an identity.
void shadowRecording(VkCommandBuffer cb,Command& cmd,ShadowFrame& frame){
    if(!gpu.cutouts)return;
    if(!cmd.recording)cmd.recording=++resources.nextRecording;
    frame.recording=cmd.recording;
    frame.commandPool=lookup(resources.commandPools,cb);
}
ShadowFrame getShadow(VkCommandBuffer cb,Command& cmd) {
    const auto& set=cmd.graphics[0];
    auto it=resources.sets.find(set.set);
    auto target=lookup(resources.targets,cmd.framebuffer);
    auto layouts=lookup(resources.sunLayouts,cmd.pass);
    if(!it || !target.mask || !layouts.mask || !layouts.depth)return {};
    const auto& b=*it;
    ShadowFrame f{};
    f.mask={target.image,target.mask,lookup(resources.images,target.image).size,VK_FORMAT_R8_UNORM,layouts.mask};
    f.maskLayer=target.layer;
    f.depth=image(b,2);
    if(!f.depth.view || f.depth.image!=target.depth || !same(f.mask.size,f.depth.size) ||
       !same(f.mask.size,cmd.shadowArea.extent) || cmd.shadowArea.offset.x || cmd.shadowArea.offset.y)return {};
    f.depth.layout=layouts.depth;
    const auto atlas=lookup(resources.views,b.images[5].imageView);
    if(atlas.layer!=0 || atlas.image.format!=VK_FORMAT_D16_UNORM)return {};
    f.atlas=atlas.image.image;
    f.compare=lookup(resources.samplers,b.images[8].sampler);
    if(f.compare!=VK_COMPARE_OP_GREATER && f.compare!=VK_COMPARE_OP_GREATER_OR_EQUAL &&
       f.compare!=VK_COMPARE_OP_LESS && f.compare!=VK_COMPARE_OP_LESS_OR_EQUAL)return {};
    f.constants[0]=buffer(set,b,0);
    f.constants[1]=buffer(set,b,1);
    if(!f.constants[0].buffer || !f.constants[1].buffer ||
       f.constants[0].range<94*16 || f.constants[1].range<12*16)return {};
    // The receiver's c[93].y is the last active cascade, not the RT quality.
    cmd.sunCascades=shadowCascades;
    if(const auto camera=mappedUniform(f.constants[0],94*16)){
        uint32_t last;
        std::memcpy(&last,camera+93*16+4,sizeof(last));
        if(last<shadowCascades)cmd.sunCascades=last+1;
    }
    shadowRecording(cb,cmd,f);
    return f;
}
void onShadow(VkCommandBuffer cb,Command& cmd) {
    std::lock_guard guard(effects);
    if(!rt)return;
    shadows(gpu,cb,cmd.shadowFrame,cmd.sunCascades,cmd.directional);
    // Unlike an intercepted dispatch, a graphics pass may precede all compute binds.
    if(cmd.compute)vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,cmd.compute);
    const auto& s=cmd.computeSet;
    if(s.set)vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,s.layout,0,1,&s.set,s.count,s.offsets);
}
// Set 0 of 5461c27c0fd8a86: each dispatch references one 56-float light.
Lamp readLamp(const ShadowFrame& f,const VkDescriptorBufferInfo& records) {
    float camera[8],light[4],r[32];
    uint32_t index;
    const auto view=mappedUniform(f.constants[0],94*16);
    const auto spot=mappedUniform(f.constants[1],5*16);
    if(!view || !spot)return {};
    std::memcpy(light,spot,sizeof(light));
    std::memcpy(&index,&light[3],sizeof(index));
    if(index>=records.range/224)return {};
    const auto record=mappedUniform(records,(index+1)*224ull);
    if(!record)return {};
    std::memcpy(camera,view+59*16,16);
    std::memcpy(r,record+index*224ull,sizeof(r));
    Lamp lamp{{r[0],r[1],r[2]},r[8],{r[4],r[5],r[6]},0,{r[12],r[13],r[14]},1};
    // As in local_trace.comp: how wide the light's disk looks from a receiver.
    const float u[]{r[20],r[24],r[28]},w[]{r[23],r[27],r[31]};
    const float cross[]{r[5]*u[2]-r[6]*u[1],r[6]*u[0]-r[4]*u[2],r[4]*u[1]-r[5]*u[0]};
    const float width=std::sqrt(cross[0]*cross[0]+cross[1]*cross[1]+cross[2]*cross[2]);
    if(width>1e-8f)lamp.slope=std::abs(light[1]*camera[2]*(w[0]*r[4]+w[1]*r[5]+w[2]*r[6]))/width;
    if(!(lamp.slope<0.1f))lamp.slope=0;
    lamp.slope*=1.01f;
    for(const float value:{lamp.position[0],lamp.position[1],lamp.position[2],lamp.range,lamp.slope,lamp.cone[0],lamp.cone[1],lamp.cone[2]})
        if(!std::isfinite(value))return {};
    return lamp;
}
void onSpot(VkCommandBuffer cb,Command& cmd,uint32_t x,uint32_t y) {
    // Sunlight and local lights have independent masks. A valid sun atlas
    // can be entirely occluded indoors while spotlights illuminate the room.
    const uint64_t frame=casterFrame();
    ShadowFrame f{};
    VkDescriptorBufferInfo records{};
    {
        std::lock_guard guard(resources.mutex);
        const auto& set=cmd.computeSet;
        auto it=resources.sets.find(set.set);
        if(!it)return;
        const auto& b=*it;
        f.depth=image(b,2);
        f.mask=image(b,6);
        if(!f.depth.view || !f.mask.view || !same(f.depth.size,f.mask.size) ||
           f.mask.format!=VK_FORMAT_R8_UNORM || f.mask.layout!=VK_IMAGE_LAYOUT_GENERAL ||
           (f.mask.size.width+7)/8!=x || (f.mask.size.height+7)/8!=y)return;
        f.constants[0]=buffer(set,b,0);
        f.constants[1]=buffer(set,b,1);
        records=buffer(set,b,4);
        f.lamp=readLamp(f,records);
        if(!f.constants[0].buffer || !f.constants[1].buffer || !records.buffer ||
           f.constants[0].range<83*16 || f.constants[1].range<5*16)return;
        shadowRecording(cb,cmd,f);
    }
    std::lock_guard guard(effects);
    if(buildReceivers(gpu,cb,frame,f))localShadows(gpu,cb,f,records);
    restore(cb,cmd);
}
// The game's pass has just read the stencil that tells moving things apart. Keep that for the lamps.
void onMotion(VkCommandBuffer cb,const Command& cmd) {
    Image stencil;
    {
        std::shared_lock guard(resources.mutex);
        const auto it=resources.sets.find(cmd.computeSet.set);
        if(!it)return;
        stencil=image(*it,2);
    }
    if(stencil.format!=VK_FORMAT_D32_SFLOAT_S8_UINT)return;
    std::lock_guard guard(effects);
    if(swapchain && !resetAt && markMoving(gpu,cb,stencil))restore(cb,cmd);
}
// Replace only the visibility writer. The game filters the R16F result,
// reprojects it with motion vectors and applies it to indirect lighting.
bool onCortao(VkCommandBuffer cb,const Command& cmd,uint32_t x,uint32_t y) {
    Image depth,normals,mask;
    VkDescriptorBufferInfo camera;
    {
        std::shared_lock guard(resources.mutex);
        const auto& set=cmd.computeSet;
        auto it=resources.sets.find(set.set);
        if(!it)return false;
        const auto& b=*it;
        camera=buffer(set,b,1);
        depth=image(b,2);
        normals=image(b,3);
        mask=image(b,4);
    }
    if(x!=(mask.size.width+7)/8 || y!=(mask.size.height+7)/8)return false;
    std::lock_guard guard(effects);
    if(!swapchain || resetAt || !cortao(gpu,cb,depth,normals,mask,camera))return false;
    restore(cb,cmd);
    return true;
}
// The game moves this image to a readable layout right after the pass that completes it.
void rememberMotion(const BoundSet& s) {
    std::lock_guard guard(resources.mutex);
    const auto it=resources.sets.find(s.set);
    resources.motion={};
    if(!it)return;
    const auto target=image(*it,4);
    if(target.format!=VK_FORMAT_R16G16B16A16_UINT)return;
    auto& view=resources.motionViews[target.image];
    if(!view) {
        VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        info.image=target.image;
        info.viewType=VK_IMAGE_VIEW_TYPE_2D;
        info.format=target.format;
        info.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        if(vkCreateImageView(gpu.device,&info,nullptr,&view)!=VK_SUCCESS)view={};
    }
    resources.motion=view;
}
bool onApply(VkCommandBuffer cb,const Command& cmd,uint32_t x,uint32_t y) {
    ApplyFrame frame{cmd.cs,{},{},{},x,y};
    {
        std::shared_lock guard(resources.mutex);
        const auto it=resources.sets.find(cmd.computeSet.set);
        if(!it)return false;
        frame.size=image(*it,4).size;
        frame.motion=resources.motion;
        frame.camera=buffer(cmd.computeSet,*it,1);
    }
    if(!frame.size.width || x!=(frame.size.width+7)/8 || y!=(frame.size.height+7)/8 || !frame.camera.buffer || frame.camera.range<83*16)return false;
    std::lock_guard guard(effects);
    if(!swapchain || resetAt || !applyTracedLight(gpu,cb,frame))return false;
    restore(cb,cmd);
    return true;
}
void cmdDispatch(VkCommandBuffer cb,uint32_t x,uint32_t y,uint32_t z){
    if(z==1){
        auto& cmd=commandFor(cb);
        if(cmd.cs==btao && selected(Cortao) && onCortao(cb,cmd,x,y))return;
        // The game's CAS pass has one write-only output and no side effects.
        // Never shade the whole display just to overwrite it with FSR.
        if(cmd.cs==scale && (fsr || replaced) && cmd.computeSet.set && onScale(cb,cmd))return;
        if(cmd.cs==taa){
            const bool before=proven.exchange(false);
            replaced=fsr && cmd.computeSet.set && onTaa(cb,cmd,x,y) && before;
            if(replaced)return;
        }
        const bool applied=tracedLight && (cmd.cs==applyPass || cmd.cs==flaggedApplyPass) && cmd.computeSet.set && !abOff() && onApply(cb,cmd,x,y);
        if(!applied) {
            vkCmdDispatch(cb,x,y,z);
            if(profileLevel())profileDispatch(cb,x,y,z);
        }
        if(cmd.cs==depthPass && tracedLight)rememberMotion(cmd.computeSet);
        if(cmd.cs==depthPass && rt && cmd.computeSet.set)onMotion(cb,cmd);
        if((cmd.cs==viewPass || cmd.cs==depthPass) && fsr)
            rememberProjection(cmd.computeSet,cmd.cs==viewPass?1:0,x,y);
        else if(cmd.cs==spot && rt && cmd.computeSet.set)onSpot(cb,cmd,x,y);
    }else {
        vkCmdDispatch(cb,x,y,z);
        if(profileLevel())profileDispatch(cb,x,y,z);
    }
}
void cmdDispatchIndirect(VkCommandBuffer cb,VkBuffer buffer,VkDeviceSize offset){
    vkCmdDispatchIndirect(cb,buffer,offset);
    if(profileLevel())profileDispatch(cb,0,0,0);
}
// Diagnostics only. Sizes are estimates: four bytes per texel.
uint64_t regionBytes(uint32_t count,const VkImageCopy* r){
    uint64_t n=0;
    for(uint32_t i=0;i<count;++i)n+=4ull*r[i].extent.width*r[i].extent.height*r[i].extent.depth*r[i].dstSubresource.layerCount;
    return n;
}
uint64_t regionBytes(uint32_t count,const VkBufferImageCopy* r){
    uint64_t n=0;
    for(uint32_t i=0;i<count;++i)n+=4ull*r[i].imageExtent.width*r[i].imageExtent.height*r[i].imageExtent.depth*r[i].imageSubresource.layerCount;
    return n;
}
void cmdCopyImage(VkCommandBuffer cb,VkImage src,VkImageLayout from,VkImage dst,VkImageLayout to,uint32_t count,const VkImageCopy* regions){
    vkCmdCopyImage(cb,src,from,dst,to,count,regions);
    if(profileLevel())profileTransfer(cb,"copy image",regionBytes(count,regions));
}
void cmdCopyBuffer(VkCommandBuffer cb,VkBuffer src,VkBuffer dst,uint32_t count,const VkBufferCopy* regions){
    vkCmdCopyBuffer(cb,src,dst,count,regions);
    if(lightAvailable)for(uint32_t i=0;i<count;++i)forgetMeshes(dst,regions[i].dstOffset,regions[i].size);
    if(!profileLevel())return;
    uint64_t n=0;
    for(uint32_t i=0;i<count;++i)n+=regions[i].size;
    profileTransfer(cb,"copy buffer",n);
}
void cmdCopyBufferToImage(VkCommandBuffer cb,VkBuffer src,VkImage dst,VkImageLayout to,uint32_t count,const VkBufferImageCopy* regions){
    vkCmdCopyBufferToImage(cb,src,dst,to,count,regions);
    if(profileLevel())profileTransfer(cb,"upload image",regionBytes(count,regions));
}
void cmdBlitImage(VkCommandBuffer cb,VkImage src,VkImageLayout from,VkImage dst,VkImageLayout to,uint32_t count,const VkImageBlit* regions,VkFilter filter){
    vkCmdBlitImage(cb,src,from,dst,to,count,regions,filter);
    if(profileLevel())profileTransfer(cb,"blit image",0);
}
void cmdPipelineBarrier(VkCommandBuffer cb,VkPipelineStageFlags src,VkPipelineStageFlags dst,VkDependencyFlags flags,uint32_t n,const VkMemoryBarrier* memory,
                        uint32_t buffers,const VkBufferMemoryBarrier* bufferList,uint32_t images,const VkImageMemoryBarrier* imageList){
    vkCmdPipelineBarrier(cb,src,dst,flags,n,memory,buffers,bufferList,images,imageList);
    if(profileLevel())profileBarrier(cb,images,imageList);
}
void cmdBeginQuery(VkCommandBuffer cb,VkQueryPool pool,uint32_t index,VkQueryControlFlags flags){
    auto& cmd=commandFor(cb);
    cmd.stream.end(cb);
    ++cmd.activeQueries;
    vkCmdBeginQuery(cb,pool,index,flags);
}
void cmdEndQuery(VkCommandBuffer cb,VkQueryPool pool,uint32_t index){
    vkCmdEndQuery(cb,pool,index);
    --commandFor(cb).activeQueries;
}
// The game's constants live in video memory, mapped uncached. An ordinary load
// is a round trip over the bus for every 16 bytes; a streaming load fetches the
// whole 64-byte line at once.
__attribute__((target("sse4.1"))) void streamRows(__m128i* out,const unsigned char* mapped,size_t rows){
    auto in=reinterpret_cast<__m128i*>(const_cast<unsigned char*>(mapped));
    for(size_t i=0;i<rows;++i)_mm_storeu_si128(out+i,_mm_stream_load_si128(in+i));
}
void readRows(void* out,const unsigned char* mapped,size_t rows){
    static const bool streaming=__builtin_cpu_supports("sse4.1");
    if(streaming && !(reinterpret_cast<uintptr_t>(mapped)%16))streamRows(static_cast<__m128i*>(out),mapped,rows);
    else std::memcpy(out,mapped,rows*16);
}
// The cutout programs use set 1, with tightly packed vec4 rows in UBOs 0 and 2.
// Copy only the current draw's constants while its descriptor mapping is live.
bool readCutout(const BoundSet& set,const Bindings& b,CasterMaterial material,uint32_t instances,Cutout& out){
    using M=CasterMaterial;
    const bool dual=material==M::MaskedAlpha || material==M::Layered ||
                    material==M::LayeredDetail || material==M::LayeredTerrain;
    const bool fade=material==M::Fade || material==M::FadeScaledAlpha || dual;
    const bool instanced=material==M::InstanceAlpha || material==M::FadeAlpha;
    // The game puts at most 255 instances into a draw.
    const size_t objectRows=fade || instanced?instances+3ull:3;
    thread_local unsigned char object[16*258];
    const auto mapped=mappedUniform(buffer(set,b,0),objectRows*16);
    if(!mapped || objectRows*16>sizeof(object))return false;
    readRows(object,mapped,objectRows);
    auto value=[](const unsigned char* p,unsigned row,unsigned component){
        float x;
        std::memcpy(&x,p+row*16+component*4,sizeof(x));
        return x;
    };
    // The first image in a fading LOD pair is screen-space noise, not a
    // material texture. Select the dominant LOD at the median dither value;
    // projecting the noise onto a ray would crawl as the atlas moves.
    const float cutoff=material==M::FadeAlpha?0.53f:value(object,2,0);
    if(textured(material) && (!(cutoff>0) || !std::isfinite(cutoff) || (!instanced && cutoff>1)))return false;
    out.material=instanced?M::InstanceAlpha:material;
    out.cutoff=cutoff;
    if(fade || instanced) {
        for(uint32_t i=0;i<instances;++i) {
            // Mapped uniforms are uncached: every separate load is a bus read.
            float row[4];
            std::memcpy(row,object+(i+3)*16,sizeof(row));
            const bool hidden=fade && (0.5f*row[1]+row[2])*row[3]<0;
            const float opacity=instanced?row[0]:1.0f;
            if(!std::isfinite(opacity))return false;
            float threshold=-1;
            if(!hidden && opacity>0) {
                if(material==M::FadeAlpha && row[3]<0)return false;
                // The shader tests sampled alpha * instance opacity against cutoff.
                // Thresholds above one must stay above one, not cast a solid leaf.
                threshold=material==M::Fade?1.0f:cutoff/opacity;
                if(!std::isfinite(threshold) || !(threshold>0))return false;
            }
            if(!i)out.cutoff=threshold;
            if(threshold!=out.cutoff && !out.instanceCount) {
                if(instances>maxDraws || !textured(material))return false;
                out.instanceCount=instances;
                std::fill_n(out.cutoffs,i,out.cutoff);
            }
            if(out.instanceCount)out.cutoffs[i]=threshold;
        }
        if(!out.instanceCount && out.cutoff<0) {
            out.visible=false;
            return true;
        }
    }
    if(material==M::Fade)return cutoff<=1;
    if(material==M::FadeScaledAlpha)out.material=M::ScaledAlpha;
    // Material UV transforms are device-local, not necessarily mapped.
    out.constants=buffer(set,b,2);
    const unsigned rows=material==M::LayeredDetail?13:material==M::LayeredTerrain?21:dual?4:3;
    if(!out.constants.buffer || out.constants.range<rows*16)return false;
    const unsigned sampler=dual?6:material==M::InstanceAlpha?4:5;
    auto bind=[&](VkDescriptorImageInfo& image,unsigned slot) {
        image=b.images[slot];
        image.sampler=b.images[sampler].sampler;
        return image.imageView && image.sampler &&
               (image.imageLayout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                image.imageLayout==VK_IMAGE_LAYOUT_GENERAL);
    };
    if(dual)return bind(out.image,5) && bind(out.mask,material==M::Layered?3:4);
    return bind(out.image,fade || material==M::FadeAlpha?4:3);
}
bool getCutout(const BoundSet& set,CasterMaterial material,uint32_t instances,Cutout& out){
    std::shared_lock guard(resources.mutex);
    const auto it=resources.sets.find(set.set);
    if(!it || it->dynamicCount!=set.count)return false;
    const auto& b=*it;
    if(material!=CasterMaterial::Unknown && readCutout(set,b,material,instances,out))return true;
    if(!textured(material))return false;
    // The rays read neither, but every material needs a valid texture and constants.
    static_cast<CutoutMaterial&>(out)={{},{},buffer(set,b,0),1,CasterMaterial::Unknown};
    out.visible=true;
    out.instanceCount=0;
    for(unsigned slot=3;slot<8;++slot) {
        const auto& in=b.images[slot];
        if(!out.image.imageView && in.imageView && (in.imageLayout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
           in.imageLayout==VK_IMAGE_LAYOUT_GENERAL)) {
            out.image.imageView=in.imageView;
            out.image.imageLayout=in.imageLayout;
        }
        if(!out.image.sampler)out.image.sampler=in.sampler;
    }
    return out.image.imageView && out.image.sampler && out.constants.buffer && out.constants.range>=16;
}
template<class Draw>
void captureDraw(VkCommandBuffer cb,uint32_t count,uint32_t instances,uint32_t firstInstance,bool indexed,Draw draw){
    auto& cmd=commandFor(cb);
    if(!cmd.casting || !count || !instances)return draw();
    if(!cmd.caster.pipeline && !cmd.activeQueries) {
        cmd.caster=casterPipeline(cmd.graphicsPipe);
        // This variant preserves rasterization and alpha testing even when
        // feedback is inactive. Leave it bound for the whole draw batch.
        if(cmd.caster.pipeline)vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,cmd.caster.pipeline);
    }
    const auto material=cmd.caster.material;
    const uint64_t triangles=cmd.caster.strip?count-std::min(count,2u):count/3;
    Cutout cutout;
    bool captured=false;
    if(cmd.activeQueries || !cmd.caster.pipeline ||
       (material!=CasterMaterial::Opaque && (!gpu.cutouts || !getCutout(cmd.graphics[1],material,instances,cutout)))) {
        cmd.stream.end(cb);
        skipCaster(cb);
    } else if(!cutout.visible) {
        // The alternate LOD owns this draw. Keep its original raster pass.
        cmd.stream.end(cb);
    } else {
        captured=beginStream(cb,cmd.stream,cmd.caster,triangles,instances,firstInstance,
                             textured(material)?&cutout:nullptr,indexed && cmd.caster.restart);
        if(!captured)cmd.stream.end(cb);
    }
    // Push constants outlive a draw. Never repeat the previous one's range.
    if(!captured && cmd.caster.direct)cmd.caster.push(cb,{});
    draw();
    if(cmd.stream.counter)cmd.stream.end(cb);
}
// Indirect draws don't have a CPU-visible post-assembly vertex count.
template<auto& fn,typename... Args>
void indirectDraw(VkCommandBuffer cb,Args... args) {
    auto& cmd=commandFor(cb);
    if(cmd.casting) {
        cmd.stream.end(cb);
        if(cmd.caster.direct)cmd.caster.push(cb,{});
        skipCaster(cb);
    }
    fn(cb,args...);
    if(profileLevel())profileIndirectDraw(cb);
}
void cmdBindIndexBuffer(VkCommandBuffer cb,VkBuffer buffer,VkDeviceSize offset,VkIndexType type){
    auto& cmd=commandFor(cb);
    cmd.indexBuffer=buffer;
    cmd.indexOffset=offset;
    cmd.indexType=type;
    vkCmdBindIndexBuffer(cb,buffer,offset,type);
}
// The game's vertex shaders pull their streams with the strides from here.
void cmdPushConstants(VkCommandBuffer cb,VkPipelineLayout layout,VkShaderStageFlags stages,uint32_t offset,uint32_t size,const void* data){
    if((stages&VK_SHADER_STAGE_VERTEX_BIT) && !offset && size>=sizeof(uint32_t))std::memcpy(&commandFor(cb).vertexStride,data,sizeof(uint32_t));
    vkCmdPushConstants(cb,layout,stages,offset,size,data);
}
// Remember a rigid mesh that the camera sees. Set 0 starts with the matrices, another one with the positions.
void noteDraw(const Command& cmd,uint32_t count,uint32_t instances,uint32_t first,int32_t base){
    if(!cmd.indexBuffer || (cmd.indexType!=VK_INDEX_TYPE_UINT16 && cmd.indexType!=VK_INDEX_TYPE_UINT32))return;
    const auto constants=resources.sets.find(cmd.graphics[0].set),streams=resources.sets.find(cmd.graphics[cmd.mesh&7].set);
    if(!constants || !streams || constants->dynamicCount!=cmd.graphics[0].count)return;
    auto matrices=constants->buffers[0];
    const auto& vertices=streams->buffers[0];
    if(const auto ordinal=constants->dynamicIndex[0])matrices.offset+=cmd.graphics[0].offsets[ordinal-1];
    // Rows 0-3 hold the camera, 8 and on two matrices per instance.
    if(!matrices.buffer || !vertices.buffer || matrices.range==VK_WHOLE_SIZE || vertices.range==VK_WHOLE_SIZE ||
       matrices.range<16*(8+8ull*instances))return;
    const bool wide=cmd.indexType==VK_INDEX_TYPE_UINT32;
    noteMesh(gpu,{cmd.indexBuffer,vertices.buffer,matrices.buffer,cmd.indexOffset+first*(wide?4ull:2ull),vertices.offset,vertices.range,
                  matrices.offset,count,instances,cmd.vertexStride*4,base,wide,bool(cmd.mesh&8),(cmd.mesh&7)==4});
}
void cmdDrawIndexed(VkCommandBuffer cb,uint32_t count,uint32_t instances,uint32_t first,int32_t offset,uint32_t base){
    captureDraw(cb,count,instances,base,true,[&]{vkCmdDrawIndexed(cb,count,instances,first,offset,base);});
    if(profileLevel())profileDraw(cb,count,instances);
    if(const auto& cmd=commandFor(cb);cmd.mesh)noteDraw(cmd,count,instances,first,offset);
}
void cmdDraw(VkCommandBuffer cb,uint32_t vertices,uint32_t instances,uint32_t first,uint32_t base){
    // Without a new TAA result the resolve would put an old image into the scene.
    if(replaced && active && vertices==3 && commandFor(cb).ps==resolve){
        commandFor(cb).nativeResolve=true;
        return;
    }
    captureDraw(cb,vertices,instances,base,false,[&]{vkCmdDraw(cb,vertices,instances,first,base);});
    if(profileLevel())profileDraw(cb,vertices,instances);
    if(!active || (vertices!=3 && vertices!=4))return;
    auto& cmd=commandFor(cb);
    if(fsr && cmd.ps==resolve) cmd.nativeResolve=true;
    else if(rt && cmd.ps==sun){
        std::lock_guard guard(resources.mutex);
        cmd.directional=getShadow(cb,cmd);
    }else if(fg && (cmd.ps==composite || cmd.ps==layeredComposite)){
        std::shared_lock guard(resources.mutex);
        auto& s=cmd.graphics[1];
        auto it=resources.sets.find(s.set);
        if(!it)return;
        cmd.hud=image(*it,2);cmd.lut=image(*it,3);
        cmd.sceneOverlay=cmd.ps==layeredComposite ? image(*it,4) : Image{};
        cmd.constants=buffer(s,*it,0);
    }else if(trace && fg && cmd.ps && cmd.ps!=sun && cmd.ps!=resolve){
        std::lock_guard guard(resources.mutex);
        const auto it=resources.sets.find(cmd.graphics[1].set);
        if(it && image(*it,3).format==VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&
           resources.reported.insert(cmd.ps).second)
            std::fprintf(stderr,"[SOTR] Unmatched fullscreen LUT candidate %016lx\n",cmd.ps);
    }
}
void cmdEndRenderPass(VkCommandBuffer cb){
    auto& cmd=commandFor(cb);
    cmd.stream.end(cb);
    cmd.geometry=false;
    cmd.mesh=0;
    vkCmdEndRenderPass(cb);
    if(profileLevel())profileRenderEnd(cb);
    if(cmd.casting){
        if(cmd.caster.pipeline) {
            vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,cmd.graphicsPipe);
            cmd.caster={};
        }
        endCasters(cb);
        cmd.casting=false;
    }
    if(cmd.directional.mask.view){
        onShadow(cb,cmd);
        cmd.directional={};
    }
    if(cmd.nativeResolve){onScale(cb,cmd,true);cmd.nativeResolve=false;}
    if(!fg)return;
    if(!cmd.hud.view || !cmd.lut.view || !cmd.constants.buffer)return;
    float gamma=1;
    if(std::shared_lock guard(resources.mutex);const auto* display=mappedUniform(cmd.constants,32))std::memcpy(&gamma,display,sizeof(gamma));
    std::lock_guard guard(effects);
    const auto& frame=recorded[newest%recorded.size()];
    if(newest && frame.displayed && frame.output.generating)
        recordGeneration(gpu,presentFamily,newest,cb,{cmd.hud,cmd.lut,cmd.sceneOverlay,cmd.constants.buffer,cmd.constants.offset,gamma},
                         frame.output,frame.camera,surface.imageFormat);
    cmd.hud={};
}

VkResult allocateCommandBuffers(VkDevice d,const VkCommandBufferAllocateInfo* info,VkCommandBuffer* out){
    auto result=vkAllocateCommandBuffers(d,info,out);
    if(result==VK_SUCCESS && gpu.cutouts && d==gpu.device){
        std::lock_guard guard(resources.mutex);
        for(uint32_t i=0;i<info->commandBufferCount;++i)resources.commandPools[out[i]]=info->commandPool;
    }
    return result;
}
void freeCommandBuffers(VkDevice d,VkCommandPool pool,uint32_t count,const VkCommandBuffer* buffers){
    if(count && gpu.cutouts && d==gpu.device){
        releaseShadowTextures(pool,count,buffers);
        std::lock_guard guard(resources.mutex);
        for(uint32_t i=0;i<count;++i)resources.commandPools.erase(buffers[i]);
    }
    vkFreeCommandBuffers(d,pool,count,buffers);
}
void destroyCommandPool(VkDevice d,VkCommandPool pool,const VkAllocationCallbacks* a){
    if(pool && gpu.cutouts && d==gpu.device){
        releaseShadowTextures(pool,0,nullptr);
        std::lock_guard guard(resources.mutex);
        std::erase_if(resources.commandPools,[pool](const auto& entry){return entry.second==pool;});
    }
    vkDestroyCommandPool(d,pool,a);
}
VkResult beginCommandBuffer(VkCommandBuffer cb,const VkCommandBufferBeginInfo* info){
    commandFor(cb)={};
    const auto result=vkBeginCommandBuffer(cb,info);
    if(profileLevel() && result==VK_SUCCESS)profileBegin(cb,*info);
    return result;
}
VkResult endCommandBuffer(VkCommandBuffer cb){
    commands.erase(cb);
    if(lastCommand.cb==cb)lastCommand={};
    if(profileLevel())profileEnd(cb);
    return vkEndCommandBuffer(cb);
}
void cmdBeginRenderPass(VkCommandBuffer cb,const VkRenderPassBeginInfo* info,VkSubpassContents contents){
    auto& cmd=commandFor(cb);
    cmd.framebuffer=info->framebuffer;
    cmd.pass=info->renderPass;
    cmd.shadowArea={};
    if(rt){
        cmd.shadowFrame=casterFrame();
        Targets target;
        bool clear;
        {
            std::shared_lock guard(resources.mutex);
            target=lookup(resources.targets,info->framebuffer);
            clear=target.sunDepth && resources.atlasClears.contains(info->renderPass);
        }
        if(target.sunDepth)cmd.casting=beginCasters(gpu,cb,target.image,target.layer,clear,contents);
        if(target.mask && contents==VK_SUBPASS_CONTENTS_INLINE)cmd.shadowArea=info->renderArea;
    }
    if(tracedLight){
        std::shared_lock guard(resources.mutex);
        cmd.geometry=resources.geometryPasses.contains(info->renderPass);
    }
    if(profileLevel())profileRenderBegin(cb,info->framebuffer);
    vkCmdBeginRenderPass(cb,info,contents);
}
// Most pipeline binds are unrelated to a full-screen pass. Cache hits and
// misses per worker; invalidate when a matched pipeline is added or retired.
std::atomic<uint64_t> pipelineVersion{1};
uint64_t shaderFor(VkPipeline pipeline) {
    thread_local Recent<VkPipeline,uint64_t,10> recent;
    return recent.find(pipeline,pipelineVersion.load(std::memory_order_acquire),[&] {
        std::shared_lock guard(resources.mutex);
        return lookup(resources.pipelines,pipeline);
    });
}
// The set with the positions if it draws rigid meshes of the level, plus 8 if they can have holes. Otherwise 0.
uint8_t meshKind(VkPipeline pipeline) {
    thread_local Recent<VkPipeline,uint8_t,12> recent;
    return recent.find(pipeline,pipelineVersion.load(std::memory_order_acquire),[&] {
        std::shared_lock guard(resources.mutex);
        return lookup(resources.meshes,pipeline);
    });
}
void cmdBindPipeline(VkCommandBuffer cb,VkPipelineBindPoint point,VkPipeline pipeline){
    auto& cmd=commandFor(cb);
    if(point==VK_PIPELINE_BIND_POINT_COMPUTE){
        cmd.cs=shaderFor(pipeline);cmd.compute=pipeline;
    }else if(point==VK_PIPELINE_BIND_POINT_GRAPHICS){
        cmd.stream.end(cb);
        cmd.caster={};
        cmd.graphicsPipe=pipeline;
        cmd.ps=cmd.casting?0:shaderFor(pipeline);
        cmd.mesh=cmd.geometry?meshKind(pipeline):0;
    }
    vkCmdBindPipeline(cb,point,pipeline);
    if(profileLevel())profileBind(cb,point,pipeline);
}
void cmdBindDescriptorSets(VkCommandBuffer cb,VkPipelineBindPoint point,VkPipelineLayout layout,
                           uint32_t first,uint32_t count,const VkDescriptorSet* sets,
                           uint32_t dynamicCount,const uint32_t* offsets){
    vkCmdBindDescriptorSets(cb,point,layout,first,count,sets,dynamicCount,offsets);
    if(profileLevel())profileCount(cb,Counter::DescriptorBinds,count);
    if(first>=5 || !count)return;
    auto& cmd=commandFor(cb);
    bool compute=point==VK_PIPELINE_BIND_POINT_COMPUTE;
    if(compute && first!=0)return;
    // The sole set always consumes all offsets, without a metadata lookup.
    unsigned index=0;
    for(unsigned j=0;j<count && first+j<(compute?1u:5u);j++){
        auto& dst=compute?cmd.computeSet:cmd.graphics[first+j];
        unsigned n=dynamicCount-index;
        if(n && j+1!=count){
            auto it=resources.sets.find(sets[j]);
            n=it?it->dynamicCount:0u;
        }
        if(n>dynamicCount-index || n>std::size(dst.offsets)){dst={};return;}
        dst.set=sets[j];dst.layout=layout;dst.count=n;
        if(n)std::copy_n(offsets+index,n,dst.offsets);
        index+=n;
    }
}
VkResult createDescriptorUpdateTemplate(VkDevice device,const VkDescriptorUpdateTemplateCreateInfo* info,
                                        const VkAllocationCallbacks* alloc,VkDescriptorUpdateTemplate* out){
    auto result=vkCreateDescriptorUpdateTemplate(device,info,alloc,out);
    if(result==VK_SUCCESS){
        Template t;
        for(unsigned k=0;k<info->descriptorUpdateEntryCount;k++){
            auto e=info->pDescriptorUpdateEntries[k];
            if(e.descriptorType==VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
               e.descriptorType==VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
                t.dynamicCount+=e.descriptorCount;
                // Dynamic offsets are packed by binding, not template order.
                if(e.dstBinding<t.dynamicIndex.size())t.dynamicIndex[e.dstBinding]+=e.descriptorCount;
            }
            if(e.dstBinding<11 && e.descriptorCount && !e.dstArrayElement)t.fields.push_back(e);
        }
        std::lock_guard guard(resources.mutex);
        unsigned index=1;
        for(auto& count:t.dynamicIndex)if(count) {
            const unsigned n=count;
            count=index;
            index+=n;
        }
        resources.templates[*out]=std::move(t);
    }
    return result;
}
// Entries keep their address until the template is destroyed.
std::atomic<uint64_t> templateVersion{1};
const Template* templateFor(VkDescriptorUpdateTemplate handle) {
    thread_local Recent<VkDescriptorUpdateTemplate,const Template*,10> recent;
    return recent.find(handle,templateVersion.load(std::memory_order_acquire),[&]() -> const Template* {
        std::shared_lock guard(resources.mutex);
        const auto it=resources.templates.find(handle);
        return it==resources.templates.end()?nullptr:&it->second;
    });
}
void updateDescriptorSetWithTemplate(VkDevice d,VkDescriptorSet set,VkDescriptorUpdateTemplate t,const void* src){
    vkUpdateDescriptorSetWithTemplate(d,set,t,src);
    if(profileLevel())profileCount(Counter::DescriptorUpdates);
    const auto* layout=templateFor(t);
    const auto record=layout?resources.sets.update(set):nullptr;
    if(!record)return;
    auto& b=*record;
    b.dynamicCount=layout->dynamicCount;
    b.dynamicIndex=layout->dynamicIndex;
    for(const auto& e:layout->fields){
        auto data=static_cast<const unsigned char*>(src)+e.offset;
        if(e.descriptorType<=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
            std::memcpy(&b.images[e.dstBinding],data,sizeof(VkDescriptorImageInfo));
        else if(e.dstBinding<std::size(b.buffers) && e.descriptorType>=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
                e.descriptorType<=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
            std::memcpy(&b.buffers[e.dstBinding],data,sizeof(VkDescriptorBufferInfo));
    }
}
VkResult allocateDescriptorSets(VkDevice d,const VkDescriptorSetAllocateInfo* i,VkDescriptorSet* out){
    auto r=vkAllocateDescriptorSets(d,i,out);
    if(!r)resources.sets.allocate(i->descriptorPool,i->descriptorSetCount,out);
    return r;
}
void destroyDescriptorPool(VkDevice d,VkDescriptorPool pool,const VkAllocationCallbacks* a){
    resources.sets.destroy(pool);vkDestroyDescriptorPool(d,pool,a);
}
VkResult resetDescriptorPool(VkDevice d,VkDescriptorPool pool,VkDescriptorPoolResetFlags flags){
    resources.sets.reset(pool);return vkResetDescriptorPool(d,pool,flags);
}
VkResult createImage(VkDevice d,const VkImageCreateInfo* i,const VkAllocationCallbacks* a,VkImage* out){
    auto r=vkCreateImage(d,i,a,out);
    if(!r){
        std::lock_guard guard(resources.mutex);
        resources.images[*out]={{i->extent.width,i->extent.height},i->mipLevels==1 && i->arrayLayers==1};
        if(rtAvailable && i->imageType==VK_IMAGE_TYPE_2D && i->samples==VK_SAMPLE_COUNT_1_BIT &&
           ((i->arrayLayers==7 && i->format==VK_FORMAT_D16_UNORM) ||
            (i->format==VK_FORMAT_R8_UNORM && (i->usage&VK_IMAGE_USAGE_STORAGE_BIT) &&
             (i->usage&VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))))resources.shadowImages[*out]=i->format;
    }
    return r;
}
VkResult createImageView(VkDevice d,const VkImageViewCreateInfo* i,const VkAllocationCallbacks* a,VkImageView* out){
    auto r=vkCreateImageView(d,i,a,out);
    if(!r){
        std::lock_guard guard(resources.mutex);
        auto imageInfo=lookup(resources.images,i->image);
        auto range=i->subresourceRange;
        auto format=lookup(resources.shadowImages,i->image);
        bool single=range.layerCount==1 && !range.baseMipLevel && format==i->format;
        resources.views[*out]={{i->image,*out,imageInfo.size,i->format},range.baseArrayLayer,
                               single && format==VK_FORMAT_D16_UNORM,single && format==VK_FORMAT_R8_UNORM,
                               imageInfo.single && i->viewType==VK_IMAGE_VIEW_TYPE_2D};
    }
    return r;
}
VkResult createRenderPass(VkDevice d,const VkRenderPassCreateInfo* i,const VkAllocationCallbacks* a,VkRenderPass* out){
    auto r=vkCreateRenderPass(d,i,a,out);
    if(!r && i->attachmentCount==1 && i->pAttachments[0].format==VK_FORMAT_B10G11R11_UFLOAT_PACK32){
        std::lock_guard guard(resources.mutex);
        resources.layouts[*out]=i->pAttachments[0].finalLayout;
    }else if(!r && rtAvailable && i->attachmentCount==1 && i->pAttachments[0].format==VK_FORMAT_D16_UNORM &&
             i->pAttachments[0].loadOp==VK_ATTACHMENT_LOAD_OP_CLEAR){
        std::lock_guard guard(resources.mutex);
        resources.atlasClears.insert(*out);
    }else if(!r && rtAvailable && i->attachmentCount==2 && i->subpassCount==1){
        const auto& color=i->pAttachments[0];
        const auto& depth=i->pAttachments[1];
        const auto& sub=i->pSubpasses[0];
        if(color.format==VK_FORMAT_R8_UNORM && color.storeOp==VK_ATTACHMENT_STORE_OP_STORE &&
           (depth.format==VK_FORMAT_D32_SFLOAT_S8_UINT || depth.format==VK_FORMAT_D32_SFLOAT) &&
           depth.storeOp==VK_ATTACHMENT_STORE_OP_STORE && sub.colorAttachmentCount==1 &&
           sub.pColorAttachments[0].attachment==0 && sub.pDepthStencilAttachment && sub.pDepthStencilAttachment->attachment==1){
            std::lock_guard guard(resources.mutex);
            resources.sunLayouts[*out]={color.finalLayout,depth.finalLayout};
        }
    }else if(!r && lightAvailable && i->attachmentCount==3 && i->pAttachments[0].format==VK_FORMAT_R8G8B8A8_UNORM &&
             i->pAttachments[1].format==VK_FORMAT_R16G16B16A16_UINT && i->pAttachments[2].format==VK_FORMAT_D32_SFLOAT_S8_UINT){
        std::lock_guard guard(resources.mutex);
        resources.geometryPasses.insert(*out);
    }
    return r;
}
VkResult createFramebuffer(VkDevice d,const VkFramebufferCreateInfo* i,const VkAllocationCallbacks* a,VkFramebuffer* out){
    auto r=vkCreateFramebuffer(d,i,a,out);
    if(!r && i->attachmentCount && i->pAttachments){
        std::lock_guard guard(resources.mutex);
        auto v=lookup(resources.views,i->pAttachments[0]);
        std::vector<Image> attachments(i->attachmentCount);
        for(uint32_t j=0;j<i->attachmentCount;++j)attachments[j]=lookup(resources.views,i->pAttachments[j]).image;
        profileFramebuffer(*out,attachments.data(),i->attachmentCount,v.layer);
        auto& target=resources.targets[*out];
        target={v.image.image,v.layer,v.sunDepth && i->layers==1 && i->attachmentCount==1};
        if(v.sunMask && i->layers==1 && i->attachmentCount==2){
            auto depth=lookup(resources.views,i->pAttachments[1]);
            if(depth.layer || !depth.image.image)return r;
            target.depth=depth.image.image;
            // Attachment views can be arrays or restricted to color usage. Bind exactly
            // this layer for storage, independently of other lights and their layouts.
            VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
            usage.usage=VK_IMAGE_USAGE_STORAGE_BIT;
            VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,&usage};
            view.image=target.image;
            view.format=VK_FORMAT_R8_UNORM;
            view.viewType=VK_IMAGE_VIEW_TYPE_2D;
            view.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,target.layer,1};
            if(vkCreateImageView(d,&view,nullptr,&target.mask)!=VK_SUCCESS)target.mask={};
        }
    }
    return r;
}
VkResult createSampler(VkDevice d,const VkSamplerCreateInfo* i,const VkAllocationCallbacks* a,VkSampler* out){
    auto r=vkCreateSampler(d,i,a,out);
    if(!r && i->compareEnable){
        std::lock_guard guard(resources.mutex);resources.samplers[*out]=i->compareOp;
    }
    return r;
}
VkResult createBuffer(VkDevice d,const VkBufferCreateInfo* i,const VkAllocationCallbacks* a,VkBuffer* out){
    auto source=*i;
    if(gpu.cutouts && (i->usage&VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT))source.usage|=VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if(lightAvailable) {
        if(i->usage&(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_INDEX_BUFFER_BIT))
            source.usage|=VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if(i->usage&(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_INDEX_BUFFER_BIT))
            source.usage|=VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    }
    auto r=vkCreateBuffer(d,&source,a,out);
    if(!r && (i->usage&(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))) {
        std::lock_guard guard(resources.mutex);
        resources.buffers[*out].size=i->size;
    }
    return r;
}
// Traced light reads the game's vertices, indices and matrices by address. Our own allocations
// are counted and take another way, see trackMemory().
PFN_vkAllocateMemory allocateBelow;
VkResult allocateGameMemory(VkDevice d,const VkMemoryAllocateInfo* i,const VkAllocationCallbacks* a,VkDeviceMemory* out){
    auto p=static_cast<const VkBaseInStructure*>(i->pNext);
    while(p && p->sType!=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO)p=p->pNext;
    auto info=*i;
    const VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,i->pNext,VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    if(lightAvailable && !p)info.pNext=&flags;
    const auto r=allocateBelow(d,&info,a,out);
    // What the game freed to make room can still be waiting for our frames.
    return r==VK_ERROR_OUT_OF_DEVICE_MEMORY && freeRetired()?allocateBelow(d,&info,a,out):r;
}
// For what the game destroys and ours may still read, see retire(). Callbacks of the game cannot wait.
template<auto& destroy,class T> void drop(VkObjectType type,VkDevice d,T obj,const VkAllocationCallbacks* a){
    if(!a && d==gpu.device && (rtAvailable || lightAvailable))retire(gpu,type,reinterpret_cast<uint64_t>(obj));
    else destroy(d,obj,a);
}
VkResult bindBufferMemory(VkDevice d,VkBuffer b,VkDeviceMemory m,VkDeviceSize offset){
    auto r=vkBindBufferMemory(d,b,m,offset);
    if(!r){
        std::lock_guard guard(resources.mutex);
        if(auto it=resources.buffers.find(b);it!=resources.buffers.end()) {
            it->second.memory=m;
            it->second.offset=offset;
        }
    }
    return r;
}
VkResult mapMemory(VkDevice d,VkDeviceMemory m,VkDeviceSize offset,VkDeviceSize size,VkMemoryMapFlags flags,void** data){
    auto r=vkMapMemory(d,m,offset,size,flags,data);
    if(!r){
        std::lock_guard guard(resources.mutex);
        resources.maps[m]={static_cast<const unsigned char*>(*data),offset,size};
    }
    return r;
}
void freeMemory(VkDevice d,VkDeviceMemory m,const VkAllocationCallbacks* a){
    {
        std::lock_guard guard(resources.mutex);
        resources.maps.erase(m);
    }
    drop<vkFreeMemory>(VK_OBJECT_TYPE_DEVICE_MEMORY,d,m,a);
}
void unmapMemory(VkDevice d,VkDeviceMemory m){
    {std::lock_guard guard(resources.mutex);resources.maps.erase(m);}
    vkUnmapMemory(d,m);
}
// Whether a fragment shader can leave out a pixel, as leaves and fences do.
bool discards(std::span<const uint32_t> code){
    for(size_t at=5;at<code.size() && code[at]>>SpvWordCountShift;at+=code[at]>>SpvWordCountShift)
        if(const auto op=code[at]&SpvOpCodeMask;op==SpvOpKill || op==SpvOpTerminateInvocation || op==SpvOpDemoteToHelperInvocation)return true;
    return false;
}
VkResult createShaderModule(VkDevice d,const VkShaderModuleCreateInfo* i,const VkAllocationCallbacks* a,VkShaderModule* out){
    uint64_t hash=14695981039346656037ull;
    for(size_t j=0;j<i->codeSize/4;j++)hash=(hash^i->pCode[j])*1099511628211ull;
    auto info=*i;
    std::vector<uint32_t> code;
    if(hash==sun)code=skipUnusedCascade({i->pCode,i->codeSize/4});
    if(!code.empty()){info.pCode=code.data();info.codeSize=code.size()*4;}
    auto r=vkCreateShaderModule(d,&info,a,out);
    if(!r){
        if(rtAvailable)rememberCasterShader(*out,*i,hash);
        {std::lock_guard guard(resources.mutex);resources.hashes[*out]=hash;}
        if(lightAvailable){
            const std::span<const uint32_t> words(i->pCode,i->codeSize/4);
            const auto rigid=rigidMeshSet(words);
            const bool hollow=!rigid && discards(words);
            std::lock_guard guard(resources.mutex);
            if(rigid)resources.rigid[*out]=rigid;
            else if(hollow)resources.discarding.insert(*out);
            if(hash==applyPass || hash==flaggedApplyPass)resources.applyCode[*out].assign(words.begin(),words.end());
        }
        if(hash==taa || hash==scale || hash==resolve || hash==composite || hash==layeredComposite ||
           hash==sun || hash==spot || hash==applyPass || hash==viewPass || hash==depthPass || hash==btao || trace){
            std::lock_guard guard(resources.mutex);resources.modules[*out]=hash;
        }
    }
    return r;
}
// Reserve room for the caster range behind the game's own push constants.
// Every layout gets it, so layouts that were compatible remain so.
VkResult createPipelineLayout(VkDevice d,const VkPipelineLayoutCreateInfo* i,const VkAllocationCallbacks* a,VkPipelineLayout* out){
    std::vector<VkPushConstantRange> ranges(i->pPushConstantRanges,i->pPushConstantRanges+i->pushConstantRangeCount);
    VkPushConstantRange ours{VK_SHADER_STAGE_GEOMETRY_BIT,0,sizeof(CapturePush)};
    for(const auto& range:ranges)ours.offset=std::max(ours.offset,(range.offset+range.size+7)&~7u);
    const auto remember=[&](VkResult result){
        if(result!=VK_SUCCESS || !lightAvailable || i->setLayoutCount!=1)return result;
        std::lock_guard guard(resources.mutex);
        resources.setLayouts[*out]={i->pSetLayouts[0],ranges};
        return result;
    };
    if(!gpu.geometry || d!=gpu.device || ours.offset+ours.size>pushLimit)return remember(vkCreatePipelineLayout(d,i,a,out));
    // A stage may appear in only one range. Extend the game's if it has ours.
    auto shared=std::find_if(ranges.begin(),ranges.end(),
                             [&](const auto& range){return range.stageFlags&ours.stageFlags;});
    if(shared==ranges.end())ranges.push_back(ours);
    else {
        shared->size=ours.offset+ours.size-shared->offset;
        ours.stageFlags=shared->stageFlags;
    }
    auto info=*i;
    info.pushConstantRangeCount=uint32_t(ranges.size());
    info.pPushConstantRanges=ranges.data();
    auto r=remember(vkCreatePipelineLayout(d,&info,a,out));
    if(!r)rememberCasterLayout(*out,ours);
    return r;
}
void destroyPipelineLayout(VkDevice d,VkPipelineLayout layout,const VkAllocationCallbacks* a){
    if(lightAvailable){
        std::lock_guard guard(resources.mutex);
        resources.setLayouts.erase(layout);
    }
    if(gpu.geometry)forgetCasterLayout(layout);
    vkDestroyPipelineLayout(d,layout,a);
}
VkResult createGraphicsPipelines(VkDevice d,VkPipelineCache cache,uint32_t count,const VkGraphicsPipelineCreateInfo* infos,const VkAllocationCallbacks* a,VkPipeline* out){
    auto r=vkCreateGraphicsPipelines(d,cache,count,infos,a,out);
    if(!r)for(unsigned i=0;i<count;i++){
        if(rtAvailable)trackCasterPipeline(gpu,out[i],infos[i]);
        std::lock_guard guard(resources.mutex);
        const auto assembly=infos[i].pInputAssemblyState;
        const bool strip=assembly && assembly->topology==VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        profilePipeline(out[i],0,strip);
        const auto* patches=infos[i].pTessellationState;
        const bool triangles=assembly && assembly->topology==VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && infos[i].stageCount==2,
                   displaced=assembly && assembly->topology==VK_PRIMITIVE_TOPOLOGY_PATCH_LIST && infos[i].stageCount==4 &&
                             patches && patches->patchControlPoints==3;
        if((triangles || displaced) && resources.geometryPasses.contains(infos[i].renderPass)) {
            uint8_t set=0,hollow=0;
            for(const auto& stage:std::span(infos[i].pStages,infos[i].stageCount)) {
                if(const auto it=resources.rigid.find(stage.module);it!=resources.rigid.end())set=it->second;
                if(resources.discarding.contains(stage.module))hollow=8;
            }
            if(set==(displaced?4:2)) {
                resources.meshes[out[i]]=set|hollow;
                pipelineVersion.fetch_add(1,std::memory_order_release);
            }
        }
        for(unsigned j=0;j<infos[i].stageCount;j++){
            if(infos[i].pStages[j].stage!=VK_SHADER_STAGE_FRAGMENT_BIT)continue;
            profilePipeline(out[i],lookup(resources.hashes,infos[i].pStages[j].module),strip);
            auto id=lookup(resources.modules,infos[i].pStages[j].module);
            if(id){
                resources.pipelines[out[i]]=id;
                pipelineVersion.fetch_add(1,std::memory_order_release);
            }
        }
    }
    return r;
}
VkResult createComputePipelines(VkDevice d,VkPipelineCache cache,uint32_t count,const VkComputePipelineCreateInfo* infos,const VkAllocationCallbacks* a,VkPipeline* out){
    auto r=vkCreateComputePipelines(d,cache,count,infos,a,out);
    if(!r){
        std::lock_guard guard(resources.mutex);
        for(unsigned i=0;i<count;i++){
            profilePipeline(out[i],lookup(resources.hashes,infos[i].stage.module),false);
            auto id=lookup(resources.modules,infos[i].stage.module);
            if(id){
                resources.pipelines[out[i]]=id;
                pipelineVersion.fetch_add(1,std::memory_order_release);
            }
            const auto code=resources.applyCode.find(infos[i].stage.module);
            const auto layout=resources.setLayouts.find(infos[i].layout);
            if(code!=resources.applyCode.end() && layout!=resources.setLayouts.end())
                keepApplyPass(id,layout->second.set,layout->second.ranges,code->second);
        }
    }
    return r;
}
#define FORGET(type,field,extra,end) \
void destroy##type(VkDevice d,Vk##type obj,const VkAllocationCallbacks* a){ \
    { std::lock_guard guard(resources.mutex); resources.field.erase(obj); } \
    extra; end; \
}
#define DESTROY(type,field,extra) FORGET(type,field,extra,vkDestroy##type(d,obj,a))
#define DROP(type,TYPE,field,extra) FORGET(type,field,extra,drop<vkDestroy##type>(VK_OBJECT_TYPE_##TYPE,d,obj,a))
DESTROY(ShaderModule,modules,{
    std::lock_guard guard(resources.mutex);
    resources.hashes.erase(obj);
    resources.rigid.erase(obj);
    resources.discarding.erase(obj);
    resources.applyCode.erase(obj);
} if(rtAvailable)forgetCasterShader(obj))
void destroyPipeline(VkDevice d,VkPipeline obj,const VkAllocationCallbacks* a){
    {
        std::lock_guard guard(resources.mutex);
        if(resources.pipelines.erase(obj)+resources.meshes.erase(obj))pipelineVersion.fetch_add(1,std::memory_order_release);
    }
    if(rtAvailable)forgetCasterPipeline(obj);
    forgetProfilePipeline(obj);
    vkDestroyPipeline(d,obj,a);
}
void destroyFramebuffer(VkDevice d,VkFramebuffer fb,const VkAllocationCallbacks* a){
    VkImageView mask{};
    {
        std::lock_guard guard(resources.mutex);
        auto node=resources.targets.extract(fb);
        if(node)mask=node.mapped().mask;
    }
    if(mask)vkDestroyImageView(d,mask,nullptr);
    forgetProfileFramebuffer(fb);
    vkDestroyFramebuffer(d,fb,a);
}
DESTROY(RenderPass,layouts,{std::lock_guard guard(resources.mutex);resources.sunLayouts.erase(obj);resources.atlasClears.erase(obj);resources.geometryPasses.erase(obj);})
DROP(Sampler,SAMPLER,samplers,)
DROP(ImageView,IMAGE_VIEW,views,)
DROP(Image,IMAGE,images,{
    std::lock_guard guard(resources.mutex);
    resources.shadowImages.erase(obj);
    if(auto view=resources.motionViews.extract(obj)) {
        if(resources.motion==view.mapped())resources.motion={};
        drop<vkDestroyImageView>(VK_OBJECT_TYPE_IMAGE_VIEW,d,view.mapped(),nullptr);
    }
})
DROP(Buffer,BUFFER,buffers,if(lightAvailable)forgetMeshes(obj))
DESTROY(DescriptorUpdateTemplate,templates,templateVersion.fetch_add(1,std::memory_order_release))
#undef DROP
#undef DESTROY
#undef FORGET

void getDeviceQueue(VkDevice d,uint32_t family,uint32_t index,VkQueue* out){
    vkGetDeviceQueue(d,family,index,out);
    std::lock_guard guard(resources.mutex);
    resources.queues[*out]=family;
}
uint32_t wantedImages(uint32_t game,uint32_t least,uint32_t most){
    return swapchainImages(game,least,most,uint32_t(std::max<size_t>(generatedTimes(generator()).size(),1)));
}
VkResult createSwapchain(VkDevice d,const VkSwapchainCreateInfoKHR* i,const VkAllocationCallbacks* a,VkSwapchainKHR* out){
    auto config=*i;
    VkSurfaceCapabilitiesKHR caps{};
    bool canGenerate=fgAvailable && canCopyGeneratedFrame(*i);
    canGenerate=canGenerate && vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu.physical,i->surface,&caps)==VK_SUCCESS;
    if(canGenerate){
        config.minImageCount=wantedImages(i->minImageCount,caps.minImageCount,caps.maxImageCount);
        canGenerate=config.minImageCount>caps.minImageCount;
    }
    if(drainPresentation()!=VK_SUCCESS)return VK_ERROR_DEVICE_LOST;
    auto r=vkCreateSwapchainKHR(d,&config,a,out);
    if(!r){
        std::lock_guard guard(effects);
        if(!swapchain && !effectsKept)gpu.outputExtent=config.imageExtent;
        else if(!same(surface.imageExtent,config.imageExtent) || surface.imageFormat!=config.imageFormat)resetAt=frameValue();
        if(swapchain)releaseSwapchain();
        effectsKept=false;
        swapchain=*out;
        surfaceMinImages=caps.minImageCount;
        sizing={canGenerate?i->minImageCount:0,caps.maxImageCount,0};
        surface=config;surface.pNext=nullptr;surface.pQueueFamilyIndices=nullptr;
        const bool hooked=installMenu();
        tuneEngine(true);
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpu.physical,&props);
        // Handhelds save their battery instead.
        if(enabled("SOTR_DISK_AWAKE") && props.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)keepDiskAwake(true);
        const bool latency=hooked && (antiLagAvailable || canGenerate || lightAvailable) && installInputHook(gpu,antiLagAvailable);
        // Presents cannot tell the frames apart: they come late, from another thread. A frame on the GPU would then
        // follow the notes of the next one into memory that it does not know yet.
        const bool framesCounted=hooked && lightAvailable && countFrames(advanceWorld);
        // Full INT8 has a nondeterministic border prepass on odd output sizes.
        const bool evenExtent=!(config.imageExtent.width%2 || config.imageExtent.height%2);
        configureGraphics({.fsr=fsrAvailable,.fsr4=fsr4Available && evenExtent,.xess=xessAvailable,.generation=canGenerate,
                           .xessGeneration=xessGenerationAvailable && canGenerate && hooked,.antiLag=latency,.xell=false,
                           .shadows=rtAvailable,.light=framesCounted,.cortao=cortaoAvailable});
        std::fprintf(stderr,"[SOTR] FSR 4.1.2 INT8: %s\n",offered(Upscaling,Fsr4Int8) ? "available" : "unsupported or disabled");
        std::fprintf(stderr,"[SOTR] Intel XeSS%s%s: %s\n",xessAvailable ? " " : "",xessAvailable ? Xess::version() : "",
                     xessAvailable ? "available" : "unsupported, disabled or not installed");
        std::fprintf(stderr,"[SOTR] AMD Anti-Lag 2: %s\n",latency ? "available" :
                     antiLagAvailable ? "no matching input hook" : "unsupported or disabled");
        updateOptions();
        std::fprintf(stderr,"[SOTR] %ux%u swapchain: RT=%d upscaler=%u FG=%u images=%u mode=%u\n",
                     config.imageExtent.width,config.imageExtent.height,rt.load(),fsr.load(),generator(),config.minImageCount,config.presentMode);
    }
    return r;
}
void destroySwapchain(VkDevice d,VkSwapchainKHR s,const VkAllocationCallbacks* a){
    {
        std::lock_guard guard(effects);
        if(s==swapchain){releaseSwapchain();swapchain={};effectsKept=true;}
    }
    vkDestroySwapchainKHR(d,s,a);
}
VkResult queuePresent(VkQueue q,const VkPresentInfoKHR* info){
    uint32_t family;
    {
        std::shared_lock guard(resources.mutex);
        family=lookup(resources.queues,q);
    }
    std::lock_guard guard(effects);
    markPresentation();
    if(!swapchain || info->swapchainCount!=1 || info->pSwapchains[0]!=swapchain){
        if(drainPresentation()!=VK_SUCCESS)return VK_ERROR_DEVICE_LOST;
        return presentAlone(q,info);
    }
    if(rtAvailable)advanceCasterFrame();
    updateOptions();
    presenter=std::this_thread::get_id();
    presentFamily=family;
    const auto shown=gameFrames.present();
    auto& frame=recorded[shown%recorded.size()];
    auto result=present(gpu,q,family,*info,surface,shown,surfaceMinImages,generation);
    markPresented();
    if(!shown)++serial; // A skipped TAA pass must invalidate history on the next dispatch.
    if(const auto status=finishFrame(q);status!=VK_SUCCESS){
        if(info->pResults)*info->pResults=status;
        result=status;
    }
    // Another number of generated images needs a swapchain of another size. The game makes a new one when this one is
    // out of date. Told once per change, and until then fewer images are shown.
    if(sizing.game && generation==Generating::On && (result==VK_SUCCESS || result==VK_SUBOPTIMAL_KHR)){
        const auto wanted=wantedImages(sizing.game,surfaceMinImages,sizing.most);
        if(wanted!=surface.minImageCount && wanted!=sizing.asked){
            sizing.asked=wanted;
            result=VK_ERROR_OUT_OF_DATE_KHR;
            if(info->pResults)*info->pResults=result;
            std::fprintf(stderr,"[SOTR] Frame generation asks for a swapchain of %u instead of %u images\n",wanted,surface.minImageCount);
        }else if(wanted==surface.minImageCount)sizing.asked=0;
    }
    const auto number=endFrame();
    collectRetired();
    const bool generated=shown && frame.displayed && frame.output.generating;
    if(shown){
        frame.done=number;
        if(newest==shown)newest=0;
    }
    if(resetAt && completed(resetAt)){
        resetEffects();
        gpu.outputExtent=surface.imageExtent;
        resetAt=temporalResetAt=0;
        updateOptions();
    }else if(temporalResetAt && completed(temporalResetAt)){
        resetTemporal();
        temporalResetAt=0;
    }else if(generationResetAt && completed(generationResetAt)){
        forgetGeneration();
        destroyGeneration();
        stopIntel();
        generationResetAt=0;
        std::fprintf(stderr,"[SOTR] Frame generation: memory released\n");
    }
    profileFrame(gpu,{inputSize.width?inputSize:surface.imageExtent,surface.imageExtent,generated});
    framePresented.notify_one();
    return result;
}
void destroyDevice(VkDevice d,const VkAllocationCallbacks* a){
    if(d==gpu.device){
        std::lock_guard guard(effects);
        if(swapchain || effectsKept)resetEffects();
        else destroyShadows();
        waitForDevice(d);
        destroyLight();
        finishMemory(true);
        for(const auto& [image,view]:resources.motionViews)vkDestroyImageView(d,view,nullptr);
        resources.motionViews.clear();
        swapchain={};
        resetAt=temporalResetAt=0;
        destroyProfile();
        destroyCasters();
        removeInputHook();
        tuneEngine(false);
        keepDiskAwake(false);
        removeMenu();
        forgetPresentationDevice(d);
        closeCompletion();
        gpu.device={};
        std::lock_guard lock(resources.mutex);
        resources.queues.clear();
        resources.commandPools.clear();
        resources.reported.clear();
        resources.projection={};
    }
    vkDestroyDevice(d,a);
}

template<class Link,class Info>
Link* chain(const Info* info,VkStructureType type,VkLayerFunction which){
    auto item=(Link*)info->pNext;
    while(item && (item->sType!=type || item->function!=which))item=(Link*)item->pNext;
    return item;
}
bool game(){
    char exe[4096];
    auto n=readlink("/proc/self/exe",exe,sizeof(exe)-1);
    if(n<=0)return false;
    exe[n]=0;
    const char* name=std::strrchr(exe,'/');
    return name && std::strcmp(name+1,"ShadowOfTheTombRaider")==0;
}
VkResult createInstance(const VkInstanceCreateInfo* i,const VkAllocationCallbacks* a,VkInstance* out){
    auto link=chain<VkLayerInstanceCreateInfo>(i,VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO,VK_LAYER_LINK_INFO);
    if(!link)return VK_ERROR_INITIALIZATION_FAILED;
    nextInstance=link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo=link->u.pLayerInfo->pNext;
    auto create=reinterpret_cast<PFN_vkCreateInstance>(nextInstance(nullptr,"vkCreateInstance"));
    auto config=*i;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    active=game();
    if(active){
        if(i->pApplicationInfo)app=*i->pApplicationInfo;
        const bool newUpscalers=enabled("SOTR_FSR") && (enabled("SOTR_FSR4") || enabled("SOTR_XESS"));
        app.apiVersion=std::max(app.apiVersion,newUpscalers ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2);
        config.pApplicationInfo=&app;
    }
    auto r=create(&config,a,out);
    if(!r){
        gpu.instance=*out;
        // Volk asks for global commands with a null instance. This is a
        // downstream layer, not the loader: Mesa indexes its instance table
        // even for those lookups. The game instance already exists here.
        gpu.instanceProc=[](VkInstance instance,const char* name){
            return nextInstance(instance ? instance : gpu.instance,name);
        };
        volkInitializeCustom(gpu.instanceProc);
        volkLoadInstanceOnly(*out);
    }
    return r;
}
template<class T>
const T* requestedFeature(const VkDeviceCreateInfo& config,VkStructureType type){
    for(auto p=static_cast<const VkBaseInStructure*>(config.pNext);p;p=p->pNext)
        if(p->sType==type)return reinterpret_cast<const T*>(p);
    return nullptr;
}
// Reuse caller-owned nodes without modifying them. For new nodes enable only
// the required bits, not every feature returned by the physical device.
template<class T,class... Fields>
bool enableFeature(VkDeviceCreateInfo& config,T& feature,Fields... fields){
    if(auto existing=requestedFeature<T>(config,feature.sType))return ((existing->*fields) && ...);
    if(!((feature.*fields) && ...))return false;
    feature={feature.sType,const_cast<void*>(config.pNext)};
    ((feature.*fields=VK_TRUE),...);
    config.pNext=&feature;
    return true;
}
// The DLL asks for more on GPUs that nobody could try yet. Those do without it, and the log says why.
bool meets(const Xess::Needs& needs,const VkPhysicalDeviceFeatures& core){
    if(!needs.instanceExtensions.empty()){
        std::fprintf(stderr,"[SOTR] XeSS needs the instance extension %s\n",needs.instanceExtensions[0]);
        return false;
    }
    const VkPhysicalDeviceFeatures2 v10{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,nullptr,core};
    VkPhysicalDeviceVulkan12Features v12{};
    v12.shaderInt8=v12.scalarBlockLayout=VK_TRUE;
    VkPhysicalDeviceVulkan13Features v13{};
    v13.shaderIntegerDotProduct=VK_TRUE;
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mixed{};
    mixed.mutableDescriptorType=VK_TRUE;
    for(auto p=static_cast<const VkBaseInStructure*>(needs.features);p;p=p->pNext){
        // These structures are nothing but switches behind their header.
        const auto covered=[&](const void* enabled,size_t count){
            const auto* asked=reinterpret_cast<const VkBool32*>(p+1);
            return std::equal(asked,asked+count,reinterpret_cast<const VkBool32*>(static_cast<const VkBaseInStructure*>(enabled)+1),
                              [](VkBool32 needed,VkBool32 on){return !needed || on;});
        };
        if(p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 ? covered(&v10,55) :
           p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES ? covered(&v12,47) :
           p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES ? covered(&v13,15) :
           p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT && covered(&mixed,1))continue;
        std::fprintf(stderr,"[SOTR] XeSS needs more device features than on tested GPUs (structure %u)\n",p->sType);
        return false;
    }
    return true;
}
VkResult createDevice(VkPhysicalDevice ph,const VkDeviceCreateInfo* i,const VkAllocationCallbacks* a,VkDevice* out){
    auto link=chain<VkLayerDeviceCreateInfo>(i,VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO,VK_LAYER_LINK_INFO);
    auto data=chain<VkLayerDeviceCreateInfo>(i,VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO,VK_LOADER_DATA_CALLBACK);
    if(!link)return VK_ERROR_INITIALIZATION_FAILED;
    auto get=link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto create=reinterpret_cast<PFN_vkCreateDevice>(get(gpu.instance,"vkCreateDevice"));
    nextDevice=link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo=link->u.pLayerInfo->pNext;
    if(!active)return create(ph,i,a,out);
    uint32_t count{};
    vkEnumerateDeviceExtensionProperties(ph,nullptr,&count,nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateDeviceExtensionProperties(ph,nullptr,&count,available.data());
    std::vector<const char*> names(i->ppEnabledExtensionNames,i->ppEnabledExtensionNames+i->enabledExtensionCount);
    auto advertised=[&](const char* name){
        for(auto& ext:available)if(!std::strcmp(name,ext.extensionName))return true;
        return false;
    };
    auto add=[&](const char* name){
        for(auto s:names)if(!std::strcmp(name,s))return true;
        if(!advertised(name))return false;
        names.push_back(name);
        return true;
    };
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ph,&props);
    const bool wantFsr=enabled("SOTR_FSR") && props.apiVersion>=VK_API_VERSION_1_2 && props.limits.maxPushConstantsSize>=208;
    const bool wantFsr4=wantFsr && enabled("SOTR_FSR4") && props.apiVersion>=VK_API_VERSION_1_3 &&
                        advertised(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    VkPhysicalDeviceShaderIntegerDotProductFeatures dot{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES,&derivatives};
    VkPhysicalDeviceSubgroupSizeControlFeatures subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,&dot};
    VkPhysicalDeviceShaderFloat16Int8Features types{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,&subgroup};
    VkPhysicalDeviceDescriptorIndexingFeatures indexing{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
    if(wantFsr4)indexing.pNext=&types;
    VkPhysicalDeviceTransformFeedbackFeaturesEXT xfb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT,&indexing};
    VkPhysicalDeviceRayQueryFeaturesKHR ray{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,&xfb};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR accel{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,&ray};
    VkPhysicalDeviceBufferDeviceAddressFeatures address{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,&accel};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&address};
    VkPhysicalDeviceAntiLagFeaturesAMD lag{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD,&address};
    if(enabled("SOTR_ANTILAG") && add(VK_AMD_ANTI_LAG_EXTENSION_NAME))features.pNext=&lag;
    // Core since the version FSR 4 asks for.
    const bool sync2Known=wantFsr4 || advertised(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,features.pNext};
    if(sync2Known)features.pNext=&sync2;
    vkGetPhysicalDeviceFeatures2(ph,&features);
    auto config=*i;
    const auto* base=requestedFeature<VkPhysicalDeviceFeatures2>(*i,VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    const auto* v12=requestedFeature<VkPhysicalDeviceVulkan12Features>(*i,VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    const auto* v13=requestedFeature<VkPhysicalDeviceVulkan13Features>(*i,VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    VkPhysicalDeviceFeatures core{};
    if(base)core=base->features;
    else if(i->pEnabledFeatures)core=*i->pEnabledFeatures;
    if(!base && wantFsr && features.features.shaderStorageImageReadWithoutFormat && features.features.shaderStorageImageWriteWithoutFormat){
        core.shaderStorageImageReadWithoutFormat=core.shaderStorageImageWriteWithoutFormat=VK_TRUE;
        config.pEnabledFeatures=&core;
    }
    bool push=add(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    cortaoAvailable=push && props.apiVersion>=VK_API_VERSION_1_2 && core.shaderStorageImageWriteWithoutFormat;
    bool storage=core.shaderStorageImageReadWithoutFormat && core.shaderStorageImageWriteWithoutFormat;
    fsrAvailable=wantFsr && storage;
    fgAvailable=fsrAvailable && push && enabled("SOTR_FG") && data;
    // Promoted features must not appear alongside their Vulkan 1.2/1.3 parent.
    auto requested=config;
    rtAvailable=enabled("SOTR_RT") && storage && push && props.apiVersion>=VK_API_VERSION_1_2 &&
       enableFeature(requested,xfb,&VkPhysicalDeviceTransformFeedbackFeaturesEXT::transformFeedback) &&
       enableFeature(requested,ray,&VkPhysicalDeviceRayQueryFeaturesKHR::rayQuery) &&
       enableFeature(requested,accel,&VkPhysicalDeviceAccelerationStructureFeaturesKHR::accelerationStructure) &&
       (v12 ? v12->bufferDeviceAddress : enableFeature(requested,address,&VkPhysicalDeviceBufferDeviceAddressFeatures::bufferDeviceAddress)) &&
       add(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME) && add(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) &&
       add(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) && add(VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
       add(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    if(rtAvailable)config=requested;
    // Hit triangles give their own corners, so nothing of the game is read after a structure is built.
    VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR corners{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR};
    if(rtAvailable && enabled("SOTR_GI") && advertised(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&corners};
        vkGetPhysicalDeviceFeatures2(ph,&query);
        lightAvailable=enableFeature(config,corners,&VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR::rayTracingPositionFetch) &&
                       add(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME);
    }
    // Captures casters without transform feedback, which stays as the fallback.
    gpu.geometry=rtAvailable && features.features.geometryShader && features.features.vertexPipelineStoresAndAtomics;
    if(gpu.geometry && !base){
        core.geometryShader=core.vertexPipelineStoresAndAtomics=VK_TRUE;
        config.pEnabledFeatures=&core;
    }
    gpu.geometry=gpu.geometry && core.geometryShader && core.vertexPipelineStoresAndAtomics;
    if(!base && std::getenv("SOTR_PROFILE") && features.features.pipelineStatisticsQuery){
        core.pipelineStatisticsQuery=VK_TRUE;
        config.pEnabledFeatures=&core;
    }
    pushLimit=props.limits.maxPushConstantsSize;
    // Only set 0 is pushed. The sampler array in set 1 still counts toward stage limits.
    VkPhysicalDevicePushDescriptorPropertiesKHR descriptors{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
    VkPhysicalDeviceSubgroupSizeControlProperties sizes{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
    if(rtAvailable || wantFsr4){
        VkPhysicalDeviceProperties2 limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        if(rtAvailable)limits.pNext=&descriptors;
        if(wantFsr4){sizes.pNext=limits.pNext;limits.pNext=&sizes;}
        vkGetPhysicalDeviceProperties2(ph,&limits);
    }
    const auto& limits=props.limits;
    // Traced light pushes 26 bindings, 21 of them storage buffers, next to the game's own set.
    lightAvailable=lightAvailable && descriptors.maxPushDescriptors>=26 && limits.maxPerStageDescriptorStorageBuffers>=25 &&
                   limits.maxDescriptorSetStorageBuffers>=25 && limits.maxBoundDescriptorSets>=2;
    // Sun tracing pushes nine bindings, including four storage buffers.
    gpu.cutouts=0;
    if(rtAvailable && descriptors.maxPushDescriptors>=9 && limits.maxPerStageDescriptorStorageBuffers>=4 &&
       limits.maxDescriptorSetStorageBuffers>=4 &&
       (v12 ? v12->shaderSampledImageArrayNonUniformIndexing :
              enableFeature(config,indexing,&VkPhysicalDeviceDescriptorIndexingFeatures::shaderSampledImageArrayNonUniformIndexing))){
        gpu.cutouts=std::min({maxCutoutTextures,limits.maxPerStageDescriptorSamplers,
            limits.maxDescriptorSetSamplers,limits.maxPerStageDescriptorSampledImages-1,
            limits.maxDescriptorSetSampledImages-1,limits.maxPerStageResources-9});
    }
    requested=config;
    fsr4Available=wantFsr4 && fsrAvailable && features.features.shaderStorageImageExtendedFormats &&
        (!base || core.shaderStorageImageExtendedFormats) &&
        sizes.minSubgroupSize<=32 && sizes.maxSubgroupSize>=32 && (sizes.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
        (v12 ? v12->shaderFloat16 && v12->shaderInt8 :
               enableFeature(requested,types,&VkPhysicalDeviceShaderFloat16Int8Features::shaderFloat16,
                                             &VkPhysicalDeviceShaderFloat16Int8Features::shaderInt8)) &&
        (v13 ? v13->subgroupSizeControl && v13->shaderIntegerDotProduct :
               enableFeature(requested,subgroup,&VkPhysicalDeviceSubgroupSizeControlFeatures::subgroupSizeControl) &&
               enableFeature(requested,dot,&VkPhysicalDeviceShaderIntegerDotProductFeatures::shaderIntegerDotProduct)) &&
        enableFeature(requested,derivatives,&VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR::computeDerivativeGroupLinear) &&
        add(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    if(fsr4Available){
        core.shaderStorageImageExtendedFormats=VK_TRUE;
        config=requested;
    }
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mixed{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
    VkPhysicalDeviceScalarBlockLayoutFeatures scalar{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES,&mixed};
    VkPhysicalDeviceShaderIntegerDotProductFeatures products{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES,&scalar};
    VkPhysicalDeviceShaderFloat16Int8Features bytes{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,&products};
    if(fsrAvailable && enabled("SOTR_XESS") && props.apiVersion>=VK_API_VERSION_1_3 && advertised(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME)){
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&bytes};
        vkGetPhysicalDeviceFeatures2(ph,&query);
        requested=config;
        Device probe=gpu;
        probe.physical=ph;
        Xess::Needs needs;
        xessAvailable=(v12 ? v12->shaderInt8 && v12->scalarBlockLayout :
                enableFeature(requested,bytes,&VkPhysicalDeviceShaderFloat16Int8Features::shaderInt8) &&
                enableFeature(requested,scalar,&VkPhysicalDeviceScalarBlockLayoutFeatures::scalarBlockLayout)) &&
            (v13 ? v13->shaderIntegerDotProduct :
                enableFeature(requested,products,&VkPhysicalDeviceShaderIntegerDotProductFeatures::shaderIntegerDotProduct)) &&
            enableFeature(requested,mixed,&VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT::mutableDescriptorType) &&
            !intelFolder().empty() && Xess::load(intelFolder().c_str()) && Xess::needs(probe,needs)>=0 && meets(needs,core) &&
            std::all_of(needs.deviceExtensions.begin(),needs.deviceExtensions.end(),add);
        if(xessAvailable)config=requested;
    }
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    bool timelineAvailable=enabled("SOTR_TIMELINE") && props.apiVersion>=VK_API_VERSION_1_2;
    if(timelineAvailable){
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&timeline};
        vkGetPhysicalDeviceFeatures2(ph,&query);
        timelineAvailable=v12 ? v12->timelineSemaphore :
            enableFeature(config,timeline,&VkPhysicalDeviceTimelineSemaphoreFeatures::timelineSemaphore);
    }
    // Its D3D12 device shares pictures and semaphores with this one.
    xessGenerationAvailable=fgAvailable && timelineAvailable && enabled("SOTR_XESS") && intelGenerationInstalled() &&
        std::ranges::all_of(FrameGeneration::deviceExtensions(),add);
    antiLagAvailable=lag.antiLag && enableFeature(config,lag,&VkPhysicalDeviceAntiLagFeaturesAMD::antiLag);
    const bool preciseBarriers=enabled("SOTR_SYNC2") && sync2Known && (wantFsr4 || add(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) &&
        (v13 ? v13->synchronization2 : enableFeature(config,sync2,&VkPhysicalDeviceSynchronization2Features::synchronization2));
    VkPhysicalDeviceMemoryPriorityFeaturesEXT priority{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&priority};
    if(props.apiVersion>=VK_API_VERSION_1_1 && advertised(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME))vkGetPhysicalDeviceFeatures2(ph,&query);
    const bool priorities=priority.memoryPriority && enableFeature(config,priority,&VkPhysicalDeviceMemoryPriorityFeaturesEXT::memoryPriority) &&
                          add(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
    config.ppEnabledExtensionNames=names.data();
    config.enabledExtensionCount=names.size();
    auto r=create(ph,&config,a,out);
    if(r==VK_SUCCESS){
        gpu.physical=ph;gpu.device=*out;gpu.deviceProc=nextDevice;
        gpu.setLoaderData=data?data->u.pfnSetDeviceLoaderData:nullptr;
        vkGetDeviceProcAddr=nextDevice;
        volkLoadDevice(*out);
        allocateBelow=vkAllocateMemory;
        openCompletion(*out,timelineAvailable);
        std::fprintf(stderr,"[SOTR] Frame completion: %s\n",timelineAvailable ? "timeline semaphore" : "fences");
        pipelineBarrier2=!preciseBarriers?nullptr:vkCmdPipelineBarrier2KHR?vkCmdPipelineBarrier2KHR:vkCmdPipelineBarrier2;
        trackMemory(gpu,priorities);
    }
    return r;
}

PFN_vkVoidFunction deviceProc(VkDevice,const char*);
PFN_vkVoidFunction instanceProc(VkInstance,const char*);
#define PROC(name,fn) if(!std::strcmp(n,"vk" #name))return reinterpret_cast<PFN_vkVoidFunction>(fn)
PFN_vkVoidFunction route(const char* n){
    PROC(GetDeviceProcAddr,deviceProc);
    if(!active)return nullptr;
    if(auto p=presentationProc(n))return p;
    PROC(DestroyDevice,destroyDevice);
    PROC(GetDeviceQueue,getDeviceQueue);
    PROC(CreateSwapchainKHR,createSwapchain);
    PROC(DestroySwapchainKHR,destroySwapchain);
    PROC(QueuePresentKHR,queuePresent);
    PROC(AllocateCommandBuffers,allocateCommandBuffers);
    PROC(FreeCommandBuffers,freeCommandBuffers);
    PROC(DestroyCommandPool,destroyCommandPool);
    PROC(BeginCommandBuffer,beginCommandBuffer);
    PROC(EndCommandBuffer,endCommandBuffer);
    PROC(CmdBeginQuery,cmdBeginQuery);
    PROC(CmdEndQuery,cmdEndQuery);
    PROC(CmdBeginRenderPass,cmdBeginRenderPass);
    PROC(CmdEndRenderPass,cmdEndRenderPass);
    PROC(CmdBindPipeline,cmdBindPipeline);
    PROC(CmdBindDescriptorSets,cmdBindDescriptorSets);
    if(rtAvailable || lightAvailable)PROC(AllocateMemory,allocateGameMemory);
    if(lightAvailable){
        PROC(CmdBindIndexBuffer,cmdBindIndexBuffer);
        PROC(CmdPushConstants,cmdPushConstants);
    }
    PROC(CmdDraw,cmdDraw);
    PROC(CmdDrawIndexed,cmdDrawIndexed);
#define INDIRECT(name) if(vk##name)PROC(name,static_cast<PFN_vk##name>(indirectDraw<vk##name>))
    INDIRECT(CmdDrawIndirect);
    INDIRECT(CmdDrawIndexedIndirect);
    INDIRECT(CmdDrawIndirectCount);
    INDIRECT(CmdDrawIndirectCountKHR);
    INDIRECT(CmdDrawIndexedIndirectCount);
    INDIRECT(CmdDrawIndexedIndirectCountKHR);
#undef INDIRECT
    PROC(CmdDispatch,cmdDispatch);
    PROC(CmdDispatchIndirect,cmdDispatchIndirect);
    PROC(CmdCopyImage,cmdCopyImage);
    PROC(CmdCopyBuffer,cmdCopyBuffer);
    PROC(CmdCopyBufferToImage,cmdCopyBufferToImage);
    PROC(CmdBlitImage,cmdBlitImage);
    PROC(CmdPipelineBarrier,cmdPipelineBarrier);
    PROC(CreateShaderModule,createShaderModule);
    PROC(CreateComputePipelines,createComputePipelines);
    PROC(CreateGraphicsPipelines,createGraphicsPipelines);
    PROC(CreatePipelineLayout,createPipelineLayout);
    PROC(DestroyPipelineLayout,destroyPipelineLayout);
    PROC(DestroyShaderModule,destroyShaderModule);
    PROC(DestroyPipeline,destroyPipeline);
    PROC(CreateDescriptorUpdateTemplate,createDescriptorUpdateTemplate);
    PROC(CreateDescriptorUpdateTemplateKHR,createDescriptorUpdateTemplate);
    PROC(DestroyDescriptorUpdateTemplate,destroyDescriptorUpdateTemplate);
    PROC(DestroyDescriptorUpdateTemplateKHR,destroyDescriptorUpdateTemplate);
    PROC(UpdateDescriptorSetWithTemplate,updateDescriptorSetWithTemplate);
    PROC(UpdateDescriptorSetWithTemplateKHR,updateDescriptorSetWithTemplate);
    PROC(AllocateDescriptorSets,allocateDescriptorSets);
    PROC(ResetDescriptorPool,resetDescriptorPool);
    PROC(DestroyDescriptorPool,destroyDescriptorPool);
    PROC(CreateImage,createImage);
    PROC(DestroyImage,destroyImage);
    PROC(CreateImageView,createImageView);
    PROC(DestroyImageView,destroyImageView);
    PROC(CreateRenderPass,createRenderPass);
    PROC(DestroyRenderPass,destroyRenderPass);
    PROC(CreateFramebuffer,createFramebuffer);
    PROC(DestroyFramebuffer,destroyFramebuffer);
    PROC(CreateSampler,createSampler);
    PROC(DestroySampler,destroySampler);
    PROC(CreateBuffer,createBuffer);
    PROC(BindBufferMemory,bindBufferMemory);
    PROC(DestroyBuffer,destroyBuffer);
    PROC(FreeMemory,freeMemory);
    PROC(MapMemory,mapMemory);
    PROC(UnmapMemory,unmapMemory);
    return nullptr;
}
PFN_vkVoidFunction deviceProc(VkDevice d,const char* n){
    auto p=nextDevice(d,n);
    if(p)if(auto hook=route(n))return hook;
    return p;
}
PFN_vkVoidFunction instanceProc(VkInstance i,const char* n){
    PROC(GetInstanceProcAddr,instanceProc);
    PROC(CreateInstance,createInstance);
    PROC(CreateDevice,createDevice);
    if(active){
        PROC(GetPhysicalDeviceMemoryProperties2,memoryProperties2);
        PROC(GetPhysicalDeviceMemoryProperties2KHR,memoryProperties2);
    }
    if(auto hook=route(n))return hook;
    return nextInstance?nextInstance(i,n):nullptr;
}
#undef PROC
}
}
extern "C" __attribute__((visibility("default"))) VkResult vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* info){
    if(info->loaderLayerInterfaceVersion<2)return VK_ERROR_INITIALIZATION_FAILED;
    info->loaderLayerInterfaceVersion=2;
    info->pfnGetInstanceProcAddr=sotr::instanceProc;
    info->pfnGetDeviceProcAddr=sotr::deviceProc;
    info->pfnGetPhysicalDeviceProcAddr=nullptr;
    return VK_SUCCESS;
}
