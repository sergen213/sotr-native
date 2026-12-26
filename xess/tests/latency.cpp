#include "../latency.hpp"

#include <cstdio>
#include <cstring>

// Without Intel's DLL everything says no, and nothing crashes.
int main() {
    int failures = 0;
    const auto check = [&](bool good, const char* what) { if (!good) ++failures, std::printf("FAILED: %s\n", what); };
    sotr::Xell xell;
    sotr::Xell::Report reports[sotr::Xell::reportCount];
    bool low = true;
    uint32_t limit = 1;
    check(!sotr::Xell::load("/nowhere"), "a missing DLL is no DLL");
    check(xell.create(nullptr) < 0 && !xell.context(), "no context without the DLL");
    check(std::strlen(sotr::Xell::reason(xell.create(nullptr))), "a reason");
    check(xell.setMode(true, 16667) < 0 && xell.mode(low, limit) < 0 && !low && !limit, "no mode");
    check(xell.sleep(1) < 0 && xell.mark(1, sotr::Xell::Marker::SimulationStart) < 0 && xell.reports(reports) < 0, "no frames");
    xell.destroy();
    return failures;
}
