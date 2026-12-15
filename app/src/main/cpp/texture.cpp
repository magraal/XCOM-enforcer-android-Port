#include "engine.h"
#include <cstring>
#include <algorithm>
#include <cmath>

namespace xcom {

static void WritePixel(std::vector<uint8_t>& out, size_t idx, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (idx + 3 >= out.size()) return;
    out[idx + 0] = r;
    out[idx + 1] = g;
    out[idx + 2] = b;
    out[idx + 3] = a;
}

static void Decode565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) {
    r = static_cast<uint8_t>(((c >> 11) & 0x1F) * 255 / 31);
    g = static_cast<uint8_t>(((c >> 5) & 0x3F) * 255 / 63);
    b = static_cast<uint8_t>((c & 0x1F) * 255 / 31);
}

static bool DecodeDXTGeneric(const uint8_t* src, size_t srcSize, int w, int h,
                             int format, std::vector<uint8_t>& out) {
    if (w <= 0 || h <= 0) return false;
    int bw = (w + 3) / 4;
    int bh = (h + 3) / 4;
    size_t blockSize = (format == 1) ? 8 : 16;
    if (srcSize < static_cast<size_t>(bw * bh) * blockSize) return false;
    out.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 0);
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = src + (static_cast<size_t>(by * bw + bx) * blockSize);
            uint8_t alphaRow[4];
            uint8_t alphas[16];
            for (int i = 0; i < 16; ++i) alphas[i] = 255;
            const uint8_t* colorBlk = blk;
            if (format == 3) {
                // DXT3: 4-bit alpha per pixel, row major nibbles.
                for (int y = 0; y < 4; ++y) {
                    uint16_t row = ReadU16LE(blk + y * 2);
                    for (int x = 0; x < 4; ++x)
                        alphas[y * 4 + x] = static_cast<uint8_t>(((row >> (x * 4)) & 0xF) * 17);
                    (void)alphaRow;
                }
                colorBlk = blk + 8;
            } else if (format == 5) {
                uint8_t a0 = blk[0];
                uint8_t a1 = blk[1];
                int av[8];
                av[0] = a0; av[1] = a1;
                if (a0 > a1) {
                    for (int i = 0; i < 6; ++i) av[2 + i] = ((6 - i) * a0 + (1 + i) * a1) / 7;
                } else {
                    for (int i = 0; i < 4; ++i) av[2 + i] = ((4 - i) * a0 + (1 + i) * a1) / 5;
                    av[6] = 0; av[7] = 255;
                }
                uint64_t bits = 0;
                for (int i = 0; i < 6; ++i) bits |= static_cast<uint64_t>(blk[2 + i]) << (i * 8);
                for (int i = 0; i < 16; ++i) {
                    int idx = static_cast<int>((bits >> (i * 3)) & 7ull);
                    alphas[i] = static_cast<uint8_t>(av[idx]);
                }
                colorBlk = blk + 8;
            }
            uint16_t c0 = ReadU16LE(colorBlk + 0);
            uint16_t c1 = ReadU16LE(colorBlk + 2);
            uint32_t indices = ReadU32LE(colorBlk + 4);
            uint8_t r0, g0, b0, r1, g1, b1;
            Decode565(c0, r0, g0, b0);
            Decode565(c1, r1, g1, b1);
            uint8_t cr[4], cg[4], cb[4];
            uint8_t ca[4];
            cr[0] = r0; cg[0] = g0; cb[0] = b0; ca[0] = 255;
            cr[1] = r1; cg[1] = g1; cb[1] = b1; ca[1] = 255;
            if (c0 > c1 || format != 1) {
                cr[2] = static_cast<uint8_t>((2 * r0 + r1) / 3);
                cg[2] = static_cast<uint8_t>((2 * g0 + g1) / 3);
                cb[2] = static_cast<uint8_t>((2 * b0 + b1) / 3);
                ca[2] = 255;
                cr[3] = static_cast<uint8_t>((r0 + 2 * r1) / 3);
                cg[3] = static_cast<uint8_t>((g0 + 2 * g1) / 3);
                cb[3] = static_cast<uint8_t>((b0 + 2 * b1) / 3);
                ca[3] = 255;
            } else {
                cr[2] = static_cast<uint8_t>((r0 + r1) / 2);
                cg[2] = static_cast<uint8_t>((g0 + g1) / 2);
                cb[2] = static_cast<uint8_t>((b0 + b1) / 2);
                ca[2] = 255;
                cr[3] = 0; cg[3] = 0; cb[3] = 0; ca[3] = 0;
            }
            for (int y = 0; y < 4; ++y) {
                for (int x = 0; x < 4; ++x) {
                    int px = bx * 4 + x;
                    int py = by * 4 + y;
                    if (px >= w || py >= h) continue;
                    int pi = y * 4 + x;
                    int ci = static_cast<int>((indices >> (pi * 2)) & 3u);
                    size_t o = (static_cast<size_t>(py) * static_cast<size_t>(w) + static_cast<size_t>(px)) * 4;
                    uint8_t a = alphas[pi];
                    if (format == 1 && ca[ci] == 0) a = 0;
                    WritePixel(out, o, cr[ci], cg[ci], cb[ci], a);
                }
            }
        }
    }
    return true;
}

bool DecodeDXT1(const uint8_t* src, size_t srcSize, int w, int h, std::vector<uint8_t>& out) {
    return DecodeDXTGeneric(src, srcSize, w, h, 1, out);
}
bool DecodeDXT3(const uint8_t* src, size_t srcSize, int w, int h, std::vector<uint8_t>& out) {
    return DecodeDXTGeneric(src, srcSize, w, h, 3, out);
}
bool DecodeDXT5(const uint8_t* src, size_t srcSize, int w, int h, std::vector<uint8_t>& out) {
    return DecodeDXTGeneric(src, srcSize, w, h, 5, out);
}

bool DecodeP8(const uint8_t* src, size_t srcSize, int w, int h,
              const uint8_t* paletteRGBA, std::vector<uint8_t>& out) {
    if (!src || w <= 0 || h <= 0) return false;
    if (srcSize < static_cast<size_t>(w) * static_cast<size_t>(h)) return false;
    out.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 0);
    for (int i = 0; i < w * h; ++i) {
        uint8_t idx = src[i];
        size_t o = static_cast<size_t>(i) * 4;
        if (paletteRGBA) {
            size_t po = static_cast<size_t>(idx) * 4;
            WritePixel(out, o, paletteRGBA[po + 0], paletteRGBA[po + 1], paletteRGBA[po + 2], paletteRGBA[po + 3]);
        } else {
            WritePixel(out, o, idx, idx, idx, 255);
        }
    }
    return true;
}

namespace {

struct TexProps {
    int32_t palette = 0;
    int32_t sourceTexture = 0; // procedural textures (WetTexture etc.)
    int32_t uSize = 0, vSize = 0;
    int32_t uBits = 0, vBits = 0;
    bool masked = false;
    bool hasUSize = false, hasVSize = false;
};

// Tagged property list (FPropertyTag stream), verified on 1500+ Enforcer
// textures: compact nameIdx (0 = terminator), u8 info, optional struct
// name, optional array index, then the value.
bool ParseTextureProps(const uint8_t* s, size_t n, const Package& pkg,
                       size_t& outOff, TexProps& tp) {
    ByteReader r(s, n);
    size_t guard = 0;
    while (!r.Eof() && guard++ < 64) {
        int32_t nameIdx = r.CompactInt();
        if (nameIdx == 0) break;
        if (r.Eof()) return false;
        uint8_t info = r.U8();
        int typ = info & 0x0F;
        int sizeCode = (info >> 4) & 7;
        bool arrayFlag = (info & 0x80) != 0;
        if (typ == 10) {
            r.CompactInt(); // struct name
        }
        size_t sz = 0;
        switch (sizeCode) {
            case 0: sz = 1; break;
            case 1: sz = 2; break;
            case 2: sz = 4; break;
            case 3: sz = 12; break;
            case 4: sz = 16; break;
            case 5: sz = r.U8(); break;
            case 6: sz = r.U16(); break;
            default: sz = r.U32(); break;
        }
        if (arrayFlag && typ != 3) {
            // Array index is a compact int (one byte when the value fits
            // in 6 bits, e.g. 0x00 or 0x01; the sign bit must not be read
            // as a continuation). The old code skipped 0 bytes for values
            // <0x40, desyncing every later property and the terminator;
            // that made any texture whose last tag is an array (e.g.
            // Fractals Water1 / forcefield1, "InternalTime" array) fail
            // the mip search. Verified at Fractals #21 (nameIdx 2,
            // info 0xa2, index 01, i32 value, then 00 terminator at 77).
            r.CompactInt();
        }
        const std::string pname = pkg.Name(nameIdx);
        switch (typ) {
            case 1: {
                uint8_t v = r.U8();
                if (pname == "UBits") tp.uBits = v;
                else if (pname == "VBits") tp.vBits = v;
                break;
            }
            case 2: {
                int32_t v = r.I32();
                if (pname == "USize") { tp.uSize = v; tp.hasUSize = true; }
                else if (pname == "VSize") { tp.vSize = v; tp.hasVSize = true; }
                break;
            }
            case 3: {
                if (pname == "bMasked") tp.masked = arrayFlag;
                break;
            }
            case 4: r.Skip(4); break;
            case 5: {
                int32_t v = r.CompactInt();
                if (pname == "Palette") tp.palette = v;
                else if (pname == "SourceTexture") tp.sourceTexture = v;
                break;
            }
            case 6: case 8: r.CompactInt(); break;
            case 9: case 10: case 11: case 12: default: r.Skip(sz); break;
            case 13: {
                int32_t len = r.CompactInt();
                if (len < 0 || static_cast<size_t>(len) > r.Remaining()) return false;
                r.Skip(static_cast<size_t>(len));
                break;
            }
        }
    }
    outOff = r.Pos();
    return true;
}

struct MipRec {
    int w = 0, h = 0;
    uint8_t ub = 0, vb = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;
};

// Mip chain: [u32 abs offset of this record's Width field][compact size]
// [P8 data w*h][u32 w][u32 h][u8 ub][u8 vb], repeated until serial end.
bool ParseMipChain(const uint8_t* serial, size_t size, size_t baseAbs,
                   size_t start, std::vector<MipRec>& out) {
    out.clear();
    if (start >= size) return false;
    ByteReader r(serial, size);
    size_t off = start;
    while (off < size) {
        if (size - off < 10) return false;
        uint32_t selfOff = ReadU32LE(serial + off);
        r.Seek(off + 4);
        int32_t sz = r.CompactInt();
        size_t dataPos = r.Pos();
        if (sz < 1 || static_cast<size_t>(sz) > size - dataPos) return false;
        size_t widthFieldPos = dataPos + static_cast<size_t>(sz);
        if (widthFieldPos + 10 > size) return false;
        if (static_cast<uint64_t>(baseAbs) + widthFieldPos != selfOff) return false;
        int w = static_cast<int>(ReadU32LE(serial + widthFieldPos));
        int h = static_cast<int>(ReadU32LE(serial + widthFieldPos + 4));
        uint8_t ub = serial[widthFieldPos + 8];
        uint8_t vb = serial[widthFieldPos + 9];
        if (w < 1 || h < 1 || w > 4096 || h > 4096 || ub > 13 || vb > 13) return false;
        if (static_cast<size_t>(sz) != static_cast<size_t>(w) * static_cast<size_t>(h)) return false;
        MipRec m;
        m.w = w; m.h = h; m.ub = ub; m.vb = vb;
        m.data = serial + dataPos;
        m.size = static_cast<size_t>(sz);
        out.push_back(m);
        off = widthFieldPos + 10;
    }
    if (off != size || out.empty()) return false;
    for (size_t i = 0; i < out.size(); ++i) {
        int ew = std::max(1, out[0].w >> i);
        int eh = std::max(1, out[0].h >> i);
        if (out[i].w != ew || out[i].h != eh) return false;
    }
    return true;
}

} // namespace

static bool DecodeTextureFromPackageRec(const Package& pkg, int32_t exportIdx, TextureImage& out, int depth) {
    out = TextureImage();
    if (!pkg.IsExport(exportIdx)) return false;
    const ExportEntry& ex = pkg.Export(exportIdx);
    const std::vector<uint8_t>& file = pkg.Data();
    if (ex.serialSize < 16 || ex.serialOffset < 0) return false;
    if (static_cast<size_t>(ex.serialOffset) + static_cast<size_t>(ex.serialSize) > file.size()) return false;
    const uint8_t* serial = file.data() + ex.serialOffset;
    const size_t size = static_cast<size_t>(ex.serialSize);

    TexProps tp;
    size_t propsEnd = 0;
    bool propsOk = ParseTextureProps(serial, size, pkg, propsEnd, tp);
    std::vector<MipRec> mips;
    bool found = false;
    // The mip chain starts shortly after the property block (a fixed
    // 14-byte header sits in between on most textures, and some textures
    // carry extra trailing properties). The self-offset check makes the
    // search unambiguous.
    size_t lo = propsOk ? (propsEnd > 32 ? propsEnd - 32 : 0) : 0;
    size_t hi = propsOk ? std::min<size_t>(size, propsEnd + 48) : std::min<size_t>(size, 300);
    // The mip chain can sit after the terminator plus a 14-byte header, but
    // a few writes put more gap in between; the self-offset check in
    // ParseMipChain is exact, so also scan a wider head window as a safety
    // net (a false hit would have to satisfy every level size and offset).
    size_t hiWide = std::min<size_t>(size, 1024);
    for (size_t p = lo; p < hi; ++p) {
        if (ParseMipChain(serial, size, static_cast<size_t>(ex.serialOffset), p, mips)) {
            found = true;
            break;
        }
    }
    if (!found) {
        for (size_t p = hi; p < hiWide; ++p) {
            if (ParseMipChain(serial, size, static_cast<size_t>(ex.serialOffset), p, mips)) {
                found = true;
                break;
            }
        }
    }
    if (!found || mips.empty()) {
        // Procedural effect textures (WetTexture, FireTexture, ...) carry a
        // SourceTexture reference to a regular Texture in the same package
        // (e.g. Fractals.Forcefield1-A -> forcefield1). Draw that texture.
        if (depth < 4 && tp.sourceTexture != 0 && tp.sourceTexture != exportIdx &&
            pkg.IsExport(tp.sourceTexture)) {
            if (DecodeTextureFromPackageRec(pkg, tp.sourceTexture, out, depth + 1)) return true;
            // SourceTexture may be an import (negative index, e.g.
            // Fractals.Gwater01b -> -12 in another package); the caller
            // has no cross-package resolver for that link, so fall
            // through to the solid-color fallback below.
        }
        // FireTexture and similar effect-only classes have no pixel data
        // at all: their serial holds spark parameters plus a Palette
        // reference (verified on Fractals #29 PowerSource, #43
        // Fireball01, #27 greenliquid: sizes 320-1840 bytes, no mip
        // chain anywhere). Draw a solid texture in the palette's mean
        // color so the batch is not skipped (a missing batch draws
        // nothing, which reads as a hole in the world).
        {
            std::string cls = pkg.ObjectClass(exportIdx);
            bool effectOnly = cls == "FireTexture" || cls == "WaterTexture" ||
                              cls == "WetTexture" || cls == "IceTexture";
            // WetTexture serials carry no USize/VSize (verified on
            // Fractals #41 Water1-A), so use a default 64x64 block then;
            // FireTexture writes carry their real size.
            int fw = (tp.uSize >= 1 && tp.uSize <= 4096) ? tp.uSize : 64;
            int fh = (tp.vSize >= 1 && tp.vSize <= 4096) ? tp.vSize : 64;
            if (effectOnly) {
                uint8_t r = 128, g = 128, b = 128;
                if (tp.palette > 0 && pkg.IsExport(tp.palette) &&
                    pkg.ObjectClass(tp.palette) == "Palette") {
                    const ExportEntry& pe = pkg.Export(tp.palette);
                    if (pe.serialSize >= 1027 && pe.serialOffset >= 0 &&
                        static_cast<size_t>(pe.serialOffset) + 1027 <= file.size()) {
                        const uint8_t* pal = file.data() + pe.serialOffset + 3;
                        uint32_t sr = 0, sg = 0, sb = 0, n = 0;
                        for (int i = 0; i < 256; ++i) {
                            sr += pal[i * 4 + 0]; sg += pal[i * 4 + 1]; sb += pal[i * 4 + 2]; ++n;
                        }
                        if (n) { r = static_cast<uint8_t>(sr / n); g = static_cast<uint8_t>(sg / n); b = static_cast<uint8_t>(sb / n); }
                    }
                }
                out.width = fw;
                out.height = fh;
                out.rgba.assign(static_cast<size_t>(out.width) * out.height * 4, 255);
                for (size_t i = 0; i + 3 < out.rgba.size(); i += 4) {
                    out.rgba[i] = r; out.rgba[i + 1] = g; out.rgba[i + 2] = b; out.rgba[i + 3] = 255;
                }
                out.valid = true;
                return true;
            }
        }
        return false;
    }

    std::vector<uint8_t> palette;
    if (tp.palette > 0 && pkg.IsExport(tp.palette)) {
        const ExportEntry& pe = pkg.Export(tp.palette);
        if (pkg.ObjectClass(tp.palette) == "Palette" && pe.serialSize >= 1027 && pe.serialOffset >= 0 &&
            static_cast<size_t>(pe.serialOffset) + 1027 <= file.size()) {
            palette.assign(file.begin() + pe.serialOffset + 3, file.begin() + pe.serialOffset + 3 + 1024);
        }
    }

    const MipRec& m = mips[0];
    if (!DecodeP8(m.data, m.size, m.w, m.h, palette.empty() ? nullptr : palette.data(), out.rgba)) return false;
    for (size_t i = 3; i < out.rgba.size(); i += 4) out.rgba[i] = 255; // world textures are opaque
    out.width = m.w;
    out.height = m.h;
    out.valid = true;
    (void)tp.uSize; (void)tp.vSize; (void)tp.uBits; (void)tp.vBits; (void)tp.masked;
    (void)tp.hasUSize; (void)tp.hasVSize;
    return true;
}

bool DecodeTextureFromPackage(const Package& pkg, int32_t exportIdx, TextureImage& out) {
    return DecodeTextureFromPackageRec(pkg, exportIdx, out, 0);
}

#if 0 // legacy heuristic decoder (kept disabled; superseded by DecodeTextureFromPackage)
static int RoundDownPow2(int v) {
    int p = 1;
    while (p * 2 <= v) p *= 2;
    return p;
}
bool DecodeTextureSerial(const uint8_t* serial, size_t size,
                         const uint8_t* paletteRGBA, size_t paletteSize,
                         TextureImage& out) {
    out = TextureImage();
    if (!serial || size < 16) return false;
    // Enforcer texture serials (verified on BonusRound.utx) start with
    // compact-int property-ish headers, e.g.:
    //   0c 05 0a 08 05 02 03 01 07 0a 01 07
    //   08 05 02 03 01 07 0a 01 07
    // then four mip-offset entries of the form:
    //   <type byte> <compact> 00 00 00   (e.g. 06 22 80 00 00 00)
    // The pixel data begins right after the header block. We locate it by
    // scanning for the first plausible (w,h) pair implied by the remaining
    // size, then trying P8 and DXT decoders and keeping the first that
    // consumes a plausible fraction of the serial.
    size_t dataStart = 0;
    // Compact ints at start: skip up to 12 of them with values < 64.
    {
        ByteReader r(serial, size);
        int count = 0;
        size_t lastGood = 0;
        while (count < 14 && !r.Eof()) {
            size_t before = r.Pos();
            int32_t v = r.CompactInt();
            if (v < 0 || v > 8192) break;
            ++count;
            lastGood = before;
            (void)lastGood;
        }
        dataStart = r.Pos();
    }
    // Skip repeated "<byte> <compact> 00 00 00" groups (mip table).
    while (dataStart + 2 < size) {
        ByteReader r(serial, size);
        r.Seek(dataStart);
        uint8_t t = r.U8();
        int32_t v = r.CompactInt();
        if (v < 0 || v > 8192) break;
        if (r.Remaining() >= 3 && serial[r.Pos()] == 0 && serial[r.Pos() + 1] == 0 && serial[r.Pos() + 2] == 0) {
            if (t != 0x06 && t != 0x04 && t != 0x07 && t != 0x05 && t != 0x09) break;
            dataStart = r.Pos() + 3;
        } else {
            break;
        }
    }
    // Try candidate starts around the detected boundary.
    std::vector<size_t> candidates;
    for (int d = -8; d <= 24; ++d) {
        int64_t c = static_cast<int64_t>(dataStart) + d;
        if (c >= 0 && static_cast<size_t>(c) < size) candidates.push_back(static_cast<size_t>(c));
    }
    // Also try every offset in the first 96 bytes as a fallback.
    for (size_t c = 8; c < std::min<size_t>(size, 96); ++c) candidates.push_back(c);

    // Deduplicate preserving order.
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

    const int dims[] = {2048, 1024, 512, 256, 128, 64, 32, 16, 8};
    // Score-based search: prefer P8 (needs w*h bytes) and DXT1 (w*h/2)
    // interpretations that leave the smallest plausible remainder
    // (mip chain tail) while fitting inside the serial.
    struct Best { int w = 0, h = 0; size_t start = 0; int fmt = 0; size_t used = 0; };
    Best best;
    size_t bestRemainder = SIZE_MAX;
    for (size_t start : candidates) {
        size_t avail = size - start;
        for (int w : dims) {
            for (int h : dims) {
                if (w < 8 || h < 8) continue;
                size_t p8need = static_cast<size_t>(w) * static_cast<size_t>(h);
                // P8 with full mip chain: total ~ p8need * 4/3.
                if (p8need <= avail) {
                    size_t rem = avail - p8need;
                    // Accept when remainder looks like smaller mips + slack.
                    if (rem < p8need) {
                        if (rem < bestRemainder) {
                            bestRemainder = rem;
                            best = {w, h, start, 8, p8need};
                        }
                    }
                }
                size_t dxt1need = p8need / 2;
                if (p8need >= 64 && dxt1need <= avail) {
                    size_t rem = avail - dxt1need;
                    if (rem < dxt1need) {
                        // Prefer DXT only if it fits appreciably tighter.
                        if (rem + 16 < bestRemainder) {
                            bestRemainder = rem;
                            best = {w, h, start, 1, dxt1need};
                        }
                    }
                }
            }
        }
    }
    if (best.w == 0) {
        // Last resort: assume largest square P8 that fits.
        int s = RoundDownPow2(static_cast<int>(std::sqrt(static_cast<double>(
            std::min<size_t>(size, 4096u * 4096u)))));
        if (s >= 8 && candidates.size() > 0) {
            best = {s, s, candidates[0], 8, static_cast<size_t>(s) * static_cast<size_t>(s)};
        } else {
            return false;
        }
    }
    const uint8_t* pix = serial + best.start;
    size_t pixAvail = size - best.start;
    std::vector<uint8_t> rgba;
    bool ok = false;
    if (best.fmt == 8) {
        const uint8_t* pal = (paletteRGBA && paletteSize >= 1024) ? paletteRGBA : nullptr;
        ok = DecodeP8(pix, std::min(pixAvail, best.used < pixAvail ? pixAvail : best.used), best.w, best.h, pal, rgba);
        if (!ok) ok = DecodeDXT1(pix, pixAvail, best.w, best.h, rgba);
    } else {
        ok = DecodeDXT1(pix, pixAvail, best.w, best.h, rgba);
        if (!ok) {
            const uint8_t* pal = (paletteRGBA && paletteSize >= 1024) ? paletteRGBA : nullptr;
            ok = DecodeP8(pix, pixAvail, best.w, best.h, pal, rgba);
        }
    }
    if (!ok) return false;
    out.width = best.w;
    out.height = best.h;
    out.rgba = std::move(rgba);
    out.valid = true;
    return true;
}
#endif

} // namespace xcom
