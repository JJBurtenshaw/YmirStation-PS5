// YmirStation - a higher internal resolution for Ymir's software renderer (Enhancements::resolutionScale).
// tools/build-ymir.sh copies this folder into its copy of mainline Ymir, beside vdp_renderer_sw.cpp, which
// tools/ymir-mainline-upscale.patch makes include it: this file before the renderer, the .inc after it.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ymir's own rendering goes on as it is: the game reads the framebuffer it always did, at the Saturn's resolution. Beside
// it, and only for the picture:
//
//   VDP1  every sprite, polygon and line the game draws is also drawn into a framebuffer `scale` times as wide and high,
//         from its corners multiplied, so edges and textures are worked out at that resolution. They are gathered with
//         their textures decoded and drawn by bands of the picture on several threads.
//   VDP2  each line becomes `scale` lines of `scale` times the pixels: the sprites from that framebuffer, the rotation
//         backgrounds (the floors and skies in perspective) worked out for every one of those pixels, the flat
//         backgrounds as they are. Priorities, colour calculation, shadows and windows then follow Ymir's VDP2ComposeLine
//         for each pixel. Lines are gathered with the registers they were drawn with and composed on several threads.
//
// Only for the pictures that gain from it: progressive, up to 352 pixels wide, sprites in 16-bit framebuffers. Any other
// (the high-resolution and interlaced modes) is shown as Ymir draws it.

#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ymir::vdp {

// Threads that wait for work: Run calls fn(unit, worker) for every unit, on them and on the caller, and returns when all
// are done. One caller at a time.
class UpscaleWorkers {
public:
    UpscaleWorkers(uint32 extraThreads, const char *name);
    ~UpscaleWorkers();

    uint32 Count() const {
        return static_cast<uint32>(m_threads.size()) + 1;
    }

    void Run(uint32 units, const std::function<void(uint32 unit, uint32 worker)> &fn);

private:
    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::condition_variable m_begin, m_end;
    const std::function<void(uint32, uint32)> *m_fn = nullptr;
    uint32 m_generation = 0;
    uint32 m_busy = 0;
    uint32 m_units = 0;
    std::atomic<uint32> m_next{0};
    bool m_quit = false;

    void Work(uint32 worker);
};

struct SoftwareVDPRenderer::Upscaler {
    static constexpr uint32 kMaxScale = 4;
    static constexpr uint32 kFBWidth = 512, kFBHeight = 256; // the 16-bit framebuffer
    static constexpr uint32 kMaxWidth = kMaxNormalResH * kMaxScale;

    Upscaler(SoftwareVDPRenderer &renderer, uint32 scale);

    const uint32 scale;

    // --- VDP1: called where the VDP1 is drawn (its thread, when it has one)

    // The framebuffers no longer follow Ymir's (a state loaded, a reset): made again from them when next needed.
    void VDP1Invalidate();
    // Draws everything gathered so far.
    void VDP1Flush();
    // The framebuffer being drawn is about to be shown.
    void VDP1Finish();
    void VDP1Erase(uint64 cycles);
    // The game wrote to the framebuffer itself (Ymir's already has it).
    void VDP1FBWritten(uint32 address);
    void VDP1Quad(uint32 cmdAddress, bool textured, VDP1Command::Control control, VDP1Command::Size size,
                  const std::array<CoordS32, 4> &coords);
    void VDP1Line(uint32 cmdAddress, CoordS32 coord1, CoordS32 coord2, uint32 gouraud1, uint32 gouraud2);

    // --- VDP2: called where the VDP2 is drawn (its thread, when it has one)

    // Whether this frame is drawn larger: decided when it begins, and again when the resolution changes.
    void VDP2Begin(bool clear);
    // Draws a line. False: this frame isn't drawn larger, and Ymir draws it.
    bool VDP2Line(uint32 y);
    // Composes the lines gathered so far: before anything they read changes, and at the end of the frame.
    void VDP2Flush();

    // The finished frame; null when it wasn't drawn larger.
    uint32 *Frame(uint32 &width, uint32 &height);

private:
    SoftwareVDPRenderer &r;

    // --- VDP1

    struct Prim {
        std::array<sint32, 4> x, y; // A, B, C, D
        VDP1Command::DrawMode mode;
        uint16 color;
        bool textured;
        uint32 texels; // where its decoded texture starts in m_texels
        uint32 texW, texH;
        std::array<Color555, 4> gouraud;
        sint32 clipX, clipY;                       // system clipping: the last pixel inside
        sint32 userX0, userY0, userX1, userY1;     // user clipping, inclusive
    };

    // A decoded texel: the colour in the low 16 bits, kOpaque when it is drawn
    static constexpr uint32 kOpaque = 0x10000;

    using Framebuffer = std::vector<uint16>;
    std::array<Framebuffer, 2> m_fb;     // [framebuffer index]
    std::array<Framebuffer, 2> m_meshFB; // transparent meshes
    std::array<bool, 2> m_stale{true, true};
    std::vector<Prim> m_prims;
    std::vector<uint32> m_texels;
    uint64 m_pendingPixels = 0;
    bool m_transparentMeshes = false; // as the gathered primitives are drawn
    UpscaleWorkers m_vdp1Workers;

    bool Supported(const VDP1RegTVMR &tvmr) const;
    bool VDP1Ready();
    void VDP1Refill(uint32 fbIndex);
    void VDP1Add(Prim &prim);
    void DecodeTexture(Prim &prim, uint32 cmdAddress, VDP1Command::Control control, VDP1Command::Size size,
                       bool highSpeedShrink);
    std::array<Color555, 4> ReadGouraud(uint32 cmdAddress);

    void Rasterize(const Prim &prim, uint32 fbIndex, sint32 bandY0, sint32 bandY1);
    template <bool textured, bool gouraud, uint32 op>
    void RasterizeQuad(const Prim &prim, uint16 *fb, uint16 *mesh, sint32 bandY0, sint32 bandY1);

    // --- VDP2

    // One rotation parameter set's coordinates (10 fractional bits) for a line and the one after it
    struct Rotation {
        std::array<std::array<CoordS32, kMaxNormalResH + 1>, 2> coords;
        std::array<std::array<bool, kMaxNormalResH + 1>, 2> transparent;
    };

    struct Layer {
        std::array<Color888, kMaxNormalResH> color;
        std::array<uint8, kMaxNormalResH> priority;
        std::array<bool, kMaxNormalResH> specialColorCalc;
    };

    // One pixel of the sprite layer
    struct SpritePixel {
        Color888 color;
        uint8 priority;
        bool specialColorCalc;
        uint8 colorCalcRatio;
        bool shadowOrWindow;
        SpriteData::Special special;
    };

    // A line as it was when the VDP2 drew it
    struct Line {
        uint32 y;
        uint32 width; // the Saturn's
        VDP2Regs regs;
        VDP1RegTVMR tvmr;
        uint32 fbIndex;
        bool transparentMeshes;
        std::array<bool, 6> layerEnabled;
        LineBackLayerState lineBack;
        std::array<std::array<std::array<uint32, 16>, 2>, 2> rbgPages;

        std::array<Layer, 6> layers;                          // at the Saturn's resolution; [0] unused
        std::array<bool, 2> rbgScaled;                        // the rotation background is worked out for every pixel
        std::array<Rotation, 2> rotation;
        std::array<std::array<Color888, kMaxNormalResH>, 2> rbgLineColors;
        bool spriteScaled;                                    // from the larger framebuffer; else spriteNative
        std::array<SpritePixel, kMaxNormalResH> spriteNative, meshNative;
        sint32 spriteX, spriteY, spriteDX, spriteDY, spriteLineDX, spriteLineDY; // a rotated framebuffer's coordinates

        std::array<bool, kMaxNormalResH> spriteWindow, colorCalcWindow, rotParamWindow;
        std::array<std::array<bool, kMaxNormalResH>, 2> rbgWindow;
    };

    // What a thread composes a line in
    struct Scratch {
        std::array<SpritePixel, kMaxWidth> sprite, mesh;
        std::array<uint32, kMaxWidth> spriteRaw; // the framebuffer's pixels (the mesh one's in the high half)
        std::array<std::array<Pixel, kMaxWidth>, 2> rbg;
        std::array<bool, kMaxWidth> same; // all this pixel is made of is the same as the one before
        std::array<std::array<uint8, 3>, kMaxWidth> stack;
        std::array<uint8, kMaxWidth> gradationMask;
    };

    static constexpr uint32 kLinesAtOnce = 16;
    std::vector<std::unique_ptr<Line>> m_lines;
    uint32 m_lineCount = 0;
    std::vector<std::unique_ptr<Scratch>> m_scratch;
    uint32 m_frameWidth = 0, m_frameHeight = 0; // the frame's, in the Saturn's pixels; 0: not drawn larger
    std::vector<uint32> m_frame;
    UpscaleWorkers m_vdp2Workers;

    void GatherRotation(Line &line, uint32 index);
    void Compose(const Line &line, uint32 subline, Scratch &s);
    template <uint32 colorMode>
    void DrawSprites(const Line &line, uint32 subline, Scratch &s);
    template <uint32 colorMode>
    SpritePixel DrawSpritePixel(const Line &line, uint16 raw, bool window);
    void DrawRotationBG(const Line &line, uint32 subline, uint32 bgIndex, Scratch &s);
    template <CharacterMode charMode, bool fourCellChar, ColorFormat colorFormat, uint32 colorMode, bool bitmap>
    void DrawRotationBGPixels(const Line &line, uint32 subline, uint32 bgIndex, Scratch &s);
};

} // namespace ymir::vdp
