// Runs the real caster culling on a random scene and compares it with a reference on the CPU.
// A caster that a visible receiver sees towards the sun or the lamp must survive. No window, no game data.
#include "../culling.hpp"
#include "../profile.hpp"
#include "../sync.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#define CHECK(x) do { if(!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1); } } while(0)
#define NEED(x) do { if(!(x)) { std::fprintf(stderr,"skipped: %s\n",#x);std::exit(77); } } while(0)
using namespace sotr;
std::atomic<unsigned> sotr::profiling;
void sotr::profileEffect(VkCommandBuffer,const char*) {}

struct V { double x{},y{},z{}; };
V operator+(V a,V b) { return {a.x+b.x,a.y+b.y,a.z+b.z}; }
V operator-(V a,V b) { return {a.x-b.x,a.y-b.y,a.z-b.z}; }
V operator*(V a,V b) { return {a.x*b.x,a.y*b.y,a.z*b.z}; }
V operator*(V a,double s) { return {a.x*s,a.y*s,a.z*s}; }
double dot(V a,V b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
V cross(V a,V b) { return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x}; }
double length(V a) { return std::sqrt(dot(a,a)); }
V unit(V a) { return a*(1/length(a)); }

std::mt19937 bits(1); // Its raw numbers are the same everywhere, unlike the distributions.
double rnd(double lo=0,double hi=1) { return lo+(hi-lo)*(bits()/4294967296.0); }
V around(double size) { return {rnd(-size,size),rnd(-size,size),rnd(-size,size)}; }

// View space in cm. Light space: x and y across, z towards the sun, around the middle of the scene.
constexpr int pixels=64, cascades=2;
constexpr double nearPlane=10,halfTan=0.5,depthRange=24000,solarTan=0.0121847; // tan(0.69813168 degrees)
constexpr double width[cascades]{800,4000};
double ground[cascades]{0.5,0.5}; // Where the middle lies between the ends of each projection.
const V sunward=unit({0.3,0.8,-0.5}),across=unit(cross(sunward,{0,0,1})),along=cross(sunward,across),middle{0,0,400};
const V lampAt{60,220,420},lampAxis=unit({60,220,0});
constexpr double lampRange=2000,lampSlope=0.02,lampCone[3]{2,-0.6,20};
V toLight(V v) { v=v-middle;return {dot(across,v),dot(along,v),dot(sunward,v)}; }
V fromLight(V l) { return middle+across*l.x+along*l.y+sunward*l.z; }
V toClip(V l,int cascade) { return {l.x*2/width[cascade],l.y*2/width[cascade],l.z/depthRange+ground[cascade]}; }

enum Fate { Any, Dropped };
struct Triangle { V p[3];Fate fate=Any; }; // Light space.
std::vector<V> receivers;                  // View space.
double lowest=1e9;                         // Of all receivers, towards the sun.

// How far out in a projection, 1 at its border.
double edgeAcross(V l,int cascade,double size=0) { return (std::max(std::abs(l.x),std::abs(l.y))+size)*2/width[cascade]; }
double edge(V l,int cascade,double size=0) {
    return std::max(edgeAcross(l,cascade,size),std::abs(toClip(l,cascade).z-0.5)*2+size*2/depthRange);
}
// Solids are only hit from the front, as in the ray passes.
bool faces(const Triangle& t,int cascade,V direction) {
    const auto a=toClip(t.p[0],cascade);
    const auto n=cross(toClip(t.p[1],cascade)-a,toClip(t.p[2],cascade)-a),origin=toClip({},cascade);
    return dot(n,toClip(direction,cascade)-origin)<0;
}
// Is one of these points of the triangle inside a cone of rays from a receiver?
bool seen(const Triangle& t,int cascade,bool solid,bool lamp) {
    constexpr double weights[][2]{{0,0},{1,0},{0,1},{.5,0},{0,.5},{.5,.5},{.33,.33}};
    for(const auto view:receivers) {
        V from=toLight(view),to{},towards{0,0,1};
        double limit=1e9,slope=solarTan,first,second; // Edges in both projections.
        bool fades;
        if(lamp) {
            to=toLight(lampAt);
            limit=length(to-from);towards=unit(to-from);slope=lampSlope;
            const auto cosine=dot(unit(lampAt-view),lampAxis);
            if(limit>lampRange || cosine*limit<lampCone[2] || cosine*lampCone[0]+lampCone[1]<0)continue;
            first=std::max(edge(from,0),edge(to,0,slope*limit));second=std::max(edge(from,1),edge(to,1,slope*limit));
            fades=first>0.91;
        } else {
            const auto receiver=from;
            const double bias=2+std::pow(view.z/250,1.1);
            from=toLight(view+unit(sunward*0.7+V{0,0,-0.3})*bias);
            first=std::max(edge(receiver,0),edge(from,0));second=std::max(edge(receiver,1),edge(from,1));
            fades=first>0.96 || edgeAcross(from,0)>0.81;
        }
        // The second projection helps where the first one ends or fades out.
        if(cascade==0?first>=1:second>=1 || !fades)continue;
        for(const auto& w:weights) {
            const auto way=t.p[0]+(t.p[1]-t.p[0])*w[0]+(t.p[2]-t.p[0])*w[1]-from;
            const double far=dot(way,towards);
            // Written so that the NaN of an unused triangle is never inside.
            if(far>1 && far<0.98*limit && length(way-towards*far)<0.998*slope*far && (!solid || faces(t,cascade,way)))return true;
        }
    }
    return false;
}

std::vector<Triangle> scene() {
    std::vector<Triangle> out;
    const auto add=[&](V a,V b,V c,Fate fate=Any) { out.push_back({{a,b,c},fate}); };
    const auto pick=[&] { return receivers[bits()%receivers.size()]; };
    // Corners at the rim of a cone, the rest outside of it. Up to far above the projection,
    // and many where the widening of the tiles ends.
    for(int i=0;i<700;++i) {
        const double height=i%3==0?rnd(20,3000):i%3==1?rnd(3000,20000):rnd(10000,12500),radius=height*solarTan*rnd(0.8,1.3),angle=rnd(0,6.2831853);
        const V out{std::cos(angle),std::sin(angle),0},a=toLight(pick())+out*radius+V{0,0,height};
        const V side{-out.y,out.x,0};
        const double size=rnd(1,40);
        add(a,a+out*size+side*rnd(-size,size)+V{0,0,rnd(-size,size)},a+out*size+side*rnd(-size,size));
    }
    for(int i=0;i<500;++i) {
        const auto from=toLight(pick()),to=toLight(lampAt);
        const double t=rnd(0.05,0.95),away=length(to-from);
        const V out=unit(cross(to-from,around(1))),a=from+(to-from)*t+out*(away*t*lampSlope*rnd(0.8,1.5));
        const double size=rnd(1,30);
        add(a,a+out*size+around(size/2),a+out*size+around(size/2));
    }
    for(int i=0;i<100;++i) { // Edge-on for the sun.
        const auto a=toLight(pick())+V{rnd(-8,8),rnd(-8,8),rnd(5,500)};
        add(a,a+V{0,0,rnd(5,3000)},a+V{rnd(-50,50),rnd(-50,50),rnd(0,100)});
    }
    for(int i=0;i<40;++i) { // Larger than a coarse tile, up to the whole projection.
        const auto a=toLight(pick())+V{0,0,rnd(50,3000)};
        const double size=rnd(100,3000);
        add(a+around(size),a+around(size),a+around(size));
    }
    for(int i=0;i<160;++i) { // Under every receiver, or beside the whole scene. Out of the lamp's reach too.
        const V a=i%2?V{rnd(-2000,2000),rnd(-2000,2000),lowest-rnd(2000,8000)}:
                      V{(i%4?1:-1)*rnd(5000,9000),rnd(-3000,3000),lowest+rnd(-500,1000)};
        add(a,a+around(50),a+around(50),Dropped);
    }
    const double nan=std::nan("");
    add({nan,nan,nan},{nan,nan,nan},{nan,nan,nan},Dropped); // An unused part of a capture.
    std::shuffle(out.begin(),out.end(),bits);
    return out;
}

struct Gpu {
    Device d{};
    VkQueue queue;
    VkCommandBuffer cb;
    Gpu() {
        NEED(volkInitialize()==VK_SUCCESS);
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion=VK_API_VERSION_1_2;
        VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        instance.pApplicationInfo=&app;
        NEED(vkCreateInstance(&instance,nullptr,&d.instance)==VK_SUCCESS);
        volkLoadInstance(d.instance);
        uint32_t count=1;
        NEED(vkEnumeratePhysicalDevices(d.instance,&count,&d.physical)>=0 && count);
        VkPhysicalDeviceProperties version;
        vkGetPhysicalDeviceProperties(d.physical,&version);
        NEED(version.apiVersion>=VK_API_VERSION_1_2);
        VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&subgroup};
        vkGetPhysicalDeviceProperties2(d.physical,&props);
        NEED(subgroup.supportedStages&VK_SHADER_STAGE_COMPUTE_BIT && subgroup.supportedOperations&VK_SUBGROUP_FEATURE_BALLOT_BIT);
        VkQueueFamilyProperties family;
        vkGetPhysicalDeviceQueueFamilyProperties(d.physical,&(count=1),&family);
        NEED(family.queueFlags&VK_QUEUE_GRAPHICS_BIT && family.queueFlags&VK_QUEUE_COMPUTE_BIT);
        const float priority=1;
        const char* push=VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
        VkDeviceQueueCreateInfo queues{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,nullptr,0,0,1,&priority};
        VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,nullptr,0,1,&queues,0,nullptr,1,&push};
        NEED(vkCreateDevice(d.physical,&device,nullptr,&d.device)==VK_SUCCESS);
        std::printf("%s\n",version.deviceName);
        volkLoadDevice(d.device);
        vkGetDeviceQueue(d.device,0,0,&queue);
        VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,nullptr,VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
        VkCommandPool commands;
        CHECK(vkCreateCommandPool(d.device,&pool,nullptr,&commands)==VK_SUCCESS);
        VkCommandBufferAllocateInfo buffers{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,nullptr,commands,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
        CHECK(vkAllocateCommandBuffers(d.device,&buffers,&cb)==VK_SUCCESS);
    }
    VkDeviceMemory allocate(VkMemoryRequirements needs,VkMemoryPropertyFlags wanted) {
        VkPhysicalDeviceMemoryProperties memory;
        vkGetPhysicalDeviceMemoryProperties(d.physical,&memory);
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,needs.size};
        while(!(needs.memoryTypeBits>>info.memoryTypeIndex&1) || (memory.memoryTypes[info.memoryTypeIndex].propertyFlags&wanted)!=wanted)
            CHECK(++info.memoryTypeIndex<memory.memoryTypeCount);
        VkDeviceMemory out;
        CHECK(vkAllocateMemory(d.device,&info,nullptr,&out)==VK_SUCCESS);
        return out;
    }
    template<class F> void run(F record) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        CHECK(vkBeginCommandBuffer(cb,&begin)==VK_SUCCESS);
        record();
        barrier(cb,computeWrite|transferWrite,hostRead|computeRead|computeWrite|transferWrite);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount=1;submit.pCommandBuffers=&cb;
        CHECK(vkEndCommandBuffer(cb)==VK_SUCCESS && vkQueueSubmit(queue,1,&submit,{})==VK_SUCCESS && vkQueueWaitIdle(queue)==VK_SUCCESS);
    }
};

int main() {
    constexpr uint32_t frameRow=128,depthRow=256,drawRow=1280,captureRow=2048; // In rows of 16 bytes.
    constexpr uint32_t streams[]{0,1,4,5}; // Solids of both projections, then cutouts.
    std::vector<float> depth(pixels*pixels); // Reversed: zero is the sky.
    while(receivers.size()<24) {
        const auto pixel=bits()%depth.size();
        const double z=150*std::exp(rnd(0,2.8));
        if(depth[pixel])continue;
        depth[pixel]=float(nearPlane/z);
        receivers.push_back({((pixel%pixels+0.5)/pixels*2-1)*halfTan*z,((pixel/pixels+0.5)/pixels*2-1)*halfTan*z,z});
        lowest=std::min(lowest,toLight(receivers.back()).z);
    }
    const auto triangles=scene();
    const auto n=uint32_t(triangles.size());
    const uint32_t solidRows=6*n,cutoutRows=12*n+6,culledRow=captureRow+(18*n+15)/16*16,rows=culledRow+solidRows+cutoutRows;
    Gpu gpu;
    const auto device=gpu.d.device;

    struct Row { float v[4]; };
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size=rows*sizeof(Row);
    info.usage=VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer;
    CHECK(vkCreateBuffer(device,&info,nullptr,&buffer)==VK_SUCCESS);
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,nullptr,0,VK_IMAGE_TYPE_2D,VK_FORMAT_D32_SFLOAT,{pixels,pixels,1},1,1,
                            VK_SAMPLE_COUNT_1_BIT,VK_IMAGE_TILING_OPTIMAL,VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
    ShadowFrame sun{};
    sun.depth.size={pixels,pixels};
    CHECK(vkCreateImage(device,&image,nullptr,&sun.depth.image)==VK_SUCCESS);
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(device,buffer,&needs);
    const auto memory=gpu.allocate(needs,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkGetImageMemoryRequirements(device,sun.depth.image,&needs);
    CHECK(vkBindBufferMemory(device,buffer,memory,0)==VK_SUCCESS);
    CHECK(vkBindImageMemory(device,sun.depth.image,gpu.allocate(needs,0),0)==VK_SUCCESS);
    Row* data;
    CHECK(vkMapMemory(device,memory,0,VK_WHOLE_SIZE,0,reinterpret_cast<void**>(&data))==VK_SUCCESS);
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,nullptr,0,sun.depth.image,VK_IMAGE_VIEW_TYPE_2D,VK_FORMAT_D32_SFLOAT,{},
                               {VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1}};
    CHECK(vkCreateImageView(device,&view,nullptr,&sun.depth.view)==VK_SUCCESS);

    // The game's constants, as far as the shader reads them.
    std::memset(data,0,captureRow*sizeof(Row));
    const auto put=[&](int row,V v,double w=0) { data[row]={{float(v.x),float(v.y),float(v.z),float(w)}}; };
    const V axis[]{{1,0,0},{0,1,0},{0,0,1}},world[]{unit({0.8,0.6,0}),unit({-0.36,0.48,0.8}),unit({0.48,-0.64,0.6})},eye{12000,-17000,-2300};
    const auto toWorld=[&](V v) { return world[0]*v.x+world[1]*v.y+world[2]*v.z; };
    put(17,{2*halfTan,2*halfTan,-halfTan},-halfTan);
    put(18,{1/nearPlane,0,0});
    put(42,{0,0,1./pixels},1./pixels);
    put(63,eye);
    const V scale{1/width[1],-1/width[1],1/depthRange},base=toLight({});
    for(int i=0;i<3;++i) {
        const auto l=toLight(axis[i])-base;
        put(51+i,l*0.001); // The first projection scales a common one.
        put(55+i,l*scale);
        put(79+i,world[i]);
    }
    put(54,base*0.001);
    put(58,base*scale+V{0.5,0.5,ground[1]});
    put(48,{1000/width[0],-1000/width[0],1000/depthRange},0.8);
    const uint32_t last=cascades-1;
    std::memcpy(&data[93].v[1],&last,4);
    std::memcpy(data+depthRow,depth.data(),depth.size()*sizeof(float));
    Lamp lamp;
    const auto fill=[](float (&out)[3],V v) { out[0]=float(v.x);out[1]=float(v.y);out[2]=float(v.z); };
    fill(lamp.position,eye+toWorld(lampAt));
    fill(lamp.axis,toWorld(lampAxis));
    fill(lamp.cone,{lampCone[0],lampCone[1],lampCone[2]});
    lamp.range=lampRange;lamp.slope=lampSlope;lamp.known=1;

    // The material table: 2044 block ranges, the complete marks, then where each draw ends.
    auto* table=reinterpret_cast<uint32_t*>(data+drawRow);
    const uint32_t ends[]{7,40,41,n,n+300,2*n};
    std::fill_n(table,2044,uint32_t(std::size(ends)-1)<<16);
    for(size_t i=0;i<std::size(ends);++i)table[2048+4*i]=ends[i];
    // Each copy can be traced to its source: solids by the unused fourth value, cutouts by a texture coordinate.
    CulledStream plan[8]{};
    const auto place=[&](double middleDepth) {
        ground[0]=middleDepth;
        put(49,{0.5,0.5,ground[0]},0.8);
        uint32_t row=captureRow;
        for(const auto s:streams) {
            const uint32_t size=s<4?1:2;
            plan[s]={n,row-captureRow,s==5?n:0};
            for(uint32_t i=0;i<n;++i)
                for(const auto& p:triangles[i].p) {
                    put(row,toClip(p,s%4),i);
                    if(size==2)put(row+1,{double(i),1,2},3);
                    row+=size;
                }
        }
    };
    const VkDeviceSize step=sizeof(Row);
    sun.constants[0]={buffer,0,94*step};
    sun.constants[1]={buffer,frameRow*step,12*step};
    sun.compare=VK_COMPARE_OP_GREATER;
    sun.tracedLayers=sun.completeLayers=(1u<<cascades)-1;
    const CullTarget target{buffer,captureRow*step,18*n*step,culledRow*step,(solidRows+cutoutRows)*step,{buffer,drawRow*step,(captureRow-drawRow)*step}};
    gpu.run([&] {
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1};
        const auto begin=imageBarrier(sun.depth.image,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,untouched,transferWrite,range);
        const auto end=imageBarrier(sun.depth.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,transferWrite,computeRead,range);
        const VkBufferImageCopy copy{depthRow*step,0,0,{VK_IMAGE_ASPECT_DEPTH_BIT,0,0,1},{},{pixels,pixels,1}};
        barrier(gpu.cb,{},{&begin,1});
        vkCmdCopyBufferToImage(gpu.cb,buffer,sun.depth.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
        barrier(gpu.cb,{},{&end,1});
    });

    std::vector<bool> kept(n);
    uint32_t survivors=0;
    // Which triangles are in the copy? Behind them only inactive ones, behind the reserve nothing new.
    const auto check=[&](uint32_t s) {
        const uint32_t size=s<4?1:2;
        const auto* copy=data+culledRow+plan[s].target;
        kept.assign(n,false);
        survivors=0;
        for(uint32_t i=0;i<plan[s].reserved;++i,copy+=3*size) {
            if(std::isnan(copy->v[0]))continue;
            CHECK(survivors==i); // No gaps.
            ++survivors;
            const auto id=uint32_t(size==1?copy->v[3]:copy[1].v[0]);
            CHECK(id<n && !kept[id]);
            kept[id]=true;
            const auto* source=data+captureRow+plan[s].first+id*3*size;
            for(uint32_t k=0;k<3*size;++k)CHECK(!std::memcmp(copy+k,source+k,k==0 && size==2?12:16));
            uint32_t material;
            std::memcpy(&material,&copy->v[3],4);
            if(size==2)CHECK(material==uint32_t(std::upper_bound(ends,std::end(ends),plan[s].primitive+id)-ends));
        }
    };
    uint64_t frame=0;
    const auto cull=[&](const auto& change) {
        std::fill_n(table+2044,4,0u);
        for(uint32_t k=0;k<cascades;++k)table[2044+k]=1u<<k;
        std::memset(data+culledRow,0,(solidRows+cutoutRows)*step);
        for(auto& stream:plan)stream.reserved=stream.target=0;
        CHECK(planCulling(gpu.d,++frame,plan,solidRows+cutoutRows,solidRows%6));
        change();
        gpu.run([&] { cullCasters(gpu.cb,frame,sun,target,plan,uint32_t(std::size(ends))); });
    };
    // The tiles have to widen most for receivers at the lower end of a projection.
    double floor=1e9;
    for(const auto v:receivers)if(edgeAcross(toLight(v),0)<0.95)floor=std::min(floor,toLight(v).z);
    for(const bool lit:{false,true}) {
        place(lit?0.5:0.003-floor/depthRange);
        if(lit)noteLamp(frame,lamp);
        cull([] {}); // The first frame only counts.
        for(const auto s:streams)CHECK(!plan[s].reserved);
        if(lit)noteLamp(frame,lamp);
        cull([] {});
        CHECK(coversLamp(lamp)==lit);
        uint32_t counts[8]{};
        for(const auto s:streams) {
            CHECK(plan[s].reserved);
            check(s);
            counts[s]=survivors;
            uint32_t needed=0,byLamp=0,lost=0,useless=0;
            for(uint32_t i=0;i<n;++i) {
                const auto& t=triangles[i];
                const bool bySun=seen(t,s%4,s<4,false),sees=bySun || (lit && seen(t,s%4,s<4,true));
                CHECK(!sees || t.fate!=Dropped);
                needed+=sees;
                byLamp+=sees && !bySun;
                lost+=sees && !kept[i];
                useless+=t.fate==Dropped && kept[i];
            }
            std::printf("%s, %s %u: %u of %u kept, %u needed, %u by the lamp only, %u lost, %u useless\n",lit?"sun and lamp":"sun",s<4?"solids":"cutouts",s%4,survivors,n,needed,byLamp,lost,useless);
            CHECK(needed>50 && (!lit || byLamp>5) && !lost && !useless);
        }
        CHECK(table[2044]==1 && table[2045]==2);
        // Too little room: only then the marks go. A lamp may use any later projection too.
        cull([&] { plan[0].reserved=counts[0]-1; });
        check(0);
        CHECK(survivors==plan[0].reserved && data[culledRow+plan[0].target+3*survivors].v[3]==0);
        CHECK(table[2044]==0 && table[2045]==(lit?0u:2u));
    }
    // The device goes with the process.
}
