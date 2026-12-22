#pragma once
#include "render.hpp"

namespace sotr {
// Keep the SDK 2.4 API types separate from those of the FSR 3 backend.
class Fsr4 {
    void* context{};
public:
    Fsr4() = default;
    ~Fsr4();
    Fsr4(const Fsr4&) = delete;
    Fsr4& operator=(const Fsr4&) = delete;
    explicit operator bool() const { return context != nullptr; }
    int create(const Device&, VkExtent2D render, VkExtent2D display, bool lite);
    int dispatch(VkCommandBuffer, const TemporalFrame&, const Image& color, const Image& depth,
                 const Image& motion, const Image& output, float milliseconds, bool reset);
};
}
