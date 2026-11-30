#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <memory>
#include <string>
#include <vector>

namespace nn::client {

struct OverlayButton {
    int id = 0;
    std::wstring label;
    RECT rect{}; // client-area pixels, filled in by the renderer's layout
};

struct OverlayState {
    bool visible = false; // centred translucent panel
    std::vector<OverlayButton> buttons;
    std::wstring hint;   // shown under the panel
    bool show_stats = false;
    std::wstring stats_text; // top-left, monospace
};

// Presents decoded NV12 frames into a window: letterboxed picture, then overlay on top. Owns
// the Direct3D 11 device that the decoder also uses, so decode → present stays on one GPU.
//
// Thread model: PresentFrame runs on the video thread; SetOverlay / SetBackbufferSize / Present
// arrive from the UI thread. Every public method takes the renderer's mutex, so UI actions
// (resize, overlay toggle, stats refresh) serialise against the 60 fps present loop instead of
// racing it — the worst case is one vsync (~16 ms) of waiting on the UI thread.
class VideoRenderer {
public:
    // Out-of-line default construction keeps the (incomplete) Impl member workable.
    VideoRenderer();
    ~VideoRenderer();

    VideoRenderer(const VideoRenderer&) = delete;
    VideoRenderer& operator=(const VideoRenderer&) = delete;

    // Creates the device, the flip-model swap chain for hwnd, and the Direct2D/DirectWrite
    // machinery for the overlay.
    bool Initialize(HWND hwnd, std::string& out_error);
    ID3D11Device* device() const; // handed to the VideoDecoder

    // Records the expected backbuffer size; the resize happens before the next present, when
    // the previous frame has been consumed.
    void SetBackbufferSize(UINT width, UINT height);

    // Draws one decoded frame: black background, letterboxed NV12→RGB picture, overlay, present.
    bool PresentFrame(ID3D11Texture2D* nv12, UINT src_w, UINT src_h, std::string& out_error);

    // Repaints only the overlay (for overlay or HUD changes without a new frame).
    void Present(std::string& out_error);

    // The picture rectangle for the current backbuffer and the last presented source size.
    RECT PictureRect() const;

    // Diagnostic: reads the centre pixel of the back buffer. The go-to tool when a user reports
    // a black picture — it distinguishes "nothing was rendered" from "rendered but not visible".
    bool ReadBackCenter(uint8_t& out_r, uint8_t& out_g, uint8_t& out_b, std::string& out_error);

    // Replaces the overlay state; button rects are laid out during the next present.
    void SetOverlay(OverlayState state);

private:
    struct Impl;
    // Defined out of line: Impl holds COM members and the (here incomplete) type is destroyed
    // by the unique_ptr member of every VideoRenderer copy that the compiler would otherwise
    // inline a deleter for.
    std::unique_ptr<Impl> impl_;
};

} // namespace nn::client
