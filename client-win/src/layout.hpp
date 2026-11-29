#pragma once

#include <windows.h>

#include <cstdint>

namespace nn::client {

// Fits src_w×src_h into client_w×client_h preserving the aspect ratio, centred; the result is
// in client-area pixels. A zero on any side yields an all-zero rect (nothing to draw yet).
RECT ComputePictureRect(UINT client_w, UINT client_h, UINT src_w, UINT src_h);

} // namespace nn::client
