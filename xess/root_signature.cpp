#include "root_signature.hpp"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

// Written from the public format in DirectXShaderCompiler's DxilContainer.h and DxilRootSignature.h,
// and the structures of d3d12.h, which are the same with pointers for offsets.
namespace sotr {
namespace {
constexpr int ok = 0, invalid = int(0x80070057), noInterface = int(0x80004002);

struct Range { // As in the file up to version 1.0. Later ones have flags before the last number.
    uint32_t type, count, base, space, offset;
};
struct Sampler { // As in the file.
    uint32_t numbers[13];
};
struct Parameter {
    uint32_t type; // 0 a table, 1 constants, otherwise one descriptor.
    union {
        struct {
            uint32_t count;
            const Range* ranges;
        } table;
        uint32_t numbers[3];
    };
    uint32_t visibility;
};
struct Description {
    uint32_t parameterCount;
    const Parameter* parameters;
    uint32_t samplerCount;
    const Sampler* samplers;
    uint32_t flags;
};
static_assert(sizeof(Parameter) == 32 && offsetof(Parameter, visibility) == 24 && sizeof(Description) == 40);

struct Guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
    bool operator==(const Guid&) const = default;
};
constexpr Guid unknown{0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
constexpr Guid deserializer{0x34ab647b, 0x3cc8, 0x46ac, {0x84, 0x1b, 0xc0, 0x96, 0x56, 0x45, 0xc0, 0x46}};

struct Bytes {
    const uint8_t* data;
    size_t size;
    template <class T> bool read(T* out, uint64_t at, uint64_t count = 1) const {
        if (at > size || count > (size - at) / sizeof(T)) return false;
        if (count) std::memcpy(out, data + at, count * sizeof(T));
        return true;
    }
    Bytes part(const char* name) const { // Of a DXBC container.
        uint32_t magic{}, count{}, at{}, head[2];
        if (!read(&magic, 0) || std::memcmp(&magic, "DXBC", 4) || !read(&count, 28)) return {};
        for (uint64_t i = 0; i < count && read(&at, 32 + i * 4) && read(head, at, 2); ++i)
            if (!std::memcmp(head, name, 4)) return head[1] <= size - at - 8 ? Bytes{data + at + 8, head[1]} : Bytes{};
        return {};
    }
};

struct Deserializer final {
    // ID3D12RootSignatureDeserializer. The order is the binary interface.
    virtual MSABI int QueryInterface(const Guid& id, void** out) {
        *out = id == unknown || id == deserializer ? this : nullptr;
        if (!*out) return noInterface;
        ++references;
        return ok;
    }
    virtual MSABI uint32_t AddRef() { return ++references; }
    virtual MSABI uint32_t Release() {
        const uint32_t left = --references;
        if (!left) delete this;
        return left;
    }
    virtual MSABI const Description* GetRootSignatureDesc() { return &description; }

    std::atomic<uint32_t> references{1};
    Description description{};
    std::vector<Parameter> parameters;
    std::vector<Sampler> samplers;
    std::vector<std::vector<Range>> tables;

    bool parse(const Bytes& in) {
        uint32_t head[6]; // Version, parameters and their place, samplers and their place, flags.
        if (!in.read(head, 0, 6) || head[0] < 1 || head[0] > 2 || head[1] > in.size || head[3] > in.size) return false;
        parameters.resize(head[1]);
        tables.resize(head[1]);
        samplers.resize(head[3]);
        if (!in.read(samplers.data(), head[4], head[3])) return false;
        for (uint32_t i = 0; i < head[1]; ++i) {
            uint32_t entry[3], table[2]; // Type, visibility, place of the rest.
            if (!in.read(entry, head[2] + uint64_t(i) * sizeof(entry), 3)) return false;
            auto& p = parameters[i];
            p.type = entry[0];
            p.visibility = entry[1];
            if (p.type) {
                if (!in.read(p.numbers, entry[2], p.type == 1 ? 3 : 2)) return false;
                continue;
            }
            if (!in.read(table, entry[2], 2) || table[0] > in.size) return false;
            const size_t numbers = head[0] == 1 ? 5 : 6;
            for (uint32_t r = 0; r < table[0]; ++r) {
                uint32_t n[6];
                if (!in.read(n, table[1] + uint64_t(r) * numbers * 4, numbers)) return false;
                tables[i].push_back({n[0], n[1], n[2], n[3], n[numbers - 1]});
            }
            p.table = {table[0], tables[i].data()};
        }
        description = {head[1], parameters.data(), head[3], samplers.data(), head[5]};
        return true;
    }
};

MSABI int create(const void* data, size_t size, const Guid& id, void** out) {
    if (!out) return invalid;
    *out = nullptr;
    auto made = std::make_unique<Deserializer>();
    if (!data || !made->parse(Bytes{static_cast<const uint8_t*>(data), size}.part("RTS0"))) return invalid;
    const int result = made->QueryInterface(id, out);
    if (result == ok) made.release()->Release();
    return result;
}
} // namespace

std::span<const host::Export> rootSignatureExports() {
    static const host::Export table[]{{"D3D12CreateRootSignatureDeserializer", reinterpret_cast<void*>(create)}};
    return table;
}
} // namespace sotr
