#include "../completion.hpp"
#include <cstdio>
#include <cstdlib>
#include <map>

#define CHECK(x) do { if(!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::exit(1); } } while(0)
using namespace sotr;

// A queue that finishes a submission only when told to.
uint64_t counter, signalled;
uintptr_t handles;
unsigned submits;
std::map<VkFence,bool> fences;

VkResult submit(VkQueue,uint32_t count,const VkSubmitInfo* info,VkFence fence) {
    ++submits;
    if(count && info->pNext) {
        auto t=static_cast<const VkTimelineSemaphoreSubmitInfo*>(info->pNext);
        CHECK(t->signalSemaphoreValueCount==info->signalSemaphoreCount);
        const auto value=t->pSignalSemaphoreValues[info->signalSemaphoreCount-1];
        CHECK(value>signalled); // Must only grow.
        signalled=value;
    }
    if(fence) { CHECK(!fences[fence]);fences[fence]=false; }
    return VK_SUCCESS;
}
void finish() { counter=signalled;for(auto& f:fences)f.second=true; }

void check(bool timeline) {
    counter=signalled=0;fences.clear();
    openCompletion(VkDevice(1),timeline);
    CHECK(completed(0) && !completed(1) && waitFrame(1)==VK_NOT_READY);
    VkSemaphore presentable=VkSemaphore(uintptr_t(99));
    VkSubmitInfo scene{VK_STRUCTURE_TYPE_SUBMIT_INFO},copy=scene;
    copy.signalSemaphoreCount=1;copy.pSignalSemaphores=&presentable;
    for(uint64_t frame=1;frame<=200;++frame) {
        const auto use=frameValue(); // While recording this frame.
        CHECK(use>frame);
        submitPlain({},1,&scene,{});
        CHECK(!frameCovered());
        // The game passes a fence of its own, new here each time.
        submitPoint({},&copy,VkFence(++handles));
        CHECK(frameCovered()==timeline);
        const auto before=submits;
        if(!frameCovered())CHECK(submitFramePoint({})==VK_SUCCESS);
        CHECK(submits-before==(timeline?0u:1u));
        CHECK(endFrame()==frame);
        CHECK(!completed(frame) && !frameCovered());
        CHECK(completed(frame-1));
        finish();
        CHECK(completed(frame) && completed(frame/2) && !completed(use) && waitFrame(frame)==VK_SUCCESS);
    }
    // A generated pair's copy brings no fence, so it is a point in both modes.
    const auto old=lastPoint();
    submitPoint({},&copy,{});
    CHECK(lastPoint()==old+1 && frameCovered());
    submitPlain({},1,&scene,{}); // Submitted later: the point does not cover it.
    CHECK(!frameCovered());
    closeCompletion();
}

int main() {
    vkQueueSubmit=submit;
    vkCreateSemaphore=[](VkDevice,const VkSemaphoreCreateInfo*,const VkAllocationCallbacks*,VkSemaphore* s) { *s=VkSemaphore(++handles);return VK_SUCCESS; };
    vkDestroySemaphore=[](VkDevice,VkSemaphore,const VkAllocationCallbacks*) {};
    vkGetSemaphoreCounterValue=[](VkDevice,VkSemaphore,uint64_t* v) { *v=counter;return VK_SUCCESS; };
    vkWaitSemaphores=[](VkDevice,const VkSemaphoreWaitInfo* w,uint64_t) { return *w->pValues<=counter?VK_SUCCESS:VK_TIMEOUT; };
    vkCreateFence=[](VkDevice,const VkFenceCreateInfo*,const VkAllocationCallbacks*,VkFence* f) { *f=VkFence(++handles);return VK_SUCCESS; };
    vkDestroyFence=[](VkDevice,VkFence,const VkAllocationCallbacks*) {};
    vkResetFences=[](VkDevice,uint32_t,const VkFence* f) { fences[*f]=false;return VK_SUCCESS; };
    vkGetFenceStatus=[](VkDevice,VkFence f) { return fences[f]?VK_SUCCESS:VK_NOT_READY; };
    vkWaitForFences=[](VkDevice,uint32_t,const VkFence* f,VkBool32,uint64_t) { return fences[*f]?VK_SUCCESS:VK_TIMEOUT; };
    check(true);
    check(false);
}
