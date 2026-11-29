#include "app.hpp"

#include <cstdio>

namespace nn::client {

int RunVersion() {
    std::printf("%s\n", VersionLine().c_str());
    return 0;
}

} // namespace nn::client
