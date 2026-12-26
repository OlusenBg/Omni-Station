// 1.1.0 staging-split host test (agent BH). Builds the real texture_cache/util.cpp and
// textures/decoders.cpp with a fake Tegra::MemoryManager (flat guest memory) and checks, for many
// image layouts, that uploading / downloading in pieces of at most `limit` bytes gives exactly the
// same image texels / guest bytes as the whole-buffer path. Also checks the buffer-copy split.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include "common/div_ceil.h"
#include "common/settings.h"
#include "video_core/memory_manager.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/ps4_staging_split.h"
#include "video_core/texture_cache/util.h"
#include "video_core/texture_cache/decode_bc.h"

using namespace VideoCommon;
using VideoCore::Surface::PixelFormat;

// ---- fake guest memory -------------------------------------------------------------------------
static std::vector<u8> g_guest;
namespace Tegra {
void MemoryManager::ReadBlock(GPUVAddr a, void* d, std::size_t n, VideoCommon::CacheType) const {
    std::memcpy(d, g_guest.data() + a, n);
}
void MemoryManager::WriteBlock(GPUVAddr a, const void* s, std::size_t n, VideoCommon::CacheType) {
    std::memcpy(g_guest.data() + a, s, n);
}
void MemoryManager::ReadBlockUnsafe(GPUVAddr a, void* d, std::size_t n) const {
    if (a + n > g_guest.size()) { std::printf("FAIL guest read out of range\n"); std::exit(1); }
    std::memcpy(d, g_guest.data() + a, n);
}
void MemoryManager::WriteBlockUnsafe(GPUVAddr a, const void* s, std::size_t n) {
    if (a + n > g_guest.size()) { std::printf("FAIL guest write out of range\n"); std::exit(1); }
    std::memcpy(g_guest.data() + a, s, n);
}
void MemoryManager::WriteBlockCached(GPUVAddr a, const void* s, std::size_t n) {
    std::memcpy(g_guest.data() + a, s, n);
}
const u8* MemoryManager::GetSpan(const GPUVAddr, const std::size_t) const { return nullptr; }
u8* MemoryManager::GetSpan(const GPUVAddr, const std::size_t) { return nullptr; }
} // namespace Tegra
static Tegra::MemoryManager& FakeMM() {
    alignas(64) static unsigned char storage[1 << 16];
    return *reinterpret_cast<Tegra::MemoryManager*>(storage);
}

// ---- image model: bytes per (level, layer, z, block row, block column) ----------------------
struct Img {
    u32 tw, th, bpb;
    std::vector<std::vector<u8>> levels; // layer-major per level
    std::vector<u32> bw, bh, d;
    s32 layers;
    size_t At(u32 level, s32 layer, u32 z, u32 y, u32 x) const {
        return ((((size_t)layer * d[level] + z) * bh[level] + y) * bw[level] + x) * bpb;
    }
};
static Img MakeImg(Extent3D size, s32 levels, s32 layers, u32 tw, u32 th, u32 bpb) {
    Img img{tw, th, bpb, {}, {}, {}, {}, layers};
    for (s32 l = 0; l < levels; ++l) {
        const u32 w = std::max(size.width >> l, 1u), h = std::max(size.height >> l, 1u), dd = std::max(size.depth >> l, 1u);
        img.bw.push_back(Common::DivCeil(w, tw));
        img.bh.push_back(Common::DivCeil(h, th));
        img.d.push_back(dd);
        img.levels.emplace_back(size_t(img.bw.back()) * img.bh.back() * dd * layers * bpb, 0xCD);
    }
    return img;
}
// Vulkan buffer<->image copy addressing (bufferRowLength / bufferImageHeight in texels).
static void Copy(Img& img, std::vector<u8>& buf, size_t base, const BufferImageCopy& c, bool to_image) {
    const u32 level = c.image_subresource.base_level;
    const u32 row_len = c.buffer_row_length ? c.buffer_row_length : c.image_extent.width;
    const u32 img_h = c.buffer_image_height ? c.buffer_image_height : c.image_extent.height;
    const size_t row_pitch = size_t(Common::DivCeil(row_len, img.tw)) * img.bpb;
    const size_t slice_pitch = size_t(Common::DivCeil(img_h, img.th)) * row_pitch;
    const u32 bx0 = c.image_offset.x / img.tw, by0 = c.image_offset.y / img.th;
    const u32 nbx = Common::DivCeil(c.image_extent.width, img.tw), nby = Common::DivCeil(c.image_extent.height, img.th);
    if (c.image_offset.y % img.th) { std::printf("FAIL unaligned y offset\n"); std::exit(1); }
    for (s32 L = 0; L < c.image_subresource.num_layers; ++L)
        for (u32 z = 0; z < c.image_extent.depth; ++z)
            for (u32 y = 0; y < nby; ++y) {
                const size_t boff = base + c.buffer_offset + (size_t(L) * c.image_extent.depth + z) * slice_pitch + y * row_pitch;
                if (by0 + y >= img.bh[level] || boff + nbx * img.bpb > buf.size()) {
                    std::printf("FAIL copy out of range\n"); std::exit(1);
                }
                u8* ip = &img.levels[level][img.At(level, c.image_subresource.base_layer + L, c.image_offset.z + z, by0 + y, bx0)];
                if (to_image) std::memcpy(ip, &buf[boff], nbx * img.bpb);
                else std::memcpy(&buf[boff], ip, nbx * img.bpb);
            }
}

static int g_fail = 0, g_cases = 0, g_split_cases = 0;
static std::mt19937 rng(12345);

static ImageInfo MakeInfo(PixelFormat f, ImageType type, Extent3D size, s32 levels, s32 layers, Extent3D block) {
    ImageInfo info{};
    info.format = f;
    info.type = type;
    info.size = size;
    info.block = block;
    info.resources.levels = levels;
    info.resources.layers = layers;
    info.num_samples = 1;
    if (layers > 1) info.layer_stride = CalculateLayerStride(info);
    return info;
}

static void TestUpload(const ImageInfo& info, size_t limit) {
    ++g_cases;
    const u32 tw = VideoCore::Surface::DefaultBlockWidth(info.format), th = VideoCore::Surface::DefaultBlockHeight(info.format);
    const u32 bpb = VideoCore::Surface::BytesPerBlock(info.format);
    const size_t guest = CalculateGuestSizeInBytes(info);
    const size_t host = CalculateUnswizzledSizeBytes(info);
    g_guest.assign(guest + 4096, 0);
    for (auto& b : g_guest) b = u8(rng());
    std::vector<u8> input(g_guest.begin(), g_guest.begin() + guest);
    std::vector<u8> whole(host + 64, 0);
    const auto copies = UnswizzleImage(FakeMM(), 0, info, input, whole);
    std::vector<PS4Split::Source> sources;
    if (!PS4UnswizzleSources(info, sources)) { std::printf("FAIL sources refused\n"); ++g_fail; return; }
    if (sources.size() != copies.size()) { std::printf("FAIL source count\n"); ++g_fail; return; }
    for (size_t i = 0; i < copies.size(); ++i) {
        const auto& a = copies[i]; const auto& b = sources[i].copy;
        if (a.buffer_offset != b.buffer_offset || a.buffer_size != b.buffer_size || a.buffer_row_length != b.buffer_row_length ||
            a.buffer_image_height != b.buffer_image_height || a.image_extent != b.image_extent ||
            a.image_subresource.num_layers != b.image_subresource.num_layers || a.image_subresource.base_level != b.image_subresource.base_level) {
            std::printf("FAIL source copy %zu differs\n", i); ++g_fail; return;
        }
    }
    Extent3D sz = info.size;
    if (info.type == ImageType::Linear) {
        // linear: buffer row length can be bigger than the width (pitch); model it as width = row length
    }
    Img a = MakeImg(sz, info.resources.levels, info.resources.layers, tw, th, bpb);
    Img b = a;
    for (const auto& c : copies) Copy(a, whole, 0, c, true);
    const PS4Split::Plan plan = PS4Split::MakePlan(sources, limit);
    if (!plan.ok) { std::printf("FAIL plan refused\n"); ++g_fail; return; }
    if (plan.chunks.size() > 1) ++g_split_cases;
    for (const auto& chunk : plan.chunks) {
        if (chunk.bytes > limit) {
            bool oversized_piece = false;
            for (size_t p = chunk.first_piece; p < chunk.first_piece + chunk.num_pieces; ++p) oversized_piece |= plan.pieces[p].bytes > limit;
            if (!oversized_piece) { std::printf("FAIL chunk over limit\n"); ++g_fail; return; }
        }
        std::vector<u8> buf(chunk.bytes, 0x5A);
        for (size_t p = chunk.first_piece; p < chunk.first_piece + chunk.num_pieces; ++p) {
            const auto& piece = plan.pieces[p];
            PS4UnswizzlePiece(FakeMM(), 0, info, input, sources[piece.source], piece,
                              std::span<u8>(buf).subspan(piece.chunk_offset, piece.bytes));
            if (std::memcmp(buf.data() + piece.chunk_offset, whole.data() + piece.src_offset, piece.bytes) != 0) {
                std::printf("FAIL piece bytes differ (source %u layer %d part %u+%u)\n", piece.source, piece.layer_first,
                            piece.part_first, piece.part_count);
                ++g_fail; return;
            }
            Copy(b, buf, 0, piece.copy, true);
        }
    }
    for (size_t l = 0; l < a.levels.size(); ++l)
        if (a.levels[l] != b.levels[l]) { std::printf("FAIL image level %zu differs\n", l); ++g_fail; return; }
}

static void TestDownload(const ImageInfo& info, size_t limit) {
    ++g_cases;
    const u32 tw = VideoCore::Surface::DefaultBlockWidth(info.format), th = VideoCore::Surface::DefaultBlockHeight(info.format);
    const u32 bpb = VideoCore::Surface::BytesPerBlock(info.format);
    const size_t guest = CalculateGuestSizeInBytes(info);
    std::vector<PS4Split::Source> sources;
    if (!PS4DownloadSources(info, sources)) { std::printf("FAIL download sources refused\n"); ++g_fail; return; }
    Img img = MakeImg(info.size, info.resources.levels, info.resources.layers, tw, th, bpb);
    for (auto& lv : img.levels) for (auto& v : lv) v = u8(rng());
    std::vector<u8> init(guest + 4096);
    for (auto& v : init) v = u8(rng());
    // whole path
    const auto copies = FullDownloadCopies(info);
    size_t total = 0;
    for (const auto& c : copies) total = std::max(total, c.buffer_offset + c.buffer_size);
    std::vector<u8> buf(total, 0);
    for (const auto& c : copies) Copy(img, buf, 0, c, false);
    Common::ScratchBuffer<u8> tmp;
    g_guest = init;
    SwizzleImage(FakeMM(), 0, info, copies, buf, tmp);
    const std::vector<u8> want = g_guest;
    // split
    const PS4Split::Plan plan = PS4Split::MakePlan(sources, limit);
    if (!plan.ok) { std::printf("FAIL download plan refused\n"); ++g_fail; return; }
    if (plan.chunks.size() > 1) ++g_split_cases;
    g_guest = init;
    for (const auto& chunk : plan.chunks) {
        std::vector<u8> cb(chunk.bytes, 0);
        for (size_t p = chunk.first_piece; p < chunk.first_piece + chunk.num_pieces; ++p) Copy(img, cb, 0, plan.pieces[p].copy, false);
        for (size_t p = chunk.first_piece; p < chunk.first_piece + chunk.num_pieces; ++p) {
            const auto& piece = plan.pieces[p];
            PS4SwizzlePiece(FakeMM(), 0, info, sources[piece.source], piece,
                            std::span<const u8>(cb).subspan(piece.chunk_offset, piece.bytes), tmp);
        }
    }
    if (g_guest != want) {
        size_t i = 0; while (g_guest[i] == want[i]) ++i;
        std::printf("FAIL download guest bytes differ at %zu\n", i); ++g_fail;
    }
}


// ConvertImage (ASTC -> RGBA8 / BC1 / BC3, BCn -> RGBA8) whole vs in pieces, as
// TextureCache::PS4SplitUpload does it (whole layers converted straight into the chunk; a layer over
// the limit converted once into host memory and copied out by rows).
static void TestConvert(const ImageInfo& info, size_t limit, Settings::AstcRecompression mode) {
    ++g_cases;
    Settings::values.astc_recompression.SetValue(mode);
    const bool astc = VideoCore::Surface::IsPixelFormatASTC(info.format);
    u32 tw = 1, th = 1, bpb = 4;
    if (astc && mode != Settings::AstcRecompression::Uncompressed) { tw = th = 4; bpb = mode == Settings::AstcRecompression::Bc1 ? 8 : 16; }
    if (!astc) bpb = ConvertedBytesPerBlock(info.format);
    const size_t guest = CalculateGuestSizeInBytes(info);
    g_guest.assign(guest + 4096, 0);
    for (auto& v : g_guest) v = u8(rng());
    if (astc) {
        // Valid ASTC: void-extent (constant colour) LDR blocks with random colours.
        for (size_t i = 0; i + 16 <= g_guest.size(); i += 16) {
            const u64 head = 0xFFFFFFFFFFFFFDFCull;
            std::memcpy(&g_guest[i], &head, 8);
        }
    }
    std::vector<u8> input(g_guest.begin(), g_guest.begin() + guest);
    std::vector<u8> unsw(CalculateUnswizzledSizeBytes(info) + 64);
    const auto in_copies = UnswizzleImage(FakeMM(), 0, info, input, unsw);
    auto out_copies = in_copies;
    std::vector<u8> whole(CalculateConvertedSizeBytes(info) + 64, 0);
    ConvertImage(unsw, info, whole, std::span<BufferImageCopy>(out_copies.data(), out_copies.size()));
    std::vector<PS4Split::Source> sources;
    if (!PS4ConvertedSources(info, std::span<const BufferImageCopy>(in_copies.data(), in_copies.size()), sources)) {
        std::printf("FAIL converted sources refused\n"); ++g_fail; return;
    }
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto& a = out_copies[i]; const auto& b = sources[i].copy;
        if (a.buffer_offset != b.buffer_offset || a.buffer_row_length != b.buffer_row_length || a.buffer_image_height != b.buffer_image_height) {
            std::printf("FAIL converted source %zu differs (offset %zu vs %zu)\n", i, a.buffer_offset, b.buffer_offset); ++g_fail; return;
        }
    }
    Img a = MakeImg(info.size, info.resources.levels, info.resources.layers, tw, th, bpb);
    Img b = a;
    for (const auto& c : out_copies) Copy(a, whole, 0, c, true);
    const PS4Split::Plan plan = PS4Split::MakePlan(sources, limit);
    if (!plan.ok) { std::printf("FAIL converted plan refused\n"); ++g_fail; return; }
    if (plan.chunks.size() > 1) ++g_split_cases;
    const std::span<const BufferImageCopy> ic(in_copies.data(), in_copies.size());
    for (const auto& chunk : plan.chunks) {
        std::vector<u8> buf(chunk.bytes + 64, 0x5A);
        for (size_t p = chunk.first_piece; p < chunk.first_piece + chunk.num_pieces; ++p) {
            const auto& piece = plan.pieces[p];
            const std::span<u8> out = std::span<u8>(buf).subspan(piece.chunk_offset, piece.bytes);
            if (piece.part_count == 0) {
                PS4ConvertLayers(unsw, info, ic, piece.source, piece.layer_first, piece.layer_count, out);
            } else {
                const auto& source = sources[piece.source];
                std::vector<u8> layer(source.layer_bytes);
                PS4ConvertLayers(unsw, info, ic, piece.source, piece.layer_first, 1, layer);
                const size_t start = source.copy.buffer_offset + size_t(piece.layer_first) * source.layer_bytes;
                std::memcpy(out.data(), layer.data() + (piece.src_offset - start), piece.bytes);
            }
            if (std::memcmp(out.data(), whole.data() + piece.src_offset, piece.bytes) != 0) {
                size_t k = 0; while (out[k] == whole[piece.src_offset + k]) ++k;
                std::printf("FAIL converted piece bytes differ: source %u layers %d+%d part %u+%u src %zu bytes %zu, first diff at %zu\n",
                            piece.source, piece.layer_first, piece.layer_count, piece.part_first, piece.part_count, piece.src_offset, piece.bytes, k);
                ++g_fail; return;
            }
            Copy(b, buf, 0, piece.copy, true);
        }
    }
    for (size_t l = 0; l < a.levels.size(); ++l)
        if (a.levels[l] != b.levels[l]) { std::printf("FAIL converted image level %zu differs\n", l); ++g_fail; return; }
}

struct BC { u64 src_offset, dst_offset, size; };
static void TestBufferSplit() {
    for (int t = 0; t < 2000; ++t) {
        ++g_cases;
        const size_t limit = (t % 3 == 0) ? (8u << 20) : (1 + rng() % 5) * 4096 + (rng() % 2) * 100;
        std::vector<BC> copies;
        u64 packed = 0, dst = 0;
        const int n = 1 + rng() % 6;
        for (int i = 0; i < n; ++i) {
            const u64 size = 1 + rng() % (t % 3 == 0 ? (20u << 20) : 30000);
            dst += rng() % 5000;
            copies.push_back({packed, dst, size});
            packed += (size + 63) & ~u64(63);
            dst += size;
        }
        std::vector<u8> src(packed);
        for (auto& v : src) v = u8(rng());
        std::vector<u8> want(dst, 0), got(dst, 0);
        for (const auto& c : copies) std::memcpy(&want[c.dst_offset], &src[c.src_offset], c.size);
        std::vector<PS4Split::BufferPiece<BC>> pieces;
        std::vector<size_t> ends;
        const size_t largest = PS4Split::SplitBufferCopies(copies.data(), copies.size(), pieces, ends, limit);
        if (largest > limit) { std::printf("FAIL buffer chunk over limit\n"); ++g_fail; return; }
        size_t first = 0;
        for (size_t e : ends) {
            std::vector<u8> chunk(limit, 0);
            for (size_t i = first; i < e; ++i) {
                const auto& p = pieces[i];
                if (p.copy.src_offset + p.copy.size > limit) { std::printf("FAIL piece outside chunk\n"); ++g_fail; return; }
                std::memcpy(&chunk[p.copy.src_offset], &src[p.packed_offset], p.copy.size);
            }
            for (size_t i = first; i < e; ++i) {
                const auto& p = pieces[i];
                std::memcpy(&got[p.copy.dst_offset], &chunk[p.copy.src_offset], p.copy.size);
            }
            first = e;
        }
        if (got != want) { std::printf("FAIL buffer split result differs\n"); ++g_fail; return; }
    }
}

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::strcmp(argv[1], "quick") == 0;
    const PixelFormat formats[] = {PixelFormat::A8B8G8R8_UNORM, PixelFormat::BC1_RGBA_UNORM, PixelFormat::BC3_UNORM,
                                   PixelFormat::R8_UNORM, PixelFormat::R32G32B32A32_FLOAT, PixelFormat::ASTC_2D_8X8_UNORM,
                                   PixelFormat::ASTC_2D_5X4_UNORM, PixelFormat::R16G16B16A16_FLOAT, PixelFormat::B5G6R5_UNORM};
    const size_t limits[] = {4096, 64 << 10, 256 << 10, 1 << 20, 8u << 20};
    // fixed shapes, then random ones
    struct Shape { u32 w, h, d; s32 levels, layers; u32 bh, bd; };
    std::vector<Shape> shapes = {{2048, 2048, 1, 12, 1, 4, 0}, {1920, 1080, 1, 1, 1, 4, 0}, {2048, 4096, 1, 1, 1, 5, 0},
                                 {1024, 1024, 1, 11, 6, 4, 0}, {1000, 700, 1, 5, 3, 3, 0}, {256, 256, 64, 1, 1, 2, 2},
                                 {128, 128, 32, 4, 1, 3, 3}, {300, 50, 1, 3, 2, 0, 0}, {64, 4096, 1, 1, 1, 5, 0}};
    for (int i = 0; i < (quick ? 0 : 40); ++i) {
        const bool is3d = rng() % 5 == 0;
        Shape s{u32(1 + rng() % 1500), u32(1 + rng() % 1500), is3d ? u32(1 + rng() % 40) : 1u, 1, 1, u32(rng() % 6), is3d ? u32(rng() % 4) : 0u};
        s.levels = 1 + rng() % 10;
        s.layers = is3d ? 1 : 1 + rng() % 5;
        shapes.push_back(s);
    }
    for (const Shape& s : shapes)
        for (PixelFormat f : formats) {
            if (quick && f != PixelFormat::BC1_RGBA_UNORM && f != PixelFormat::A8B8G8R8_UNORM) continue;
            const bool is3d = s.d > 1;
            u32 maxlv = 1;
            while ((std::max({s.w, s.h, s.d}) >> maxlv) > 0) ++maxlv;
            const s32 levels = std::min<s32>(s.levels, maxlv);
            const ImageInfo info = MakeInfo(f, is3d ? ImageType::e3D : ImageType::e2D, {s.w, s.h, s.d}, levels, s.layers, {0, s.bh, s.bd});
            const size_t host = CalculateUnswizzledSizeBytes(info);
            if (host > (40u << 20)) continue;
            for (size_t limit : limits) {
                if (host / limit > 2000) continue; // keep the run short: at most ~2000 chunks
                TestUpload(info, limit);
                if (!VideoCore::Surface::IsPixelFormatASTC(f)) TestDownload(info, limit);
                if (g_fail) { std::printf("  case: format %u %ux%ux%u levels %d layers %d block %u/%u limit %zu\n", unsigned(f), s.w, s.h, s.d, levels, s.layers, s.bh, s.bd, limit); return 1; }
            }
        }
    // converted (ASTC recompression modes, BCn decompression)
    {
        const PixelFormat cf[] = {PixelFormat::ASTC_2D_8X8_UNORM, PixelFormat::ASTC_2D_5X4_UNORM, PixelFormat::ASTC_2D_4X4_UNORM,
                                  PixelFormat::BC1_RGBA_UNORM, PixelFormat::BC7_UNORM};
        const Settings::AstcRecompression modes[] = {Settings::AstcRecompression::Uncompressed, Settings::AstcRecompression::Bc1,
                                                     Settings::AstcRecompression::Bc3};
        const Shape cs[] = {{256, 256, 1, 9, 1, 4, 0}, {200, 120, 1, 4, 3, 3, 0}, {512, 64, 1, 3, 2, 2, 0}, {64, 64, 1, 7, 5, 1, 0}};
        for (const Shape& sh : cs)
            for (PixelFormat f : cf)
                for (auto mode : modes) {
                    if (!VideoCore::Surface::IsPixelFormatASTC(f) && mode != Settings::AstcRecompression::Uncompressed) continue;
                    const ImageInfo info = MakeInfo(f, ImageType::e2D, {sh.w, sh.h, 1}, sh.levels, sh.layers, {0, sh.bh, 0});
                    for (size_t limit : {size_t(4096), size_t(16 << 10), size_t(64 << 10), size_t(8u << 20)}) {
                        TestConvert(info, limit, mode);
                        if (g_fail) { std::printf("  converted case format %u %ux%u layers %d mode %d limit %zu\n", unsigned(f), sh.w, sh.h, sh.layers, int(mode), limit); return 1; }
                    }
                }
    }
    // pitch linear
    for (int i = 0; i < (quick ? 4 : 40); ++i) {
        ImageInfo info{};
        info.format = (i & 1) ? PixelFormat::A8B8G8R8_UNORM : PixelFormat::R8_UNORM;
        info.type = ImageType::Linear;
        info.size = {u32(1 + rng() % 3000), u32(1 + rng() % 3000), 1};
        const u32 bpb = VideoCore::Surface::BytesPerBlock(info.format);
        info.pitch = (info.size.width * bpb + 31) & ~31u;
        info.resources.levels = 1; info.resources.layers = 1;
        for (size_t limit : limits) {
            TestUpload(info, limit);
            TestDownload(info, limit);
            if (g_fail) { std::printf("  linear download case %u\n", i); return 1; }
        }
    }
    TestBufferSplit();
    std::printf("%s: %d cases (%d split into 2+ chunks), %d failures\n", g_fail ? "FAIL" : "PASS", g_cases, g_split_cases, g_fail);
    return g_fail ? 1 : 0;
}
