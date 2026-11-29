#include "layout.hpp"

namespace nn::client {

RECT ComputePictureRect(UINT client_w, UINT client_h, UINT src_w, UINT src_h) {
    if (client_w == 0 || client_h == 0 || src_w == 0 || src_h == 0) {
        return RECT{0, 0, 0, 0};
    }
    // Pick the tighter scale with 64-bit cross-multiplication (no division, no overflow for any
    // realistic size), then floor the other dimension: the fractional remainder becomes an extra
    // pixel of black bar rather than a clipped row.
    UINT scaled_w = 0;
    UINT scaled_h = 0;
    if (UINT64(src_w) * client_h <= UINT64(src_h) * client_w) {
        scaled_h = client_h;
        scaled_w = static_cast<UINT>(UINT64(src_w) * client_h / src_h);
    } else {
        scaled_w = client_w;
        scaled_h = static_cast<UINT>(UINT64(src_h) * client_w / src_w);
    }
    RECT rect{};
    rect.left = static_cast<LONG>((client_w - scaled_w) / 2);
    rect.top = static_cast<LONG>((client_h - scaled_h) / 2);
    rect.right = rect.left + static_cast<LONG>(scaled_w);
    rect.bottom = rect.top + static_cast<LONG>(scaled_h);
    return rect;
}

} // namespace nn::client
