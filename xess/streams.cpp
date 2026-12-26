#include "exceptions.hpp"

#include <vector>

namespace sotr::host {
std::span<const Export> threadExports(); // threads.cpp

std::span<const Export> streamExports() {
    static const auto table = [] {
        std::vector<Export> all;
        for (auto part : {threadExports()}) all.insert(all.end(), part.begin(), part.end());
        return all;
    }();
    return table;
}
} // namespace sotr::host
