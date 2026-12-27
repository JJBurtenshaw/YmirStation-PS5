// YmirStation - a higher internal resolution for Ymir's software renderer: see vdp_renderer_sw_upscale.hpp.
// Included at the end of vdp_renderer_sw.cpp, whose helpers it uses.
// SPDX-License-Identifier: GPL-3.0-or-later

namespace ymir::vdp {

// ---------------------------------------------------------------------------------------------------------------------
// Threads

UpscaleWorkers::UpscaleWorkers(uint32 extraThreads, const char *name) {
    for (uint32 i = 0; i < extraThreads; ++i) {
        m_threads.emplace_back([this, i, name] {
            util::SetCurrentThreadName(name);
            Work(i + 1);
        });
    }
}

UpscaleWorkers::~UpscaleWorkers() {
    {
        const std::lock_guard lock{m_mutex};
        m_quit = true;
    }
    m_begin.notify_all();
    for (auto &thread : m_threads) {
        thread.join();
    }
}

void UpscaleWorkers::Work(uint32 worker) {
    uint32 seen = 0;
    std::unique_lock lock{m_mutex};
    while (true) {
        m_begin.wait(lock, [&] { return m_quit || m_generation != seen; });
        if (m_quit) {
            return;
        }
        seen = m_generation;
        const auto &fn = *m_fn;
        const uint32 units = m_units;
        lock.unlock();
        for (uint32 unit; (unit = m_next.fetch_add(1, std::memory_order_relaxed)) < units;) {
            fn(unit, worker);
        }
        lock.lock();
        if (--m_busy == 0) {
            m_end.notify_one();
        }
    }
}

void UpscaleWorkers::Run(uint32 units, const std::function<void(uint32 unit, uint32 worker)> &fn) {
    if (m_threads.empty() || units <= 1) {
        for (uint32 unit = 0; unit < units; ++unit) {
            fn(unit, 0);
        }
        return;
    }
    {
        const std::lock_guard lock{m_mutex};
        m_fn = &fn;
        m_units = units;
        m_next.store(0, std::memory_order_relaxed);
        m_busy = static_cast<uint32>(m_threads.size());
        ++m_generation;
    }
    m_begin.notify_all();
    for (uint32 unit; (unit = m_next.fetch_add(1, std::memory_order_relaxed)) < units;) {
        fn(unit, 0);
    }
    std::unique_lock lock{m_mutex};
    m_end.wait(lock, [&] { return m_busy == 0; });
}

// ---------------------------------------------------------------------------------------------------------------------

SoftwareVDPRenderer::Upscaler::Upscaler(SoftwareVDPRenderer &renderer, uint32 scale)
    : scale(std::clamp<uint32>(scale, 1, kMaxScale))
    , r(renderer)
    , m_vdp1Workers(this->scale > 1 ? 2 : 0, "VDP1 upscale")
    , m_vdp2Workers(this->scale - 1, "VDP2 upscale") {
    for (uint32 i = 0; i < 2; ++i) {
        m_fb[i].resize(size_t(kFBWidth) * kFBHeight * this->scale * this->scale);
        m_meshFB[i].resize(m_fb[i].size());
    }
    for (uint32 i = 0; i < kLinesAtOnce; ++i) {
        m_lines.push_back(std::make_unique<Line>());
    }
    for (uint32 i = 0; i < m_vdp2Workers.Count(); ++i) {
        m_scratch.push_back(std::make_unique<Scratch>());
    }
    m_frame.resize(size_t(kMaxNormalResH) * kMaxNormalResV * this->scale * this->scale);
}

// ---------------------------------------------------------------------------------------------------------------------
// VDP1

bool SoftwareVDPRenderer::Upscaler::Supported(const VDP1RegTVMR &tvmr) const {
    return !tvmr.pixel8Bits && tvmr.fbSizeH == kFBWidth && tvmr.fbSizeV == kFBHeight;
}

void SoftwareVDPRenderer::Upscaler::VDP1Invalidate() {
    m_prims.clear();
    m_texels.clear();
    m_pendingPixels = 0;
    m_stale.fill(true);
}

// A framebuffer from Ymir's, each pixel a block.
void SoftwareVDPRenderer::Upscaler::VDP1Refill(uint32 fbIndex) {
    const auto enlarge = [&](const SpriteFB &from, Framebuffer &to) {
        const size_t pitch = size_t(kFBWidth) * scale;
        for (uint32 y = 0; y < kFBHeight; ++y) {
            uint16 *row = &to[y * scale * pitch];
            for (uint32 x = 0; x < kFBWidth; ++x) {
                std::fill_n(row + x * scale, scale, util::ReadBE<uint16>(&from[(y * kFBWidth + x) * sizeof(uint16)]));
            }
            for (uint32 i = 1; i < scale; ++i) {
                std::copy_n(row, pitch, row + i * pitch);
            }
        }
    };
    enlarge(r.VDP1GetRendererFBRAM(false, fbIndex), m_fb[fbIndex]);
    enlarge(r.m_meshFBRAM[0][fbIndex], m_meshFB[fbIndex]);
    m_stale[fbIndex] = false;
}

// Whether what the VDP1 draws now is drawn larger too. When it isn't, that framebuffer no longer follows Ymir's.
// Called after Ymir has drawn the command: a framebuffer made again from Ymir's already shows it, once, small.
bool SoftwareVDPRenderer::Upscaler::VDP1Ready() {
    const uint32 fbIndex = r.m_state.fbIndex.draw;
    const VDP1Regs &regs1 = r.VDP1GetRegs();
    if (!Supported(regs1.tvmr) || regs1.dblInterlaceEnable || r.m_VDP1doubleV) {
        VDP1Flush();
        m_stale[fbIndex] = true;
        return false;
    }
    if (m_stale[fbIndex]) {
        VDP1Refill(fbIndex);
    }
    if (m_transparentMeshes != r.m_enhancements.transparentMeshes) {
        VDP1Flush();
        m_transparentMeshes = r.m_enhancements.transparentMeshes;
    }
    return true;
}

void SoftwareVDPRenderer::Upscaler::VDP1Finish() {
    VDP1Flush();
    const uint32 fbIndex = r.m_state.fbIndex.draw;
    if (m_stale[fbIndex] && Supported(r.VDP1GetRegs().tvmr)) {
        VDP1Refill(fbIndex);
    }
}

// As VDP1DoEraseFramebuffer, on the framebuffer shown.
void SoftwareVDPRenderer::Upscaler::VDP1Erase(uint64 cycles) {
    const uint32 fbIndex = r.m_state.fbIndex.display;
    const VDP1Regs &regs1 = r.VDP1GetRegs();
    const VDP2Regs &regs2 = r.VDP2GetRegs();
    if (!Supported(regs1.tvmr) || regs2.TVMD.LSMDn == InterlaceMode::DoubleDensity) {
        m_stale[fbIndex] = true;
        return;
    }
    if (m_stale[fbIndex]) {
        return; // made from Ymir's when it is needed, erased as Ymir's was
    }
    const uint32 maxH = (regs2.TVMD.HRESOn & 1) ? 428 : 400;
    const uint32 x1 = std::min<uint32>(regs1.eraseX1Latch, maxH);
    const uint32 x3 = std::min<uint32>(regs1.eraseX3Latch, maxH);
    const uint32 y1 = std::min<uint32>(regs1.eraseY1Latch, r.m_VRes);
    const uint32 y3 = std::min<uint32>(regs1.eraseY3Latch, r.m_VRes);
    const size_t pitch = size_t(kFBWidth) * scale;
    for (uint32 y = y1; y <= y3 && x1 < x3 && cycles > 0; ++y) {
        const uint32 count = static_cast<uint32>(std::min<uint64>(x3 - x1, cycles));
        cycles -= count;
        for (uint32 i = 0; i < scale; ++i) {
            const size_t at = ((y % kFBHeight) * scale + i) * pitch + x1 * scale;
            std::fill_n(&m_fb[fbIndex][at], count * scale, regs1.eraseWriteValueLatch);
            if (r.m_enhancements.transparentMeshes) {
                std::fill_n(&m_meshFB[fbIndex][at], count * scale, 0);
            }
        }
    }
}

void SoftwareVDPRenderer::Upscaler::VDP1FBWritten(uint32 address) {
    const uint32 fbIndex = r.m_state.fbIndex.draw;
    if (m_stale[fbIndex]) {
        return;
    }
    if (!Supported(r.VDP1GetRegs().tvmr)) {
        VDP1Flush();
        m_stale[fbIndex] = true;
        return;
    }
    VDP1Flush();
    address &= 0x3FFFE;
    const uint16 value = util::ReadBE<uint16>(&r.VDP1GetRendererFBRAM(false, fbIndex)[address]);
    const uint32 x = (address / sizeof(uint16)) % kFBWidth, y = (address / sizeof(uint16)) / kFBWidth;
    for (uint32 i = 0; i < scale; ++i) {
        std::fill_n(&m_fb[fbIndex][(y * scale + i) * kFBWidth * scale + x * scale], scale, value);
    }
}

std::array<Color555, 4> SoftwareVDPRenderer::Upscaler::ReadGouraud(uint32 cmdAddress) {
    const uint32 table = static_cast<uint32>(r.VDP1ReadRendererVRAM<uint16>(cmdAddress + 0x1C)) << 3u;
    std::array<Color555, 4> colors;
    for (uint32 i = 0; i < 4; ++i) {
        colors[i].u16 = r.VDP1ReadRendererVRAM<uint16>(table + i * sizeof(uint16));
    }
    return colors;
}

// The texture as the lines of the sprite read it, from their start: flips, transparent texels and end codes worked out,
// colours as they go into the framebuffer (VDP1PlotTexturedLine's readTexel).
void SoftwareVDPRenderer::Upscaler::DecodeTexture(Prim &prim, uint32 cmdAddress, VDP1Command::Control control,
                                                  VDP1Command::Size size, bool highSpeedShrink) {
    const auto mode = prim.mode;
    const uint32 charSizeH = size.H * 8;
    const uint32 stride = std::max<uint32>(charSizeH, 1);
    uint32 charAddr = r.VDP1ReadRendererVRAM<uint16>(cmdAddress + 0x08) * 8u;
    uint32 colorBank = prim.color;
    switch (mode.colorMode) {
    case 0: colorBank &= 0xFFF0; break;
    case 1: colorBank <<= 3u; break;
    case 2: colorBank &= 0xFFC0; break;
    case 3: colorBank &= 0xFF80; break;
    case 4: colorBank &= 0xFF00; break;
    case 5: charAddr &= ~0xF; break;
    }
    prim.texW = stride;
    prim.texH = charSizeH == 0 ? 1 : std::max<uint32>(size.V, 1);
    prim.texels = static_cast<uint32>(m_texels.size());
    m_texels.resize(m_texels.size() + size_t(prim.texW) * prim.texH);
    uint32 *out = &m_texels[prim.texels];

    std::array<uint16, 16> lookup{};
    if (mode.colorMode == 1) {
        for (uint32 i = 0; i < 16; ++i) {
            lookup[i] = r.VDP1ReadRendererVRAM<uint16>(i * sizeof(uint16) + colorBank);
        }
    }
    const uint32 select = r.VDP1GetRegs().evenOddCoordSelect ? 1 : 0;

    for (uint32 row = 0; row < prim.texH; ++row) {
        const uint32 v = control.flipV ? prim.texH - 1 - row : row;
        int endCodes = 0;
        for (uint32 i = 0; i < prim.texW; ++i) {
            if (endCodes == 2) { // the rest of the line isn't drawn
                *out++ = 0;
                continue;
            }
            uint32 u = control.flipH ? prim.texW - 1 - i : i;
            if (highSpeedShrink) {
                u = (u & ~1u) | select;
            }
            const uint32 charIndex = u + v * stride;
            uint16 color = 0;
            bool endCode = false, transparent = false;
            switch (mode.colorMode) {
            case 0: [[fallthrough]];
            case 1:
                color = r.VDP1ReadRendererVRAM<uint8>(charAddr + (charIndex >> 1));
                color = (color >> ((~u & 1) * 4)) & 0xF;
                endCode = color == 0xF;
                transparent = color == 0;
                color = mode.colorMode == 0 ? color | colorBank : lookup[color];
                break;
            case 2: [[fallthrough]];
            case 3: [[fallthrough]];
            case 4:
                color = r.VDP1ReadRendererVRAM<uint8>(charAddr + charIndex);
                endCode = color == 0xFF;
                transparent = color == 0;
                color &= mode.colorMode == 2 ? 0x3F : mode.colorMode == 3 ? 0x7F : 0xFF;
                color |= colorBank;
                break;
            case 5:
                color = r.VDP1ReadRendererVRAM<uint16>(charAddr + charIndex * sizeof(uint16));
                endCode = color == 0x7FFF;
                transparent = !bit::test<15>(color);
                break;
            }
            endCode = endCode && !mode.endCodeDisable;
            endCodes += endCode && !highSpeedShrink;
            *out++ = endCode || (transparent && !mode.transparentPixelDisable) ? 0 : color | kOpaque;
        }
    }
}

void SoftwareVDPRenderer::Upscaler::VDP1Quad(uint32 cmdAddress, bool textured, VDP1Command::Control control,
                                             VDP1Command::Size size, const std::array<CoordS32, 4> &coords) {
    if (!VDP1Ready()) {
        return;
    }
    Prim prim{};
    prim.mode.u16 = r.VDP1ReadRendererVRAM<uint16>(cmdAddress + 0x04);
    prim.color = r.VDP1ReadRendererVRAM<uint16>(cmdAddress + 0x06);
    prim.textured = textured;

    // The corners. A Saturn quad covers its corner pixels whole, so each goes to the outer corner of its block, seen from
    // the quad's middle: sprites side by side still touch, and an edge two quads share leaves no gap. With no middle to
    // tell by (a quad one pixel wide), by the corner's own place: A top left, B top right, C bottom right, D bottom left.
    const sint32 s = static_cast<sint32>(scale);
    sint32 sumX = 0, sumY = 0;
    for (const auto &c : coords) {
        sumX += c.x();
        sumY += c.y();
    }
    for (uint32 i = 0; i < 4; ++i) {
        const sint32 dx = coords[i].x() * 4 - sumX, dy = coords[i].y() * 4 - sumY;
        const bool right = dx != 0 ? dx > 0 : i == 1 || i == 2;
        const bool bottom = dy != 0 ? dy > 0 : i >= 2;
        prim.x[i] = coords[i].x() * s + (right ? s - 1 : 0);
        prim.y[i] = coords[i].y() * s + (bottom ? s - 1 : 0);
    }
    if (prim.mode.gouraudEnable) {
        prim.gouraud = ReadGouraud(cmdAddress);
    }

    if (textured) {
        // nothing of it on the screen: don't decode its texture
        const auto &ctx = r.m_state.state1;
        const auto [minX, maxX] = std::minmax({coords[0].x(), coords[1].x(), coords[2].x(), coords[3].x()});
        const auto [minY, maxY] = std::minmax({coords[0].y(), coords[1].y(), coords[2].y(), coords[3].y()});
        if (maxX < 0 || maxY < 0 || minX > ctx.sysClipH || minY > ctx.sysClipV) {
            return;
        }
        // High-speed shrink skips every other texel of the lines that are shorter than the texture; which ones is the
        // game's choice, and a few keep two pictures in one texture this way.
        const auto length = [&](uint32 a, uint32 b) {
            return std::max(std::abs(coords[a].x() - coords[b].x()), std::abs(coords[a].y() - coords[b].y()));
        };
        const bool shrink = prim.mode.highSpeedShrink && std::max(length(0, 1), length(3, 2)) < size.H * 8 - 1;
        DecodeTexture(prim, cmdAddress, control, size, shrink);
    }
    VDP1Add(prim);
}

// A line, as wide as the Saturn's: a quad along it, `scale` pixels thick.
void SoftwareVDPRenderer::Upscaler::VDP1Line(uint32 cmdAddress, CoordS32 coord1, CoordS32 coord2, uint32 gouraud1,
                                             uint32 gouraud2) {
    if (!VDP1Ready()) {
        return;
    }
    Prim prim{};
    prim.mode.u16 = r.VDP1ReadRendererVRAM<uint16>(cmdAddress + 0x04);
    prim.color = r.VDP1ReadRendererVRAM<uint16>(cmdAddress + 0x06);
    const sint32 s = static_cast<sint32>(scale);
    const sint32 dx = coord2.x() - coord1.x(), dy = coord2.y() - coord1.y();
    const bool xMajor = std::abs(dx) >= std::abs(dy);
    const sint32 end1 = (xMajor ? dx : dy) < 0 ? s - 1 : 0, end2 = s - 1 - end1;
    for (uint32 i = 0; i < 4; ++i) {
        const bool second = i == 1 || i == 2;
        const sint32 along = second ? end2 : end1, across = i >= 2 ? s - 1 : 0;
        const CoordS32 &c = second ? coord2 : coord1;
        prim.x[i] = c.x() * s + (xMajor ? along : across);
        prim.y[i] = c.y() * s + (xMajor ? across : along);
    }
    if (prim.mode.gouraudEnable) {
        const auto colors = ReadGouraud(cmdAddress);
        prim.gouraud = {colors[gouraud1], colors[gouraud2], colors[gouraud2], colors[gouraud1]};
    }
    VDP1Add(prim);
}

void SoftwareVDPRenderer::Upscaler::VDP1Add(Prim &prim) {
    const auto &ctx = r.m_state.state1;
    const sint32 s = static_cast<sint32>(scale);
    prim.clipX = std::min<sint32>(ctx.sysClipH, kFBWidth - 1) * s + s - 1;
    prim.clipY = std::min<sint32>(ctx.sysClipV, kFBHeight - 1) * s + s - 1;
    prim.userX0 = ctx.userClipX0 * s;
    prim.userY0 = ctx.userClipY0 * s;
    prim.userX1 = ctx.userClipX1 * s + s - 1;
    prim.userY1 = ctx.userClipY1 * s + s - 1;
    if (prim.mode.userClippingEnable && !prim.mode.clippingMode) { // only inside it: one rectangle with the system's
        prim.clipX = std::min(prim.clipX, prim.userX1);
        prim.clipY = std::min(prim.clipY, prim.userY1);
    }

    const auto [minX, maxX] = std::minmax({prim.x[0], prim.x[1], prim.x[2], prim.x[3]});
    const auto [minY, maxY] = std::minmax({prim.y[0], prim.y[1], prim.y[2], prim.y[3]});
    const sint32 w = std::min(maxX, prim.clipX) - std::max(minX, 0) + 1;
    const sint32 h = std::min(maxY, prim.clipY) - std::max(minY, 0) + 1;
    if (w <= 0 || h <= 0) {
        return;
    }
    m_prims.push_back(prim);
    m_pendingPixels += uint64(w) * h;
    // Enough to be worth waking the threads, and not so much that the end of the frame waits for it
    if (m_pendingPixels >= 512 * 1024 || m_prims.size() >= 512 || m_texels.size() >= 512 * 1024) {
        VDP1Flush();
    }
}

void SoftwareVDPRenderer::Upscaler::VDP1Flush() {
    if (!m_prims.empty()) {
        // Bands of the picture: in each, every primitive in the order they were drawn
        static constexpr uint32 kBandLines = 16;
        const uint32 fbIndex = r.m_state.fbIndex.draw;
        const sint32 band = static_cast<sint32>(kBandLines * scale);
        if (m_pendingPixels < 16 * 1024) {
            for (const Prim &prim : m_prims) {
                Rasterize(prim, fbIndex, 0, kFBHeight * scale);
            }
        } else {
            m_vdp1Workers.Run(kFBHeight / kBandLines, [&](uint32 unit, uint32) {
                for (const Prim &prim : m_prims) {
                    Rasterize(prim, fbIndex, unit * band, (unit + 1) * band);
                }
            });
        }
    }
    m_prims.clear();
    m_texels.clear();
    m_pendingPixels = 0;
}

void SoftwareVDPRenderer::Upscaler::Rasterize(const Prim &prim, uint32 fbIndex, sint32 bandY0, sint32 bandY1) {
    const auto [minY, maxY] = std::minmax({prim.y[0], prim.y[1], prim.y[2], prim.y[3]});
    if (maxY < bandY0 || minY >= bandY1) {
        return;
    }
    using Fn = void (Upscaler::*)(const Prim &, uint16 *, uint16 *, sint32, sint32);
    // [textured][gouraud][operation: colorCalcBits, or 4 with MSB On]
    static constexpr auto fns = [] {
        std::array<std::array<std::array<Fn, 5>, 2>, 2> arr{};
        util::constexpr_for<5>([&](auto op) {
            arr[0][0][op()] = &Upscaler::RasterizeQuad<false, false, op()>;
            arr[0][1][op()] = &Upscaler::RasterizeQuad<false, true, op()>;
            arr[1][0][op()] = &Upscaler::RasterizeQuad<true, false, op()>;
            arr[1][1][op()] = &Upscaler::RasterizeQuad<true, true, op()>;
        });
        return arr;
    }();
    const uint32 op = prim.mode.msbOn ? 4 : prim.mode.colorCalcBits;
    (this->*fns[prim.textured][prim.mode.gouraudEnable][op])(prim, m_fb[fbIndex].data(), m_meshFB[fbIndex].data(),
                                                             bandY0, bandY1);
}

// The VDP1's way of drawing: a line from each point of the edge A-D to the one across it on B-C, with a pixel more where
// a line steps sideways, so neighbouring lines leave no holes. Only the parts inside the clipping and the band are
// walked.
template <bool textured, bool gouraud, uint32 op>
void SoftwareVDPRenderer::Upscaler::RasterizeQuad(const Prim &prim, uint16 *fb, uint16 *mesh, sint32 bandY0,
                                                  sint32 bandY1) {
    static constexpr sint64 kOne = 1ll << 16, kHalf = kOne / 2;
    const bool meshEnable = prim.mode.meshEnable;
    const bool meshLayer = meshEnable && m_transparentMeshes, meshHoles = meshEnable && !m_transparentMeshes;
    const bool clearMesh = m_transparentMeshes && !meshLayer;
    const bool userInside = prim.mode.userClippingEnable && !prim.mode.clippingMode;
    const bool userOutside = prim.mode.userClippingEnable && prim.mode.clippingMode;
    const sint32 clipX0 = userInside ? std::max(prim.userX0, 0) : 0, clipX1 = prim.clipX;
    const sint32 clipY0 = std::max(userInside ? std::max(prim.userY0, 0) : 0, bandY0);
    const sint32 clipY1 = std::min(prim.clipY, bandY1 - 1);
    if (clipX0 > clipX1 || clipY0 > clipY1) {
        return;
    }
    const size_t pitch = size_t(kFBWidth) * scale;

    const auto plot = [&](sint32 x, sint32 y, uint16 src) {
        if (x < clipX0 || x > clipX1 || y < clipY0 || y > clipY1) {
            return;
        }
        if (userOutside && x >= prim.userX0 && x <= prim.userX1 && y >= prim.userY0 && y <= prim.userY1) {
            return;
        }
        if (meshHoles && ((x ^ y) & 1)) {
            return;
        }
        const size_t at = size_t(y) * pitch + x;
        uint16 dst = fb[at];
        if constexpr (op == 4) { // MSB On
            fb[at] = dst | 0x8000;
            return;
        } else if constexpr (op == 0) { // replace
            dst = src;
        } else if constexpr (op == 1) { // shadow
            if (dst & 0x8000) {
                dst = 0x8000 | ((dst >> 1) & 0x3DEF);
            }
        } else if constexpr (op == 2) { // half-luminance
            dst = (src & 0x8000) | ((src >> 1) & 0x3DEF);
        } else { // half-transparency
            dst = dst & 0x8000 ? 0x8000 | (((((src ^ dst) & 0x7BDE) >> 1) + (src & dst & 0x7FFF)) & 0x7FFF) : src;
        }
        if (meshLayer) {
            mesh[at] = dst;
        } else {
            fb[at] = dst;
            if (clearMesh) {
                mesh[at] = 0;
            }
        }
    };

    const auto span = [&](uint32 a, uint32 b) {
        return std::max(std::abs(prim.x[b] - prim.x[a]), std::abs(prim.y[b] - prim.y[a]));
    };
    const sint32 lines = std::max(span(0, 3), span(1, 2)); // the last line's number
    const auto step = [](sint64 from, sint64 to, sint32 count) { return count ? (to - from) * kOne / count : 0; };
    const sint64 lxStep = step(prim.x[0], prim.x[3], lines), lyStep = step(prim.y[0], prim.y[3], lines);
    const sint64 rxStep = step(prim.x[1], prim.x[2], lines), ryStep = step(prim.y[1], prim.y[2], lines);
    const auto channel = [&](uint32 corner, uint32 c) -> sint64 {
        const Color555 color = prim.gouraud[corner];
        return c == 0 ? color.r : c == 1 ? color.g : color.b;
    };

    for (sint32 i = 0; i <= lines; ++i) {
        const sint32 x1 = static_cast<sint32>((prim.x[0] * kOne + lxStep * i + kHalf) >> 16);
        const sint32 y1 = static_cast<sint32>((prim.y[0] * kOne + lyStep * i + kHalf) >> 16);
        const sint32 x2 = static_cast<sint32>((prim.x[1] * kOne + rxStep * i + kHalf) >> 16);
        const sint32 y2 = static_cast<sint32>((prim.y[1] * kOne + ryStep * i + kHalf) >> 16);
        if (std::max(x1, x2) < clipX0 || std::min(x1, x2) > clipX1 || std::max(y1, y2) < clipY0 ||
            std::min(y1, y2) > clipY1) {
            continue;
        }
        const sint32 dx = x2 - x1, dy = y2 - y1;
        const bool xMajor = std::abs(dx) >= std::abs(dy);
        const sint32 length = std::max(std::abs(dx), std::abs(dy)); // the last pixel's number

        // The part of the line inside the clipping, a pixel more at each end
        sint32 from = 0, to = length;
        const auto clip = [&](sint64 start, sint64 delta, sint32 low, sint32 high) {
            if (delta == 0) {
                return;
            }
            sint64 a = (low - 2 - start) * length / delta, b = (high + 2 - start) * length / delta;
            if (delta < 0) {
                std::swap(a, b);
            }
            from = static_cast<sint32>(std::max<sint64>(from, a - 1));
            to = static_cast<sint32>(std::min<sint64>(to, b + 1));
        };
        clip(x1, dx, clipX0, clipX1);
        clip(y1, dy, clipY0, clipY1);
        if (from > to) {
            continue;
        }

        const sint64 xStep = step(x1, x2, length), yStep = step(y1, y2, length);
        sint64 fx = x1 * kOne + kHalf + xStep * from, fy = y1 * kOne + kHalf + yStep * from;

        const uint32 *texels = nullptr;
        uint64 u = 0, uStep = 0;
        if constexpr (textured) {
            const uint32 v = static_cast<uint32>((uint64(i) * 2 + 1) * prim.texH / ((uint64(lines) + 1) * 2));
            texels = &m_texels[prim.texels + size_t(v) * prim.texW];
            uStep = (uint64(prim.texW) << 32) / (uint64(length) + 1);
            u = uStep / 2 + uStep * from;
        }

        std::array<sint32, 3> shade{}, shadeStep{};
        if constexpr (gouraud) {
            for (uint32 c = 0; c < 3; ++c) {
                const sint64 left = channel(0, c) * kOne + step(channel(0, c), channel(3, c), lines) * i;
                const sint64 right = channel(1, c) * kOne + step(channel(1, c), channel(2, c), lines) * i;
                const sint64 along = length ? (right - left) / length : 0;
                shade[c] = static_cast<sint32>(left + along * from + kHalf);
                shadeStep[c] = static_cast<sint32>(along);
            }
        }

        // Where the pixel that fills the corner goes when the line steps sideways: LineStepper's
        const bool sameSign = (x1 > x2) == (y1 > y2);
        sint32 lastX = static_cast<sint32>((fx - xStep) >> 16), lastY = static_cast<sint32>((fy - yStep) >> 16);
        if (from == 0) {
            lastX = x1;
            lastY = y1;
        }

        for (sint32 j = from; j <= to; ++j) {
            const sint32 x = static_cast<sint32>(fx >> 16), y = static_cast<sint32>(fy >> 16);
            const bool sideways = xMajor ? y != lastY : x != lastX;
            bool draw = true;
            uint16 color = prim.color;
            if constexpr (textured) {
                const uint32 texel = texels[std::min<uint32>(static_cast<uint32>(u >> 32), prim.texW - 1)];
                draw = texel & kOpaque;
                color = static_cast<uint16>(texel);
                u += uStep;
            }
            if (draw) {
                if constexpr (gouraud) {
                    const auto add = [&](uint32 c, uint32 shift) {
                        const sint32 value = ((color >> shift) & 31) + (shade[c] >> 16) - 16;
                        return std::clamp<sint32>(value, 0, 31) << shift;
                    };
                    color = (color & 0x8000) | add(0, 0) | add(1, 5) | add(2, 10);
                }
                plot(x, y, color);
                if (sideways) {
                    sameSign ? plot(x, lastY, color) : plot(lastX, y, color);
                }
            }
            if constexpr (gouraud) {
                for (uint32 c = 0; c < 3; ++c) {
                    shade[c] += shadeStep[c];
                }
            }
            lastX = x;
            lastY = y;
            fx += xStep;
            fy += yStep;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// VDP2: gathering the lines

void SoftwareVDPRenderer::Upscaler::VDP2Begin(bool clear) {
    VDP2Flush();
    const VDP2Regs &regs2 = r.VDP2GetRegs();
    const bool larger = r.m_HRes <= kMaxNormalResH && r.m_VRes <= kMaxNormalResV && !r.m_exclusiveMonitor &&
                        !regs2.TVMD.IsInterlaced();
    const uint32 width = larger ? r.m_HRes : 0, height = larger ? r.m_VRes : 0;
    if (clear || width != m_frameWidth || height != m_frameHeight) {
        std::fill(m_frame.begin(), m_frame.end(), 0xFF000000);
    }
    m_frameWidth = width;
    m_frameHeight = height;
}

uint32 *SoftwareVDPRenderer::Upscaler::Frame(uint32 &width, uint32 &height) {
    if (m_frameWidth == 0 || m_frameWidth != r.m_HRes || m_frameHeight != r.m_VRes) {
        return nullptr;
    }
    width = m_frameWidth * scale;
    height = m_frameHeight * scale;
    return m_frame.data();
}

// The coordinates VDP2CalcRotationParameterTables gives this line (it ran just before), with their fractions, and the
// next line's as far as can be told now: the pixels between them are found from both.
void SoftwareVDPRenderer::Upscaler::GatherRotation(Line &line, uint32 index) {
    const VDP2Regs &regs2 = line.regs;
    const RotationParams &params = regs2.rotParams[index];
    const RotationParamState &state = r.m_state.state2.rotParamStates[index];
    Rotation &out = line.rotation[index];
    RotationParamTable t{};
    t.ReadFrom(&r.VDP2GetVRAM()[((regs2.commonRotParams.baseAddress & 0xFFF7C) + index * 0x80) & 0x7FFFF]);

    if (index == 0) {
        line.spriteX = t.Xst + static_cast<sint32>(line.y) * t.deltaXst;
        line.spriteY = t.Yst + static_cast<sint32>(line.y) * t.deltaYst;
        line.spriteDX = t.deltaX;
        line.spriteDY = t.deltaY;
        line.spriteLineDX = t.deltaXst;
        line.spriteLineDY = t.deltaYst;
    }

    const bool perDot = params.coeffTableEnable && regs2.vramControl.perDotRotationCoeffs;
    for (uint32 next = 0; next < 2; ++next) {
        const sint32 Xst = state.Xst + (next ? t.deltaXst : 0), Yst = state.Yst + (next ? t.deltaYst : 0);
        uint32 KA = state.KA + (next ? t.dKAst : 0);
        sint32 scrX = (static_cast<sint64>(t.A) * (Xst - (t.Px << 10)) + static_cast<sint64>(t.B) * (Yst - (t.Py << 10)) +
                       static_cast<sint64>(t.C) * (t.Zst - (t.Pz << 10))) >>
                      10;
        sint32 scrY = (static_cast<sint64>(t.D) * (Xst - (t.Px << 10)) + static_cast<sint64>(t.E) * (Yst - (t.Py << 10)) +
                       static_cast<sint64>(t.F) * (t.Zst - (t.Pz << 10))) >>
                      10;
        sint32 Xp = (t.A * (t.Px - t.Cx) + t.B * (t.Py - t.Cy) + t.C * (t.Pz - t.Cz)) + (t.Cx << 10) + t.Mx;
        const sint32 Yp = (t.D * (t.Px - t.Cx) + t.E * (t.Py - t.Cy) + t.F * (t.Pz - t.Cz)) + (t.Cy << 10) + t.My;
        const sint32 scrXInc = (t.A * t.deltaX + t.B * t.deltaY) >> 10;
        const sint32 scrYInc = (t.D * t.deltaX + t.E * t.deltaY) >> 10;
        sint64 kx = t.kx, ky = t.ky;

        Coefficient coeff{};
        const auto fetch = [&] {
            if (!regs2.vramControl.perDotRotationCoeffs || r.VDP2CanFetchCoefficient(regs2, params, KA)) {
                coeff = r.VDP2FetchRotationCoefficient(regs2, params, KA);
            }
        };
        const auto apply = [&] {
            using enum CoefficientDataMode;
            switch (params.coeffDataMode) {
            case ScaleCoeffXY: kx = ky = coeff.value; break;
            case ScaleCoeffX: kx = coeff.value; break;
            case ScaleCoeffY: ky = coeff.value; break;
            case ViewpointX: Xp = coeff.value << 2; break;
            }
        };
        fetch();
        if (params.coeffTableEnable) {
            apply();
        }
        for (uint32 x = 0; x <= line.width; ++x) {
            out.coords[next][x] = {static_cast<sint32>(((kx * scrX) >> 16) + Xp),
                                   static_cast<sint32>(((ky * scrY) >> 16) + Yp)};
            out.transparent[next][x] = params.coeffTableEnable && coeff.transparent;
            scrX += scrXInc;
            scrY += scrYInc;
            if (perDot) {
                KA += t.dKAx;
                fetch();
                apply();
            }
        }
    }
}

bool SoftwareVDPRenderer::Upscaler::VDP2Line(uint32 y) {
    if (m_frameWidth == 0 || m_frameWidth != r.m_HRes || y >= m_frameHeight) {
        return false;
    }
    r.VDP2PrepareLine(y);

    const VDP2Regs &regs2 = r.VDP2GetRegs();
    const VDP2State &state2 = r.m_state.state2;
    Line &line = *m_lines[m_lineCount];
    line.y = y;
    line.width = m_frameWidth;
    line.regs = regs2;
    line.tvmr = r.VDP2GetVDP1TVMR();
    line.fbIndex = r.m_state.fbIndex.display;
    line.transparentMeshes = r.m_enhancements.transparentMeshes;
    line.layerEnabled = state2.layerEnabled;
    line.lineBack = state2.lineBackLayerState;
    line.rbgPages = state2.rbgPageBaseAddresses;

    if (regs2.TVMD.DISP) {
        const uint32 colorMode = regs2.vramControl.colorRAMMode;
        const uint32 width = line.width;

        // The windows, and Ymir's own sprite layer where something reads it: another layer's sprite window, or no larger
        // framebuffer to draw it from
        const bool rotation = regs2.bgEnabled[4] || regs2.bgEnabled[5];
        line.spriteScaled = !m_stale[line.fbIndex] && Supported(line.tvmr);
        if (line.tvmr.fbRotEnable && !rotation) {
            line.spriteScaled = false; // Ymir draws it with the coordinates of the last line that had a rotation
        }
        bool spriteWindow = regs2.colorCalcParams.windowSet.enabled[2];
        for (const auto &bgParams : regs2.bgParams) {
            spriteWindow |= bgParams.windowSet.enabled[2];
        }
        auto &attrs = r.m_spriteLayerAttrs[0];
        r.VDP2CalcWindow<false>(y, regs2, regs2.spriteParams.windowSet, std::span{attrs.window}.first(width));
        std::copy_n(attrs.window.begin(), width, line.spriteWindow.begin());
        if (spriteWindow || !line.spriteScaled) {
            using Fn = void (SoftwareVDPRenderer::*)(uint32, const VDP2Regs &);
            static constexpr auto fns = [] {
                std::array<std::array<std::array<Fn, 2>, 2>, 4> arr{};
                util::constexpr_for<4>([&](auto cm) {
                    constexpr uint32 mode = cm() <= 2 ? cm() : 2;
                    arr[cm()][0][0] = &SoftwareVDPRenderer::VDP2DrawSpriteLayer<mode, false, false, false>;
                    arr[cm()][0][1] = &SoftwareVDPRenderer::VDP2DrawSpriteLayer<mode, false, false, true>;
                    arr[cm()][1][0] = &SoftwareVDPRenderer::VDP2DrawSpriteLayer<mode, true, false, false>;
                    arr[cm()][1][1] = &SoftwareVDPRenderer::VDP2DrawSpriteLayer<mode, true, false, true>;
                });
                return arr;
            }();
            (r.*fns[colorMode][line.tvmr.fbRotEnable][line.transparentMeshes])(y, regs2);
            const auto copy = [&](const LayerOutput &layer, const SpriteLayerAttributes &from, auto &to) {
                for (uint32 x = 0; x < width; ++x) {
                    to[x] = {layer.pixels.color[x],   layer.pixels.priority[x],  layer.pixels.specialColorCalc[x],
                             from.colorCalcRatio[x], from.shadowOrWindow[x], from.specialType[x]};
                }
            };
            copy(r.m_layerOutputs[0][LYR_Sprite], attrs, line.spriteNative);
            if (line.transparentMeshes) {
                copy(r.m_meshLayerOutput[0], r.m_meshLayerAttrs[0], line.meshNative);
            }
        }
        r.VDP2CalcWindows<false, false>(y, regs2);
        std::copy_n(r.m_colorCalcWindow[0].begin(), width, line.colorCalcWindow.begin());
        std::copy_n(r.m_rotParamsWindow[0].begin(), width, line.rotParamWindow.begin());
        for (uint32 i = 0; i < 2; ++i) {
            std::copy_n(r.m_bgWindows[0][i].begin(), width, line.rbgWindow[i].begin());
        }

        // The rotation backgrounds. Ymir's own where a mosaic makes them coarse anyway, or for their line colours
        if (rotation) {
            GatherRotation(line, 0);
            GatherRotation(line, 1);
        }
        line.rbgScaled = {false, false};
        const auto drawRotationBG = [&]<uint32 index>() {
            if (!state2.layerEnabled[index + 1] || (index == 1 && !regs2.bgEnabled[5])) {
                return;
            }
            const BGParams &bgParams = regs2.bgParams[index];
            line.rbgScaled[index] = !bgParams.mosaicEnable;
            if (bgParams.mosaicEnable || bgParams.lineColorScreenEnable) {
                r.VDP2DrawRotationBG<index>(regs2, colorMode, false);
                std::copy_n(r.m_rbgLineColors[index].begin(), width, line.rbgLineColors[index].begin());
            }
        };
        drawRotationBG.template operator()<0>();
        drawRotationBG.template operator()<1>();
        if (!(regs2.bgEnabled[4] && regs2.bgEnabled[5])) {
            r.VDP2DrawNormalBG<0, false>(regs2, colorMode, false);
            r.VDP2DrawNormalBG<1, false>(regs2, colorMode, false);
            r.VDP2DrawNormalBG<2, false>(regs2, colorMode, false);
            r.VDP2DrawNormalBG<3, false>(regs2, colorMode, false);
        }
        for (uint32 i = 1; i < 6; ++i) {
            if (line.layerEnabled[i] && !(i <= 2 && line.rbgScaled[i - 1])) {
                const Pixels &from = r.m_layerOutputs[0][i].pixels;
                std::copy_n(from.color.begin(), width, line.layers[i].color.begin());
                std::copy_n(from.priority.begin(), width, line.layers[i].priority.begin());
                std::copy_n(from.specialColorCalc.begin(), width, line.layers[i].specialColorCalc.begin());
            }
        }
    }

    ++m_lineCount;
    // Without a VDP2 thread nothing says when what the lines read changes: composed at once
    if (m_lineCount == kLinesAtOnce || !r.m_threadedVDP2Rendering) {
        VDP2Flush();
    }
    r.VDP2FinishLine(y);
    return true;
}

void SoftwareVDPRenderer::Upscaler::VDP2Flush() {
    if (m_lineCount == 0) {
        return;
    }
    m_vdp2Workers.Run(m_lineCount * scale, [&](uint32 unit, uint32 worker) {
        Compose(*m_lines[unit / scale], unit % scale, *m_scratch[worker]);
    });
    m_lineCount = 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// VDP2: drawing them, on any thread

// VDP2DrawSpritePixel, for a pixel of a 16-bit framebuffer.
template <uint32 colorMode>
FORCE_INLINE SoftwareVDPRenderer::Upscaler::SpritePixel
SoftwareVDPRenderer::Upscaler::DrawSpritePixel(const Line &line, uint16 raw, bool window) {
    const SpriteParams &params = line.regs.spriteParams;
    SpritePixel out{};
    out.special = SpriteData::Special::Transparent;
    if (window) {
        return out;
    }
    if (params.mixedFormat && bit::test<15>(raw)) {
        if (params.type >= 8 ? bit::extract<0, 7>(raw) == 0
                             : params.type >= 2 && params.useSpriteWindow && bit::extract<0, 14>(raw) == 0) {
            return out;
        }
        out.color = ConvertRGB555to888(Color555{raw});
        out.priority = params.priorities[0];
        out.colorCalcRatio = params.colorCalcRatios[0];
        out.special = SpriteData::Special::Normal;
        return out;
    }
    const SpriteData data = VDP2DecodeSpriteData(params.type, raw);
    if (params.useSpriteWindow && params.spriteWindowEnabled && data.shadowOrWindow != params.spriteWindowInverted) {
        out.shadowOrWindow = true;
        return out;
    }
    out.color = r.VDP2FetchCRAMColor<colorMode>(0, params.colorDataOffset + data.colorData);
    out.priority = data.special == SpriteData::Special::Transparent && !data.shadowOrWindow
                       ? 0
                       : params.priorities[data.priority];
    out.specialColorCalc = true;
    out.colorCalcRatio = params.colorCalcRatios[data.colorCalcRatio];
    out.shadowOrWindow = data.shadowOrWindow;
    out.special = data.special;
    return out;
}

template <uint32 colorMode>
void SoftwareVDPRenderer::Upscaler::DrawSprites(const Line &line, uint32 subline, Scratch &s) {
    const uint32 width = line.width * scale;
    const bool meshes = line.transparentMeshes;
    const uint16 *fb = m_fb[line.fbIndex].data(), *mesh = m_meshFB[line.fbIndex].data();
    const size_t pitch = size_t(kFBWidth) * scale;

    // The framebuffer's pixels; kOutside: a rotated framebuffer's outside
    static constexpr uint32 kOutside = 0xFFFFFFFF;
    std::array<bool, kMaxWidth> outside;
    const bool rotated = line.tvmr.fbRotEnable;
    if (rotated) {
        const sint32 n = static_cast<sint32>(scale), sub = static_cast<sint32>(subline);
        const sint64 startX = line.spriteX * sint64(n) + line.spriteLineDX * sub;
        const sint64 startY = line.spriteY * sint64(n) + line.spriteLineDY * sub;
        for (uint32 x = 0; x < width; ++x) {
            const sint64 fbX = (startX + sint64(line.spriteDX) * x) >> 10, fbY = (startY + sint64(line.spriteDY) * x) >> 10;
            outside[x] = fbX < 0 || fbX >= sint64(pitch) || fbY < 0 || fbY >= sint64(kFBHeight) * n;
            const size_t at = outside[x] ? 0 : size_t(fbY) * pitch + size_t(fbX);
            s.spriteRaw[x] = outside[x] ? kOutside : fb[at] | (meshes ? uint32(mesh[at]) << 16 : 0);
        }
    } else {
        const size_t at = size_t((line.y % kFBHeight) * scale + subline) * pitch;
        for (uint32 x = 0; x < width; ++x) {
            s.spriteRaw[x] = fb[at + x] | (meshes ? uint32(mesh[at + x]) << 16 : 0);
        }
    }

    for (uint32 nx = 0, x = 0; nx < line.width; ++nx) {
        const bool window = line.spriteWindow[nx];
        for (uint32 i = 0; i < scale; ++i, ++x) {
            const uint32 raw = s.spriteRaw[x];
            s.same[x] = i > 0 && raw == s.spriteRaw[x - 1] && (!rotated || outside[x] == outside[x - 1]);
            if (s.same[x]) {
                s.sprite[x] = s.sprite[x - 1];
                if (meshes) {
                    s.mesh[x] = s.mesh[x - 1];
                }
                continue;
            }
            const bool none = window || (rotated && outside[x]);
            s.sprite[x] = DrawSpritePixel<colorMode>(line, static_cast<uint16>(raw), none);
            if (meshes) {
                s.mesh[x] = DrawSpritePixel<colorMode>(line, static_cast<uint16>(raw >> 16), none);
            }
        }
    }
}

void SoftwareVDPRenderer::Upscaler::DrawRotationBG(const Line &line, uint32 subline, uint32 bgIndex, Scratch &s) {
    using Fn = void (Upscaler::*)(const Line &, uint32, uint32, Scratch &);
    // [charMode][fourCellChar][colorFormat][colorMode]
    static constexpr auto fnScroll = [] {
        std::array<std::array<std::array<std::array<Fn, 4>, 8>, 2>, 3> arr{};
        util::constexpr_for<3 * 2 * 8 * 4>([&](auto index) {
            const uint32 fcc = bit::extract<0>(index());
            const uint32 cf = bit::extract<1, 3>(index());
            const uint32 cm = bit::extract<4, 5>(index());
            const uint32 chm = bit::extract<6, 7>(index());
            arr[chm][fcc][cf][cm] =
                &Upscaler::DrawRotationBGPixels<static_cast<CharacterMode>(chm), fcc,
                                                static_cast<ColorFormat>(cf <= 4 ? cf : 4), (cm <= 2 ? cm : 2), false>;
        });
        return arr;
    }();
    static constexpr auto fnBitmap = [] {
        std::array<std::array<Fn, 4>, 8> arr{};
        util::constexpr_for<8 * 4>([&](auto index) {
            const uint32 cf = bit::extract<0, 2>(index());
            const uint32 cm = bit::extract<3, 4>(index());
            arr[cf][cm] = &Upscaler::DrawRotationBGPixels<CharacterMode::TwoWord, false,
                                                          static_cast<ColorFormat>(cf <= 4 ? cf : 4),
                                                          (cm <= 2 ? cm : 2), true>;
        });
        return arr;
    }();
    const BGParams &bgParams = line.regs.bgParams[bgIndex];
    const uint32 cf = static_cast<uint32>(bgParams.colorFormat), cm = line.regs.vramControl.colorRAMMode;
    const auto chm = static_cast<uint32>(bgParams.twoWordChar ? CharacterMode::TwoWord
                                         : bgParams.extChar   ? CharacterMode::OneWordExtended
                                                              : CharacterMode::OneWordStandard);
    const Fn fn = bgParams.bitmap ? fnBitmap[cf][cm] : fnScroll[chm][bgParams.cellSizeShift ? 1 : 0][cf][cm];
    (this->*fn)(line, subline, bgIndex, s);
}

// VDP2DrawRotationScrollBG and VDP2DrawRotationBitmapBG, with coordinates for every one of the larger picture's pixels.
template <SoftwareVDPRenderer::CharacterMode charMode, bool fourCellChar, ColorFormat colorFormat, uint32 colorMode,
          bool bitmap>
void SoftwareVDPRenderer::Upscaler::DrawRotationBGPixels(const Line &line, uint32 subline, uint32 bgIndex, Scratch &s) {
    const VDP2Regs &regs2 = line.regs;
    const BGParams &bgParams = regs2.bgParams[bgIndex];
    const bool *window = line.rbgWindow[bgIndex].data();
    auto &out = s.rbg[bgIndex];
    std::array<VRAMFetcher, 2> fetchers;
    for (auto &fetcher : fetchers) {
        fetcher.Reset();
        fetcher.lastCharIndex = 0xFFFFFFFF;
        fetcher.lastCellX = 0xFF;
        fetcher.charDataAddress = 0xFFFFFFFF;
    }
    VRAMFetcher repeatFetcher = fetchers[0];
    const sint32 n = static_cast<sint32>(scale), sub = static_cast<sint32>(subline);

    // Coordinates further apart than this between two of the Saturn's pixels don't belong to one surface (the edge of a
    // floor, a table of unrelated lines): not mixed
    static constexpr sint32 kFar = 16 << 10;
    const auto near = [](CoordS32 a, CoordS32 b) {
        return std::abs(sint64(a.x()) - b.x()) <= kFar && std::abs(sint64(a.y()) - b.y()) <= kFar;
    };
    const auto mix = [n](CoordS32 a, CoordS32 b, sint32 i) {
        return CoordS32{a.x() + (b.x() - a.x()) * i / n, a.y() + (b.y() - a.y()) * i / n};
    };
    // The coordinates at one of the Saturn's pixels, `subline` of the way to the next line
    const auto at = [&](const Rotation &rot, uint32 x) {
        const CoordS32 here = rot.coords[0][x], below = rot.coords[1][x];
        return sub > 0 && !rot.transparent[1][x] && near(here, below) ? mix(here, below, sub) : here;
    };

    for (uint32 nx = 0, x = 0; nx < line.width; ++nx, x += scale) {
        RotParamSelector sel = RotParamB;
        if (bgIndex == 0) {
            using enum RotationParamMode;
            switch (regs2.commonRotParams.rotParamMode) {
            case RotationParamA: sel = RotParamA; break;
            case RotationParamB: sel = RotParamB; break;
            case Coefficient:
                sel = regs2.rotParams[0].coeffTableEnable && line.rotation[0].transparent[0][nx] ? RotParamB : RotParamA;
                break;
            case Window: sel = line.rotParamWindow[nx] ? RotParamB : RotParamA; break;
            }
        }
        const RotationParams &params = regs2.rotParams[sel];
        const Rotation &rot = line.rotation[sel];
        if (window[nx] || rot.transparent[0][nx]) {
            for (uint32 i = 0; i < scale; ++i) {
                out[x + i] = Pixel{};
                s.same[x + i] = s.same[x + i] && i > 0;
            }
            continue;
        }
        const bool fixed512 = params.screenOverProcess == ScreenOverProcess::Fixed512;
        const bool repeat = params.screenOverProcess == ScreenOverProcess::Repeat;
        const uint32 maxX = fixed512 ? 512 : bitmap ? bgParams.bitmapSizeH : (512 * 4) << params.pageShiftH;
        const uint32 maxY = fixed512 ? 512 : bitmap ? bgParams.bitmapSizeV : (512 * 4) << params.pageShiftV;

        const CoordS32 left = at(rot, nx), right = at(rot, nx + 1);
        const bool smooth = !rot.transparent[0][nx + 1] && near(left, right);
        CoordU32 last{};
        for (uint32 i = 0; i < scale; ++i) {
            const CoordS32 coord = smooth ? mix(left, right, static_cast<sint32>(i)) : left;
            const CoordU32 scroll{static_cast<uint32>(coord.x() >> 10), static_cast<uint32>(coord.y() >> 10)};
            if (i > 0 && scroll.x() == last.x() && scroll.y() == last.y()) {
                out[x + i] = out[x + i - 1];
                continue;
            }
            s.same[x + i] = false;
            last = scroll;
            if ((scroll.x() < maxX && scroll.y() < maxY) || repeat) {
                if constexpr (bitmap) {
                    out[x + i] = r.VDP2FetchBitmapPixel<colorFormat, colorMode>(bgParams, regs2, fetchers[sel],
                                                                               params.bitmapBaseAddress, scroll);
                } else {
                    out[x + i] = r.VDP2FetchScrollBGPixel<true, charMode, fourCellChar, colorFormat, colorMode>(
                        bgParams, regs2, line.rbgPages[sel][bgIndex], params.pageShiftH, params.pageShiftV, scroll,
                        fetchers[sel]);
                }
            } else if (!bitmap && params.screenOverProcess == ScreenOverProcess::RepeatChar) {
                static constexpr bool largePalette = colorFormat != ColorFormat::Palette16;
                static constexpr bool extChar = charMode == CharacterMode::OneWordExtended;
                repeatFetcher.currChar = r.VDP2ExtractOneWordCharacter<fourCellChar, largePalette, extChar>(
                    bgParams, params.screenOverPatternName);
                out[x + i] = r.VDP2FetchCharacterPixel<colorFormat, colorMode>(
                    bgParams, regs2, repeatFetcher, CoordU32{scroll.x() & 7, scroll.y() & 7}, 0);
            } else {
                out[x + i] = Pixel{};
            }
        }
    }
}

// VDP2ComposeLine, a pixel at a time. Where a pixel is made of the same as the one before, so is the result.
void SoftwareVDPRenderer::Upscaler::Compose(const Line &line, uint32 subline, Scratch &s) {
    const VDP2Regs &regs2 = line.regs;
    const uint32 width = line.width * scale;
    uint32 *output = &m_frame[size_t(line.y * scale + subline) * width];
    if (!regs2.TVMD.DISP) {
        std::fill_n(output, width, 0xFF000000 | (regs2.borderColorModeLatch ? line.lineBack.backColor.u32 : 0));
        return;
    }

    // --- The layers
    const bool meshes = line.transparentMeshes;
    if (line.spriteScaled) {
        switch (regs2.vramControl.colorRAMMode) {
        case 0: DrawSprites<0>(line, subline, s); break;
        case 1: DrawSprites<1>(line, subline, s); break;
        default: DrawSprites<2>(line, subline, s); break;
        }
    } else {
        for (uint32 nx = 0, x = 0; nx < line.width; ++nx) {
            for (uint32 i = 0; i < scale; ++i, ++x) {
                s.sprite[x] = line.spriteNative[nx];
                s.mesh[x] = line.meshNative[nx];
                s.same[x] = i > 0;
            }
        }
    }
    for (uint32 i = 0; i < 2; ++i) {
        if (line.rbgScaled[i]) {
            DrawRotationBG(line, subline, i, s);
        }
    }

    // --- What holds for the whole line
    const auto &calc = regs2.colorCalcParams;
    const SpriteParams &spriteParams = regs2.spriteParams;
    const bool normalTVMode = regs2.TVMD.HRESOn < 2;
    const bool gradation = normalTVMode && regs2.vramControl.colorRAMMode == 0 && calc.colorGradEnable;
    const bool extended = normalTVMode && calc.extendedColorCalcEnable && !gradation;
    const bool restricted = regs2.restrictedColorCalc;
    const Color888 backColor = line.lineBack.backColor;

    std::array<bool, 8> layerCalc{}, layerShadow{}, layerLineColor{}, layerOffset{};
    std::array<uint8, 8> layerRatio{};
    for (uint32 layer = LYR_RBG0; layer <= LYR_NBG3; ++layer) {
        const BGParams &bgParams = regs2.bgParams[layer - LYR_RBG0];
        layerCalc[layer] = bgParams.colorCalcEnable && !(restricted && IsPaletteColorFormat(bgParams.colorFormat));
        layerShadow[layer] = bgParams.shadowEnable;
        layerLineColor[layer] = !gradation && bgParams.lineColorScreenEnable;
        layerRatio[layer] = bgParams.colorCalcRatio;
    }
    layerCalc[LYR_Back] = regs2.backScreenParams.colorCalcEnable;
    layerShadow[LYR_Back] = regs2.backScreenParams.shadowEnable;
    layerRatio[LYR_Back] = regs2.backScreenParams.colorCalcRatio;
    layerLineColor[LYR_Sprite] = !gradation && spriteParams.lineColorScreenEnable;
    for (uint32 layer = LYR_Sprite; layer <= LYR_Back; ++layer) {
        layerOffset[layer] =
            regs2.colorOffsetEnable[layer] && regs2.colorOffset[regs2.colorOffsetSelect[layer]].nonZero;
    }

    const auto spriteCondition = [&](uint8 priority, bool msb) {
        using enum SpriteColorCalculationCondition;
        switch (spriteParams.colorCalcCond) {
        case PriorityLessThanOrEqual: return priority <= spriteParams.colorCalcValue;
        case PriorityEqual: return priority == spriteParams.colorCalcValue;
        case PriorityGreaterThanOrEqual: return priority >= spriteParams.colorCalcValue;
        case MsbEqualsOne: return msb;
        }
        util::unreachable();
    };
    const auto calcEnabled = [&](uint32 layer, uint32 x) {
        if (layer == LYR_Sprite) {
            const SpritePixel &sprite = s.sprite[x];
            return spriteParams.colorCalcEnable && !(restricted && sprite.specialColorCalc) &&
                   spriteCondition(sprite.priority, sprite.color.msb);
        }
        return layerCalc[layer];
    };
    const auto isScaledRBG = [&](uint32 layer) {
        return (layer == LYR_RBG0 || layer == LYR_NBG0_RBG1) && line.rbgScaled[layer - LYR_RBG0];
    };
    const auto color = [&](uint32 layer, uint32 x, uint32 nx) -> Color888 {
        if (layer == LYR_Back) {
            return backColor;
        } else if (layer == LYR_Sprite) {
            return s.sprite[x].color;
        } else if (isScaledRBG(layer)) {
            return s.rbg[layer - LYR_RBG0][x].color;
        }
        return line.layers[layer].color[nx];
    };
    const auto blend = [&](Color888 top, Color888 bottom, uint32 ratio) {
        if (calc.useAdditiveBlend) {
            top.r = std::min<uint32>(top.r + bottom.r, 255);
            top.g = std::min<uint32>(top.g + bottom.g, 255);
            top.b = std::min<uint32>(top.b + bottom.b, 255);
        } else {
            const int weight = static_cast<int>(ratio);
            top.r = int(bottom.r) + (((int(top.r) - int(bottom.r)) * weight) >> 5);
            top.g = int(bottom.g) + (((int(top.g) - int(bottom.g)) * weight) >> 5);
            top.b = int(bottom.b) + (((int(top.b) - int(bottom.b)) * weight) >> 5);
        }
        return top;
    };
    const auto offset = [&](Color888 c, uint32 layer) {
        const auto &colorOffset = regs2.colorOffset[regs2.colorOffsetSelect[layer]];
        return Color888{.r = kColorOffsetLUT[colorOffset.r][c.r],
                        .g = kColorOffsetLUT[colorOffset.g][c.g],
                        .b = kColorOffsetLUT[colorOffset.b][c.b]};
    };

    // --- The three topmost layers of each pixel: (priority << 3) | (7 - layer), the highest first
    static constexpr uint8 kBackKey = LYR_Back ^ 7;
    for (uint32 nx = 0, x = 0; nx < line.width; ++nx) {
        // the flat backgrounds are the same for the whole block
        std::array<uint8, 3> base{kBackKey, kBackKey, kBackKey};
        const auto push = [](std::array<uint8, 3> &stack, uint8 key) {
            if (key > stack[0]) {
                stack = {key, stack[0], stack[1]};
            } else if (key > stack[1]) {
                stack = {stack[0], key, stack[1]};
            } else if (key > stack[2]) {
                stack[2] = key;
            }
        };
        for (uint32 layer = LYR_RBG0; layer <= LYR_NBG3; ++layer) {
            if (line.layerEnabled[layer] && !isScaledRBG(layer) && line.layers[layer].priority[nx] != 0) {
                push(base, (line.layers[layer].priority[nx] << 3) | (layer ^ 7));
            }
        }
        for (uint32 i = 0; i < scale; ++i, ++x) {
            if (s.same[x]) {
                s.stack[x] = s.stack[x - 1];
                continue;
            }
            auto stack = base;
            for (uint32 k = 0; k < 2; ++k) {
                if (line.rbgScaled[k] && line.layerEnabled[k + 1] && s.rbg[k][x].priority != 0) {
                    push(stack, (s.rbg[k][x].priority << 3) | ((k + LYR_RBG0) ^ 7));
                }
            }
            const SpritePixel &sprite = s.sprite[x];
            if (line.layerEnabled[LYR_Sprite] && sprite.priority != 0 && sprite.special == SpriteData::Special::Normal) {
                push(stack, (sprite.priority << 3) | (LYR_Sprite ^ 7));
            }
            s.stack[x] = stack;
        }
    }
    const auto layerAt = [&](uint32 x, uint32 i) -> uint32 { return ~s.stack[x][i] & 7u; };

    // --- Colour gradation blurs a layer sideways, over the Saturn's pixels to the left
    uint32 gradLayer = LYR_Invalid;
    if (gradation) {
        static constexpr LayerIndex kGradLayers[] = {LYR_Sprite,    LYR_RBG0, LYR_NBG0_RBG1, LYR_Invalid,
                                                     LYR_NBG1_EXBG, LYR_NBG2, LYR_NBG3,      LYR_Invalid};
        gradLayer = kGradLayers[static_cast<size_t>(calc.colorGradScreen)];
        for (uint32 x = 0; x < width; ++x) {
            s.gradationMask[x] = layerAt(x, 0) == gradLayer || layerAt(x, 1) == gradLayer;
        }
    }

    // --- The pixels
    for (uint32 nx = 0, x = 0; nx < line.width; ++nx) {
        for (uint32 i = 0; i < scale; ++i, ++x) {
            if (s.same[x] && !gradation) {
                output[x] = output[x - 1];
                continue;
            }
            const uint32 layer0 = layerAt(x, 0), layer1 = layerAt(x, 1);
            const uint8 priority0 = s.stack[x][0] >> 3;
            const SpritePixel &sprite = s.sprite[x];
            const Color888 color0 = color(layer0, x, nx);
            Color888 result = color0;

            // Where the transparent mesh layer goes: over the first layer it isn't beneath
            uint32 meshOver = 0xFF;
            if (meshes && line.layerEnabled[LYR_Sprite] && s.mesh[x].priority != 0 &&
                s.mesh[x].special == SpriteData::Special::Normal) {
                for (uint32 k = 0; k < 3; ++k) {
                    if (s.mesh[x].priority >= (s.stack[x][k] >> 3)) {
                        meshOver = k;
                        break;
                    }
                }
            }

            bool calculate = !line.colorCalcWindow[nx] && calcEnabled(layer0, x);
            if (calculate && layer0 != LYR_Sprite && layer0 != LYR_Back) {
                calculate = isScaledRBG(layer0) ? s.rbg[layer0 - LYR_RBG0][x].specialColorCalc
                                                : line.layers[layer0].specialColorCalc[nx];
            }
            if (calculate) {
                Color888 color1 = color(layer1, x, nx);
                uint32 ratioLayer1 = layer1;
                const bool lineColor = layerLineColor[layer0];
                Color888 lineColorValue = line.lineBack.lineColor;
                if (layer0 == LYR_RBG0 || (layer0 == LYR_NBG0_RBG1 && regs2.bgEnabled[5])) {
                    lineColorValue = line.rbgLineColors[layer0 - LYR_RBG0][nx];
                }
                if (gradation) {
                    if (gradLayer <= LYR_NBG3 && s.gradationMask[x]) {
                        ratioLayer1 = gradLayer;
                        color1 = color(gradLayer, x, nx);
                        if (nx == 1) {
                            color1 = AverageRGB888(color(gradLayer, x - scale, nx - 1), color1);
                        } else if (nx >= 2 && s.gradationMask[x - 2 * scale]) {
                            color1 = AverageRGB888(AverageRGB888(color(gradLayer, x - 2 * scale, nx - 2),
                                                                 color(gradLayer, x - scale, nx - 1)),
                                                   color1);
                        }
                    }
                } else if (extended) {
                    if (calcEnabled(layer1, x)) {
                        const uint32 layer2 = layerAt(x, 2);
                        Color888 color2 = color(layer2, x, nx);
                        if (meshOver == 2) {
                            color2 = AverageRGB888(color2, s.mesh[x].color);
                        }
                        color1 = AverageRGB888(color1, color2);
                    }
                    if (lineColor) {
                        color1 = regs2.lineScreenParams.colorCalcEnable ? AverageRGB888(color1, lineColorValue)
                                                                        : lineColorValue;
                    }
                } else if (lineColor) {
                    color1 = lineColorValue;
                }
                if (meshOver == 1) {
                    color1 = AverageRGB888(color1, s.mesh[x].color);
                }
                uint32 ratio;
                if (calc.useSecondScreenRatio && lineColor) {
                    ratio = regs2.lineScreenParams.colorCalcRatio;
                } else {
                    const uint32 layer = calc.useSecondScreenRatio ? ratioLayer1 : layer0;
                    ratio = layer == LYR_Sprite ? sprite.colorCalcRatio : layerRatio[layer];
                }
                result = blend(color0, color1, ratio);
            }

            // Shadow: the sprite layer's, when it isn't beneath the topmost layer
            if (sprite.priority >= priority0) {
                const bool msbShadow = !spriteParams.useSpriteWindow && sprite.shadowOrWindow;
                if (sprite.special == SpriteData::Special::Shadow || msbShadow) {
                    if (layer0 == LYR_Sprite ? sprite.shadowOrWindow : layerShadow[layer0]) {
                        result.u32 = (result.u32 >> 1) & 0x7F7F7F;
                    }
                }
            }
            if (layerOffset[layer0]) {
                result = offset(result, layer0);
            }
            if (meshOver == 0) {
                Color888 meshColor = s.mesh[x].color;
                if (spriteParams.colorCalcEnable && spriteCondition(s.mesh[x].priority, sprite.color.msb)) {
                    meshColor = blend(meshColor, result, s.mesh[x].colorCalcRatio);
                }
                if (layerOffset[LYR_Sprite]) {
                    meshColor = offset(meshColor, LYR_Sprite);
                }
                result = AverageRGB888(result, meshColor);
            }
            output[x] = result.u32 | 0xFF000000;
        }
    }
}

} // namespace ymir::vdp
