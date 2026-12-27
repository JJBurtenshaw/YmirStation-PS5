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
// The high-resolution modes have twice the pixels already (704 wide, or 448 lines interlaced): there, that direction is
// drawn twice as large whatever the scale, so 704x448 becomes 1408x896, the size of a 352x224 picture at 4x.
//
// Interlaced pictures come out whole, both fields in every frame. The game sends every shape in each field, with its
// place in the full picture, so the larger framebuffer takes all its lines, and the VDP2's are drawn for both fields.
//
// The exclusive monitor and HDTV modes, which no game uses, are shown as Ymir draws them.

#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ymir::vdp {

// Threads that wait for work: Start has fn(unit, worker) called for every unit on them and returns at once; Finish does
// what is left of it on the caller too, and returns when all is done. Run is both. One caller at a time.
class UpscaleWorkers {
public:
    UpscaleWorkers(uint32 extraThreads, const char *name);
    ~UpscaleWorkers();

    uint32 Count() const {
        return static_cast<uint32>(m_threads.size()) + 1;
    }

    using Function = std::function<void(uint32 unit, uint32 worker)>;
    void Start(uint32 units, Function fn); // finishes what was started before first
    void Finish();
    void Run(uint32 units, Function fn) {
        Start(units, std::move(fn));
        Finish();
    }

private:
    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::condition_variable m_begin, m_end;
    Function m_fn;
    bool m_started = false;
    uint32 m_generation = 0;
    uint32 m_busy = 0;
    uint32 m_units = 0;
    std::atomic<uint32> m_next{0};
    bool m_quit = false;

    void Work(uint32 worker);
};

struct SoftwareVDPRenderer::Upscaler {
    static constexpr uint32 kMaxScale = 4;
    static constexpr uint32 kMaxHiResScale = 2; // where the Saturn's pixels are half as large
    static constexpr uint32 kMaxWidth = kMaxNormalResH * kMaxScale;
    static_assert(kMaxResH * kMaxHiResScale <= kMaxWidth && kMaxResV * kMaxHiResScale <= kMaxNormalResV * kMaxScale);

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
    bool VDP2Larger() const {
        return m_frameWidth != 0;
    }
    // Draws a line. False: this frame isn't drawn larger, and Ymir draws it.
    bool VDP2Line(uint32 y);
    // Composes the lines gathered so far: before anything they read changes, and at the end of the frame.
    void VDP2Flush() {
        VDP2Start();
        const config::RenderTimes::Timer timer{Times().gatherWait};
        m_vdp2Workers.Finish();
    }
    // The same in the middle of a frame, as the game changes what they read.
    void VDP2Stop() {
        if (m_lineCount > 0) {
            Times().stops.fetch_add(1, std::memory_order_relaxed);
        }
        VDP2Flush();
    }
    // The game writes to the VDP2's memory: the same, where a line not composed yet reads it.
    void VDP2VRAMWritten(uint32 address) {
        if (((m_readsBanks[0] | m_readsBanks[1]) >> ((address >> 17) & 3)) & 1) {
            VDP2Stop();
            m_readsBanks = {};
        }
    }

    // The finished frame; null when it wasn't drawn larger.
    uint32 *Frame(uint32 &width, uint32 &height);

private:
    SoftwareVDPRenderer &r;

    static config::RenderTimes &Times() {
        return config::Enhancements::times;
    }

    uint32 HiResScale() const {
        return std::min(scale, kMaxHiResScale);
    }
    // Down, in double-density interlace. A picture that is wide too has four times the pixels: 2x is a step below 3x and
    // 4x there, with both fields' lines as they are.
    uint32 InterlacedScale(bool wide) const {
        return wide && scale <= 2 ? 1 : HiResScale();
    }

    // --- VDP1

    // A framebuffer: Ymir's pixels, and how many of ours each is. In double-density interlace a row of it is two lines
    // of the picture, and the rows of ours that make it cover both.
    struct FBFormat {
        uint32 width = 0, height = 0;
        uint32 scaleX = 1, scaleY = 1;
        bool pixel8Bits = false;

        bool operator==(const FBFormat &) const = default;
        size_t Pitch() const {
            return size_t(width) * scaleX;
        }
        // Whether the VDP1's framebuffer is laid out as this one, whatever the scales
        bool Matches(const VDP1RegTVMR &tvmr) const {
            return pixel8Bits == tvmr.pixel8Bits && width == tvmr.fbSizeH && height == tvmr.fbSizeV;
        }
    };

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

    using Framebuffer = std::vector<uint16>; // 8-bit pixels in 16 bits too
    std::array<FBFormat, 2> m_format;    // [framebuffer index]
    std::array<Framebuffer, 2> m_fb;     // [framebuffer index]
    std::array<Framebuffer, 2> m_meshFB; // transparent meshes
    std::array<bool, 2> m_stale{true, true};
    std::vector<Prim> m_prims;
    std::vector<uint32> m_texels;
    uint64 m_pendingPixels = 0;
    uint32 m_unitX = 1, m_unitY = 1; // our pixels in one of the coordinates the VDP1 draws with now
    bool m_transparentMeshes = false; // as the gathered primitives are drawn
    UpscaleWorkers m_vdp1Workers;

    bool GetFormat(const VDP1RegTVMR &tvmr, FBFormat &format) const;
    bool VDP1Ready();
    void VDP1Refill(uint32 fbIndex, const FBFormat &format);
    void VDP1Add(Prim &prim);
    void DecodeTexture(Prim &prim, uint32 cmdAddress, VDP1Command::Control control, VDP1Command::Size size,
                       bool highSpeedShrink);
    std::array<Color555, 4> ReadGouraud(uint32 cmdAddress);

    void Rasterize(const Prim &prim, uint32 fbIndex, sint32 bandY0, sint32 bandY1);
    template <bool textured, bool gouraud, uint32 op>
    void RasterizeQuad(const Prim &prim, const FBFormat &format, uint16 *fb, uint16 *mesh, sint32 bandY0,
                       sint32 bandY1);

    // --- VDP2

    // One rotation parameter set's coordinates (10 fractional bits) for a line and the one after it
    struct Rotation {
        std::array<std::array<CoordS32, kMaxNormalResH + 1>, 2> coords;
        std::array<std::array<bool, kMaxNormalResH + 1>, 2> transparent;
    };

    struct Layer {
        std::array<Color888, kMaxResH> color;
        std::array<uint8, kMaxResH> priority;
        std::array<bool, kMaxResH> specialColorCalc;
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
        uint32 y;        // the VDP2's
        uint32 field;    // in double-density interlace, which of its two lines of the picture this is
        uint32 width;    // the Saturn's
        uint32 rotShift; // 1 in the high-resolution modes, whose rotation backgrounds have half the pixels
        VDP2Regs regs;
        VDP1RegTVMR tvmr;
        uint32 fbIndex;
        bool transparentMeshes;
        std::array<bool, 6> layerEnabled;
        LineBackLayerState lineBack;
        std::array<std::array<std::array<uint32, 16>, 2>, 2> rbgPages;

        std::array<Layer, 6> layers;                          // at the Saturn's resolution; [0] unused
        std::array<bool, 4> nbgDrawn;                         // the flat backgrounds the threads draw first, from:
        std::array<NBGLayerState, 4> nbgStates;
        std::array<std::array<bool, kMaxResH>, 4> nbgWindow;
        std::array<bool, 2> rbgScaled;                        // the rotation background is worked out for every pixel
        std::array<Rotation, 2> rotation;
        std::array<std::array<Color888, kMaxNormalResH>, 2> rbgLineColors;
        bool spriteScaled;                                    // from the larger framebuffer; else spriteNative
        std::array<SpritePixel, kMaxResH> spriteNative, meshNative;
        sint32 spriteX, spriteY, spriteDX, spriteDY, spriteLineDX, spriteLineDY; // a rotated framebuffer's coordinates

        std::array<bool, kMaxResH> spriteWindow, colorCalcWindow, rotParamWindow;
        std::array<std::array<bool, kMaxResH>, 2> rbgWindow;
        std::array<uint8, kMaxResH> flatSame; // all of the above is the same as at the pixel before
    };

    // What drawing a line of a flat background leaves to the next
    struct NBGChain {
        VRAMFetcher fetcher;
        LayerOutput output;
    };

    // What a thread composes a line in
    struct Scratch {
        std::array<SpritePixel, kMaxWidth> sprite, mesh; // where a run of the same ones starts
        std::array<uint16, kMaxWidth> spriteAt;          // for every pixel, where that is
        std::array<uint32, kMaxWidth> spriteRaw; // the framebuffer's pixels (the mesh one's in the high half)
        std::array<std::array<Pixel, kMaxWidth>, 2> rbg;
        std::array<bool, kMaxWidth> same; // all this pixel is made of is the same as the one before
        std::array<uint16, kMaxWidth + 1> starts; // the pixels that aren't
        std::array<std::array<uint8, 3>, kMaxWidth> stack;
        std::array<uint8, kMaxWidth> gradationMask;
        NBGChain nbg;
    };

    static constexpr uint32 kLinesAtOnce = 16; // even: a line's two fields go together
    // The lines being gathered, and those being composed meanwhile
    std::array<std::vector<std::unique_ptr<Line>>, 2> m_lines;
    std::array<uint32, 2> m_readsBanks{}; // the VRAM banks that reads, a bit each: the backgrounds'
    // The flat backgrounds: what a line leaves to the next one of the same background and field. One thread draws those
    // in their order where that matters (NeedsLineBefore); else they are split among the threads.
    std::array<std::array<std::unique_ptr<NBGChain>, 4>, 2> m_nbgChains; // [field][background]
    static constexpr uint32 kNBGLines = 2; // of a field, in a part of a split one
    struct NBGPart {
        uint8 field, bgIndex;
        uint8 from, to; // in the lines gathered
        bool last;
    };
    std::array<NBGPart, 2 * 4 * kLinesAtOnce / kNBGLines> m_nbgParts;
    std::atomic<uint32> m_nbgPartsLeft{0};
    uint32 m_gathering = 0;
    uint32 m_lineCount = 0;
    std::vector<std::unique_ptr<Scratch>> m_scratch;
    uint32 m_frameWidth = 0;        // the frame's, in the Saturn's pixels; 0: not drawn larger
    uint32 m_frameLines = 0;        // the lines the VDP2 draws: one field's
    uint32 m_frameVRes = 0;         // the resolution this was decided for
    uint32 m_fields = 1;            // 2 in double-density interlace, both drawn
    uint32 m_scaleX = 1, m_scaleY = 1; // of each of the picture's pixels
    std::vector<uint32> m_frame;
    UpscaleWorkers m_vdp2Workers;

    // Has the lines gathered so far composed, by the threads.
    void VDP2Start();
    template <bool altField>
    void GatherLine(Line &line, const Line *mainField);
    void GatherRotation(Line &line, uint32 index);
    template <uint32 bgIndex>
    void DrawNBG(Line &line, NBGChain &chain);
    static bool NeedsLineBefore(const Line &line, uint32 bgIndex);
    uint32 SplitNBGs(const std::vector<std::unique_ptr<Line>> &lines);
    void DrawNBGPart(std::vector<std::unique_ptr<Line>> &lines, const NBGPart &part, NBGChain &own);
    void FindRuns(Line &line);
    size_t SpriteRow(const Line &line, uint32 subline) const;
    bool SameAsAbove(const Line &line, uint32 subline) const;
    void Compose(const Line &line, uint32 subline, Scratch &s);
    template <uint32 colorMode>
    void DrawSprites(const Line &line, uint32 subline, Scratch &s);
    template <uint32 colorMode>
    SpritePixel DrawSpritePixel(const Line &line, uint16 raw, bool window, bool mesh);
    void DrawRotationBG(const Line &line, uint32 subline, uint32 bgIndex, Scratch &s);
    template <CharacterMode charMode, bool fourCellChar, ColorFormat colorFormat, uint32 colorMode, bool bitmap>
    void DrawRotationBGPixels(const Line &line, uint32 subline, uint32 bgIndex, Scratch &s);
};

} // namespace ymir::vdp
