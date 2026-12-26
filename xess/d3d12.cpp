#define INITGUID // This file holds the interface numbers.
#include "d3d12.hpp"
#include "dxgi.hpp"

#include <vkd3d_core_interface.h>
#include <vkd3d_device_vkd3d_ext.h>

#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <link.h>
#include <unistd.h>
#include <mutex>
#include <vector>

namespace sotr {
namespace {
IVKD3DCoreInterface* core;
MSABI HRESULT D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc, D3D_ROOT_SIGNATURE_VERSION version, ID3DBlob** blob, ID3DBlob** error) {
    return core->SerializeRootSignature(desc, version, blob, error);
}
MSABI HRESULT D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, ID3DBlob** blob, ID3DBlob** error) {
    return core->SerializeVersionedRootSignature(desc, blob, error);
}
const host::Export exports[] = {
    {"D3D12SerializeRootSignature", reinterpret_cast<void*>(D3D12SerializeRootSignature)},
    {"D3D12SerializeVersionedRootSignature", reinterpret_cast<void*>(D3D12SerializeVersionedRootSignature)},
    {"CreateDXGIFactory1", reinterpret_cast<void*>(CreateDXGIFactory1)},
};

// ---- Vulkan as vkd3d-proton sees it: the driver itself, with only the game's GPU, and shareable memory.
std::mutex creating;
PFN_vkGetInstanceProcAddr driver;
PFN_vkCreateDevice driverCreateDevice;
uint8_t gameUuid[VK_UUID_SIZE], gameDriver[VK_UUID_SIZE];

template <class F> F driverProc(VkInstance instance, const char* name) { return reinterpret_cast<F>(driver(instance, name)); }

VKAPI_ATTR VkResult VKAPI_CALL enumerateGamesGpu(VkInstance instance, uint32_t* count, VkPhysicalDevice* out) {
    const auto enumerate = driverProc<PFN_vkEnumeratePhysicalDevices>(instance, "vkEnumeratePhysicalDevices");
    const auto properties = driverProc<PFN_vkGetPhysicalDeviceProperties2>(instance, "vkGetPhysicalDeviceProperties2");
    uint32_t n = 0;
    if (auto result = enumerate(instance, &n, nullptr)) return result;
    std::vector<VkPhysicalDevice> all(n);
    if (auto result = enumerate(instance, &n, all.data()); result < 0) return result;
    const auto other = [&](VkPhysicalDevice gpu) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        properties(gpu, &p);
        return std::memcmp(id.deviceUUID, gameUuid, VK_UUID_SIZE) || std::memcmp(id.driverUUID, gameDriver, VK_UUID_SIZE);
    };
    const auto found = std::find_if_not(all.begin(), all.begin() + n, other);
    const uint32_t matches = found != all.begin() + n;
    if (out && *count && matches) *out = *found;
    *count = out ? std::min(*count, matches) : matches;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL createSharingDevice(VkPhysicalDevice gpu, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* device) {
    std::vector<const char*> names(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
    for (const char* wanted : {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME})
        if (std::none_of(names.begin(), names.end(), [&](auto name) { return !std::strcmp(name, wanted); })) names.push_back(wanted);
    auto more = *info;
    more.enabledExtensionCount = uint32_t(names.size());
    more.ppEnabledExtensionNames = names.data();
    return driverCreateDevice(gpu, &more, allocator, device);
}
// vkd3d-proton puts direct queues where graphics and compute are, so with `aside` only the compute family claims that.
bool aside;
PFN_vkGetPhysicalDeviceQueueFamilyProperties driverQueues;
VKAPI_ATTR void VKAPI_CALL queuesBesideTheGames(VkPhysicalDevice gpu, uint32_t* count, VkQueueFamilyProperties* out) {
    driverQueues(gpu, count, out);
    if (!out || !aside) return;
    const auto compute = std::find_if(out, out + *count, [](auto& f) { return (f.queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == VK_QUEUE_COMPUTE_BIT; });
    if (compute == out + *count) return;
    for (auto f = out; f != out + *count; f++)
        if (f->queueFlags & VK_QUEUE_GRAPHICS_BIT) f->queueFlags = 0;
    compute->queueFlags |= VK_QUEUE_GRAPHICS_BIT;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gamesDriverProc(VkInstance instance, const char* name) {
    if (!std::strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties")) {
        driverQueues = driverProc<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(instance, name);
        return reinterpret_cast<PFN_vkVoidFunction>(queuesBesideTheGames);
    }
    if (!std::strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(gamesDriverProc);
    if (!std::strcmp(name, "vkEnumeratePhysicalDevices")) return reinterpret_cast<PFN_vkVoidFunction>(enumerateGamesGpu);
    if (!std::strcmp(name, "vkCreateDevice")) {
        driverCreateDevice = driverProc<PFN_vkCreateDevice>(instance, name);
        return reinterpret_cast<PFN_vkVoidFunction>(createSharingDevice);
    }
    return driver(instance, name);
}
// The Vulkan loader has already brought the game's driver into the process.
std::vector<PFN_vkGetInstanceProcAddr> loadedDrivers() {
    std::vector<PFN_vkGetInstanceProcAddr> found;
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* out) {
        void* library = *info->dlpi_name ? dlopen(info->dlpi_name, RTLD_NOW | RTLD_NOLOAD) : nullptr;
        if (!library) return 0;
        Dl_info owner;
        // dlsym also finds what a library merely links to.
        if (void* proc = dlsym(library, "vk_icdGetInstanceProcAddr"); proc && dladdr(proc, &owner) && !std::strcmp(owner.dli_fname, info->dlpi_name))
            static_cast<decltype(found)*>(out)->push_back(reinterpret_cast<PFN_vkGetInstanceProcAddr>(proc)); // Stays loaded, also once the game's instance is gone.
        else dlclose(library);
        return 0;
    }, &found);
    return found;
}
bool loadCore(const char* library, std::string& why) {
    if (core) return true;
    void* handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!handle) return why = dlerror(), false;
    const auto get = reinterpret_cast<HRESULT(MSABI*)(const IID&, const IID&, void**)>(dlsym(handle, "D3D12GetInterface"));
    const auto setVulkan = reinterpret_cast<void (*)(PFN_vkGetInstanceProcAddr)>(dlsym(handle, "vkd3d_proton_set_vulkan"));
    if (!get || !setVulkan) return why = "Not our build of vkd3d-proton: " + std::string(library), dlclose(handle), false;
    setVulkan(gamesDriverProc);
    if (FAILED(get(CLSID_VKD3DCore, __uuidof(IVKD3DCoreInterface), reinterpret_cast<void**>(&core)))) return why = "vkd3d-proton has no core interface", false;
    host::provide(exports);
    return true;
}
} // namespace

#define SOTR_CALLS(X) X(vkCreateImage) X(vkDestroyImage) X(vkCreateImageView) X(vkDestroyImageView) X(vkGetImageMemoryRequirements) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) X(vkGetMemoryFdKHR) X(vkCreateSemaphore) X(vkDestroySemaphore) \
    X(vkGetSemaphoreFdKHR) X(vkImportSemaphoreFdKHR) X(vkQueueSubmit)
struct D3d12::Calls {
    VkDevice device{};
#define X(name) PFN_##name name{};
    SOTR_CALLS(X)
#undef X
    const char* load(PFN_vkGetDeviceProcAddr get, VkDevice from) { // The first one that is missing.
        device = from;
#define X(name) if (!(name = reinterpret_cast<PFN_##name>(get(from, #name)))) return #name;
        SOTR_CALLS(X)
#undef X
        return nullptr;
    }
};

std::unique_ptr<D3d12> D3d12::create(const Device& game, const char* library, std::string& why, bool computeOnly) {
    std::lock_guard one(creating);
    aside = computeOnly;
    if (!loadCore(library, why)) return nullptr;
    const auto gameProc = [&]<class F>(F& f, const char* name) { f = reinterpret_cast<F>(game.instanceProc(game.instance, name)); };
    PFN_vkGetPhysicalDeviceProperties2 properties;
    PFN_vkGetPhysicalDeviceMemoryProperties memory;
    gameProc(properties, "vkGetPhysicalDeviceProperties2");
    gameProc(memory, "vkGetPhysicalDeviceMemoryProperties");
    if (!properties || !memory) return why = "The game's Vulkan is too old", nullptr;
    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 gpu{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    properties(game.physical, &gpu);
    std::memcpy(gameUuid, id.deviceUUID, VK_UUID_SIZE);
    std::memcpy(gameDriver, id.driverUUID, VK_UUID_SIZE);

    std::unique_ptr<D3d12> self(new D3d12);
    memory(game.physical, &self->memoryTypes);
    self->ours = std::make_unique<Calls>();
    self->games = std::make_unique<Calls>();
    if (auto missing = self->games->load(game.deviceProc, game.device)) return why = std::string("The game's device has no ") + missing, nullptr;

    HRESULT result = E_FAIL;
    for (auto candidate : loadedDrivers()) {
        driver = candidate;
        if (SUCCEEDED(result = core->CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_OUT(self->d3d)))) break;
    }
    if (FAILED(result)) return why = "vkd3d-proton cannot use this GPU or driver", nullptr;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    if (FAILED(self->d3d->QueryInterface(IID_OUT(self->interop))) || FAILED(self->d3d->QueryInterface(IID_OUT(self->extended))) ||
        FAILED(self->interop->GetVulkanHandles(&instance, &physical, &device)))
        return why = "vkd3d-proton does not share its Vulkan device", nullptr;
    if (auto missing = self->ours->load(driverProc<PFN_vkGetDeviceProcAddr>(instance, "vkGetDeviceProcAddr"), device))
        return why = std::string("The driver has no ") + missing, nullptr;

    DXGI_ADAPTER_DESC adapter{};
    std::copy_n(gpu.properties.deviceName, std::min<size_t>(std::strlen(gpu.properties.deviceName), 127), adapter.Description);
    adapter.VendorId = gpu.properties.vendorID;
    adapter.DeviceId = gpu.properties.deviceID;
    for (uint32_t i = 0; i < self->memoryTypes.memoryHeapCount; i++) {
        const auto& heap = self->memoryTypes.memoryHeaps[i];
        auto& total = heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? adapter.DedicatedVideoMemory : adapter.SharedSystemMemory;
        total = std::max<SIZE_T>(total, heap.size);
    }
    self->d3d->GetAdapterLuid(&adapter.AdapterLuid);
    describeAdapter(adapter);
    return self;
}
D3d12::~D3d12() = default;

bool D3d12::share(Picture& out, VkFormat format, DXGI_FORMAT same, VkExtent2D size, VkImageUsageFlags more) {
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format;
    image.extent = {size.width, size.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | more;
    out.image = {VK_NULL_HANDLE, VK_NULL_HANDLE, size, format, VK_IMAGE_LAYOUT_UNDEFINED};
    if (ours->vkCreateImage(ours->device, &image, nullptr, &out.twin) || games->vkCreateImage(games->device, &image, nullptr, &out.image.image)) return false;

    VkMemoryRequirements need;
    ours->vkGetImageMemoryRequirements(ours->device, out.twin, &need);
    uint32_t type = 0;
    while (type < memoryTypes.memoryTypeCount &&
           !(need.memoryTypeBits >> type & 1 && memoryTypes.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type++;
    if (type == memoryTypes.memoryTypeCount) return false;
    VkExportMemoryAllocateInfo exporting{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &exporting, out.twin};
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &dedicated, need.size, type};
    if (ours->vkAllocateMemory(ours->device, &allocation, nullptr, &out.twinMemory) ||
        ours->vkBindImageMemory(ours->device, out.twin, out.twinMemory, 0)) return false;
    VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, out.twinMemory, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    int fd = -1;
    if (ours->vkGetMemoryFdKHR(ours->device, &get, &fd)) return false;
    VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, fd};
    dedicated.pNext = &import;
    dedicated.image = out.image.image;
    if (games->vkAllocateMemory(games->device, &allocation, nullptr, &out.memory)) return close(fd), false; // Success takes the descriptor.
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out.image.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (games->vkBindImageMemory(games->device, out.image.image, out.memory, 0) ||
        games->vkCreateImageView(games->device, &view, nullptr, &out.image.view)) return false;

    D3D12_RESOURCE_DESC1 desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = size.width;
    desc.Height = size.height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = same;
    desc.SampleDesc.Count = 1;
    if (more & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(extended->CreateResourceFromBorrowedHandle(&desc, reinterpret_cast<uint64_t>(out.twin), out.resource.put()))) return false;
    interop->GetVulkanImageLayout(out.resource.get(), D3D12_RESOURCE_STATE_COMMON, &out.image.layout);
    return true;
}
void D3d12::destroy(Picture& p) {
    p.resource.reset();
    games->vkDestroyImageView(games->device, p.image.view, nullptr);
    games->vkDestroyImage(games->device, p.image.image, nullptr);
    games->vkFreeMemory(games->device, p.memory, nullptr);
    ours->vkDestroyImage(ours->device, p.twin, nullptr);
    ours->vkFreeMemory(ours->device, p.twinMemory, nullptr);
    p = {};
}

bool D3d12::share(Timeline& out) {
    VkExportSemaphoreCreateInfo exporting{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, &exporting, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
    if (ours->vkCreateSemaphore(ours->device, &info, nullptr, &out.twin)) return false;
    VkSemaphoreGetFdInfoKHR get{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, out.twin, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT};
    int fd = -1;
    if (ours->vkGetSemaphoreFdKHR(ours->device, &get, &fd)) return false;
    type.pNext = nullptr;
    VkImportSemaphoreFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
    import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    import.fd = fd;
    if (!games->vkCreateSemaphore(games->device, &info, nullptr, &out.game)) {
        import.semaphore = out.game;
        if (!games->vkImportSemaphoreFdKHR(games->device, &import)) return true;
    }
    return close(fd), false;
}
void D3d12::destroy(Timeline& t) {
    games->vkDestroySemaphore(games->device, t.game, nullptr);
    ours->vkDestroySemaphore(ours->device, t.twin, nullptr);
    t = {};
}

bool D3d12::submit(ID3D12CommandQueue* queue, const VkSubmitInfo& info) {
    VkQueue vk;
    uint32_t family;
    if (FAILED(interop->GetVulkanQueueInfo(queue, &vk, &family)) || FAILED(interop->LockCommandQueue(queue))) return false;
    const auto result = ours->vkQueueSubmit(vk, 1, &info, VK_NULL_HANDLE);
    interop->UnlockCommandQueue(queue);
    return !result;
}
bool D3d12::wait(ID3D12CommandQueue* queue, const Timeline& t, uint64_t value) {
    const VkPipelineStageFlags everything = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 1, &value};
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline, 1, &t.twin, &everything};
    return submit(queue, info);
}
bool D3d12::signal(ID3D12CommandQueue* queue, const Timeline& t, uint64_t value) {
    VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 0, nullptr, 1, &value};
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
    info.signalSemaphoreCount = 1;
    info.pSignalSemaphores = &t.twin;
    return submit(queue, info);
}
} // namespace sotr
