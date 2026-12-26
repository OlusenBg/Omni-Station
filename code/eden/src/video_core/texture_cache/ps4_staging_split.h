// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 staging-split (PS4, agent BH; flag file /data/switch-emu/staging-split-off turns it off).
//
// TotK dev6 died after ~40 min on a 17 MiB texture-upload staging buffer: with 16 MiB VMA blocks
// every buffer over 8 MiB is a dedicated allocation that needs one contiguous run of direct memory,
// and after a long session the largest free run was 16 MiB. With this, a staging request over
// kChunkBytes is cut into chunks of at most kChunkBytes (normal pooled VMA sub-allocations), each
// filled and recorded in order:
// - an image's packed upload/download layout (the copies UnswizzleImage / ConvertImage /
//   FullDownloadCopies produce) is cut into pieces: groups of whole layers of one level, or, when one
//   layer of a level is bigger than the limit, ranges of rows of blocks (2D) or slices (3D) inside
//   it. A piece is a BufferImageCopy of its own region with the same row length, so the texels that
//   reach the image (or guest memory) are the same bytes as with one big buffer. Pieces are packed
//   into chunks in order.
// - buffer cache copies are cut into byte ranges (SplitBufferCopies below).
//
// Pure layout code, no Vulkan: host-tested in src/tools/staging-split-test.

#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

#include "common/common_types.h"
#include "video_core/texture_cache/types.h"

namespace VideoCommon::PS4Split {

/// Largest staging request the split makes (half of a 16 MiB VMA block: VMA dedicates only
/// requests bigger than half a block).
inline constexpr size_t kChunkBytes = size_t{8} << 20;
/// Offset alignment of each piece inside its chunk (Vulkan wants 4 and the texel block size).
inline constexpr size_t kPieceAlign = 256;

/// One copy of a packed (tightly laid out) staging layout, as the whole-buffer path records it.
struct Source {
    BufferImageCopy copy; ///< buffer_offset = where it starts in the packed layout
    size_t layer_bytes;   ///< bytes of one layer (all its slices) of this copy in the packed layout
    u32 tile_height;      ///< texel rows per row of blocks in the buffer's format (1; 4 for BCn)
    u32 unit;             ///< rows of blocks (2D) or slices (3D) that must stay together (>= 1)
    bool keep_whole = false; ///< never cut this copy (its producer only works on all its layers)
};

/// A part of one Source, small enough for a chunk (unless one unit alone is bigger: `oversize`).
struct Piece {
    u32 source;          ///< index into the sources
    s32 layer_first;     ///< first layer, relative to the source copy's base_layer
    s32 layer_count;
    u32 part_first;      ///< first row of blocks (2D) or slice (3D) inside one layer
    u32 part_count;      ///< 0: whole layers
    bool slices;         ///< part_* count slices (3D) instead of rows of blocks
    size_t src_offset;   ///< where its bytes start in the packed layout
    size_t bytes;
    size_t chunk;        ///< chunk index
    size_t chunk_offset; ///< where it goes in its chunk
    BufferImageCopy copy; ///< this piece's copy; buffer_offset = chunk_offset
};

struct Chunk {
    size_t first_piece;
    size_t num_pieces;
    size_t bytes; ///< staging bytes this chunk needs
};

struct Plan {
    std::vector<Piece> pieces;
    std::vector<Chunk> chunks;
    size_t oversize = 0; ///< pieces over the limit (one unit that can't be cut further)
    size_t largest = 0;  ///< largest chunk
    bool ok = false;     ///< false: a layout this doesn't understand; use the whole-buffer path
};

[[nodiscard]] constexpr size_t AlignUp(size_t value, size_t align) {
    return (value + align - 1) / align * align;
}

/// Cuts `sources` into pieces of at most `limit` bytes and packs them into chunks of at most
/// `limit` bytes, in order. Fails (ok = false) on a layout it can't cut exactly.
inline Plan MakePlan(const std::vector<Source>& sources, size_t limit = kChunkBytes) {
    Plan plan;
    if (limit < kPieceAlign) {
        return plan;
    }
    const auto add_piece = [&plan](Piece piece) { plan.pieces.push_back(piece); };
    for (u32 index = 0; index < sources.size(); ++index) {
        const Source& source = sources[index];
        const BufferImageCopy& copy = source.copy;
        const s32 layers = copy.image_subresource.num_layers;
        if (layers < 1 || source.layer_bytes == 0 || source.tile_height == 0 || source.unit == 0 ||
            copy.image_extent.width == 0 || copy.image_extent.height == 0 || copy.image_extent.depth == 0) {
            return Plan{};
        }
        if (source.keep_whole) {
            Piece piece{};
            piece.source = index;
            piece.layer_first = 0;
            piece.layer_count = layers;
            piece.src_offset = copy.buffer_offset;
            piece.bytes = size_t(layers) * source.layer_bytes;
            piece.copy = copy;
            piece.copy.buffer_size = piece.bytes;
            if (piece.bytes > limit) {
                ++plan.oversize;
            }
            add_piece(piece);
            continue;
        }
        if (source.layer_bytes <= limit) {
            const s32 per = static_cast<s32>(
                (std::min<size_t>)((std::max<size_t>)(limit / source.layer_bytes, 1), size_t(layers)));
            for (s32 first = 0; first < layers; first += per) {
                const s32 count = (std::min)(per, layers - first);
                Piece piece{};
                piece.source = index;
                piece.layer_first = first;
                piece.layer_count = count;
                piece.src_offset = copy.buffer_offset + size_t(first) * source.layer_bytes;
                piece.bytes = size_t(count) * source.layer_bytes;
                piece.copy = copy;
                piece.copy.buffer_size = piece.bytes;
                piece.copy.image_subresource.base_layer = copy.image_subresource.base_layer + first;
                piece.copy.image_subresource.num_layers = count;
                add_piece(piece);
            }
            continue;
        }
        // One layer is bigger than the limit: rows of blocks (2D) or slices (3D) of each layer.
        const bool slices = copy.image_extent.depth > 1;
        const u32 parts = slices ? copy.image_extent.depth
                                 : (copy.image_extent.height + source.tile_height - 1) / source.tile_height;
        if (parts == 0 || source.layer_bytes % parts != 0) {
            return Plan{};
        }
        const size_t part_bytes = source.layer_bytes / parts;
        u32 per = static_cast<u32>((std::min<size_t>)(limit / part_bytes, parts));
        per = per / source.unit * source.unit;
        if (per == 0) {
            per = (std::min)(source.unit, parts); // one unit is over the limit: as small as it gets
        }
        for (s32 layer = 0; layer < layers; ++layer) {
            for (u32 first = 0; first < parts; first += per) {
                const u32 count = (std::min)(per, parts - first);
                Piece piece{};
                piece.source = index;
                piece.layer_first = layer;
                piece.layer_count = 1;
                piece.part_first = first;
                piece.part_count = count;
                piece.slices = slices;
                piece.src_offset = copy.buffer_offset + size_t(layer) * source.layer_bytes + first * part_bytes;
                piece.bytes = count * part_bytes;
                piece.copy = copy;
                piece.copy.buffer_size = piece.bytes;
                piece.copy.image_subresource.base_layer = copy.image_subresource.base_layer + layer;
                piece.copy.image_subresource.num_layers = 1;
                if (slices) {
                    piece.copy.image_offset.z = copy.image_offset.z + static_cast<s32>(first);
                    piece.copy.image_extent.depth = count;
                } else {
                    const u32 y0 = first * source.tile_height;
                    const u32 y1 = (std::min)(copy.image_extent.height, (first + count) * source.tile_height);
                    piece.copy.image_offset.y = copy.image_offset.y + static_cast<s32>(y0);
                    piece.copy.image_extent.height = y1 - y0;
                    piece.copy.buffer_image_height = count * source.tile_height;
                }
                if (piece.bytes > limit) {
                    ++plan.oversize;
                }
                add_piece(piece);
            }
        }
    }
    // Pack in order.
    size_t used = 0;
    for (size_t i = 0; i < plan.pieces.size(); ++i) {
        Piece& piece = plan.pieces[i];
        size_t offset = AlignUp(used, kPieceAlign);
        if (plan.chunks.empty() || (plan.chunks.back().num_pieces != 0 && offset + piece.bytes > limit)) {
            plan.chunks.push_back(Chunk{i, 0, 0});
            offset = 0;
        }
        Chunk& chunk = plan.chunks.back();
        piece.chunk = plan.chunks.size() - 1;
        piece.chunk_offset = offset;
        piece.copy.buffer_offset = offset;
        chunk.num_pieces += 1;
        chunk.bytes = offset + piece.bytes;
        used = chunk.bytes;
        plan.largest = (std::max)(plan.largest, chunk.bytes);
    }
    plan.ok = !plan.pieces.empty();
    return plan;
}

/// A buffer cache copy (src_offset in the packed staging layout, dst_offset in the buffer) cut into
/// ranges and packed into chunks of at most `limit` bytes: calls chunk(first, count, bytes) with the
/// pieces' src_offset rebased to the chunk (the packed layout's offset is in `packed[i]`).
template <typename Copy>
struct BufferPiece {
    Copy copy;         ///< src_offset = offset inside the chunk
    u64 packed_offset; ///< the piece's offset in the packed layout of the whole request
};

template <typename Copy, typename Pieces>
inline size_t SplitBufferCopies(const Copy* copies, size_t num_copies, Pieces& out, std::vector<size_t>& chunk_ends,
                                size_t limit = kChunkBytes) {
    out.clear();
    chunk_ends.clear();
    size_t used = 0;
    size_t largest = 0;
    for (size_t c = 0; c < num_copies; ++c) {
        const Copy& copy = copies[c];
        for (u64 done = 0; done < copy.size;) {
            size_t offset = AlignUp(used, 64);
            if (offset >= limit) {
                chunk_ends.push_back(out.size());
                offset = 0;
            }
            const u64 room = limit - offset;
            const u64 size = (std::min<u64>)(copy.size - done, room);
            Copy piece = copy;
            piece.src_offset = offset;
            piece.dst_offset = copy.dst_offset + done;
            piece.size = size;
            out.push_back({piece, copy.src_offset + done});
            used = offset + size;
            largest = (std::max)(largest, used);
            done += size;
        }
    }
    if (!out.empty()) {
        chunk_ends.push_back(out.size());
    }
    return largest;
}

} // namespace VideoCommon::PS4Split
