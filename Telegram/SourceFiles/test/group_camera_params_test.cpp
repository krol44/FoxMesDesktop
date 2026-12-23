#include "tgcalls/group/GroupCameraParams.h"

#include <cassert>
#include <iostream>

int main() {
    auto camera = tgcalls::GroupCameraPolicy();
    const auto low = camera.encoding(true, 3, 0, 720);
    const auto medium = camera.encoding(true, 3, 1, 720);
    const auto full = camera.encoding(true, 3, 2, 720);
    assert(low.active && medium.active && full.active);
    assert(low.height == 180 && medium.height == 360 && full.height == 720);
    assert(low.fps == 15 && medium.fps == 30 && full.fps == 30);
    assert(low.maxBitrate + medium.maxBitrate + full.maxBitrate == 2950000);
    for (auto i = 0; i < 3; ++i) {
        assert(!camera.encoding(true, 3, i, 0).active);
        assert(camera.encoding(true, 3, i, 180).active == (i == 0));
        assert(camera.encoding(true, 3, i, 360).active == (i < 2));
        assert(camera.encoding(false, 3, i, 720).active == (i == 0));
    }
    assert(camera.encoding(false, 1, 0, 180).active);
    assert(camera.encoding(true, 1, 0, 720).height == 720);
    assert(camera.encoding(true, 2, 0, 180).active);
    for (auto i = 0; i < 3; ++i) camera.sample(true, 0, 20);
    assert(camera.cpuHeight() == 360);
    assert(!camera.encoding(true, 3, 2, 720).active);
    for (auto i = 0; i < 6; ++i) camera.sample(false, 95, 10);
    assert(camera.cpuHeight() == 180);
    for (auto i = 0; i < 3; ++i) {
        assert(camera.encoding(true, 3, i, 720, false).active);
        assert(camera.encoding(true, 3, i, 720, true).active == (i == 0));
    }
    for (auto i = 0; i < 20; ++i) camera.sample(false, 20, 0);
    assert(camera.cpuHeight() == 180);
    for (auto i = 0; i < 20; ++i) camera.sample(false, 20, 15);
    assert(camera.cpuHeight() == 720);
    std::cout << "Group camera policy tests passed\n";
}
