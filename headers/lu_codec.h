#pragma once
#include <string>
#include <vector>

namespace lu {
struct Image {
    int width, height;
    std::vector<unsigned char> rgba;
};
// Top-down RGBA. Opaque images use the original RGB stream.
void pack(const std::string& path, int width, int height, const std::vector<unsigned char>& rgba);
Image unpack(const std::string& path, int maxSide);
}
