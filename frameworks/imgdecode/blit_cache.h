/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef GRAPHIC_LITE_BLIT_CACHE_H
#define GRAPHIC_LITE_BLIT_CACHE_H

#include <cstdint>
#include "gfx_utils/graphic_buffer.h"

namespace OHOS {

/*
 * BlitCache — bitmap blit cache
 *
 * Caches the "renderable final form" (scaled, blended ARGB8888 pixels).
 * Subsequent renders degrade to pure NEON memcpy, skipping scale
 * interpolation and alpha blending.
 *
 * Design inspired by L2 ImageCache (caches RSImage). Under pure CPU
 * rendering, pre-rendered pixels replace GPU textures. The cache
 * management layer is decoupled from the render backend; supporting
 * GPU/TDE only requires adding a new RenderableBuffer subclass.
 *
 * Architecture layers:
 * ┌─────────────────────────────────────┐
 * │ UIImageView::OnDraw (caller)         │
 * │   cache lookup → hit: blit           │
 * │   miss: normal render + cache write  │
 * ├─────────────────────────────────────┤
 * │ BlitCache (cache management — generic)│
 * │   key = (path, size, opa, mode)      │
 * │   LRU, globally shared, cross-component│
 * ├─────────────────────────────────────┤
 * │ RenderableBuffer (backend — swappable)│
 * │   CPU: ARGB8888 → NEON memcpy        │
 * │   GPU: texture → bind + GPU composite │
 * │   TDE: phys addr → TDE DMA Blit     │
 * └─────────────────────────────────────┘
 */

/*
 * Render backend abstract interface.
 * Subclasses hold backend-specific resources (CPU pixels / GPU texture /
 * TDE physical address) and implement BlitTo to copy content to the
 * target framebuffer.
 */
class RenderableBuffer {
public:
    virtual ~RenderableBuffer() = default;

    /*
     * Copy cached content to the framebuffer.
     * dst: framebuffer info
     * pos: screen position of cached content (contentRect at first render)
     * mask: valid repaint area (invalidatedArea), blit is clipped to it
     */
    virtual void BlitTo(BufferInfo& dst, const Rect& pos, const Rect& mask) = 0;

    /* Memory size in bytes of cached content, used for LRU quota management */
    virtual uint32_t GetSizeInBytes() const = 0;
};

/*
 * CPU render backend: holds pre-rendered ARGB8888 pixel data.
 * BlitTo uses row-level memcpy (auto-optimized with NEON).
 */
class CpuPixelBuffer : public RenderableBuffer {
public:
    CpuPixelBuffer(uint8_t* data, int16_t width, int16_t height);
    ~CpuPixelBuffer() override;

    void BlitTo(BufferInfo& dst, const Rect& pos, const Rect& mask) override;
    uint32_t GetSizeInBytes() const override
    {
        return static_cast<uint32_t>(width_) * static_cast<uint32_t>(height_) * BYTES_PER_PIXEL;
    }

    int16_t GetWidth() const
    {
        return width_;
    }

    int16_t GetHeight() const
    {
        return height_;
    }

private:
    static constexpr uint8_t BYTES_PER_PIXEL = 4; // ARGB8888
    uint8_t* data_;
    int16_t width_;
    int16_t height_;
};

/*
 * BlitCache — globally shared bitmap blit cache.
 *
 * Key: (path, width, height, opacity, resizeMode, blurLevel, algorithm)
 * Value: RenderableBuffer (backend-specific renderable object)
 *
 * All attributes affecting render output (scale size, opacity, fill mode,
 * blur level, interpolation algorithm) are included in the key — following
 * the L2 RSImage::IsEqual design that includes imageFit_/imageRepeat_/
 * scale_/radius_ in equality comparison.
 *
 * LRU eviction: evict least-recently-used entry when total memory
 * exceeds maxBytes.
 *
 * Note: BlitCache holds an independent copy of the path string (malloc'd).
 * The cache entry remains valid after the caller's Image::path_ is freed
 * (avoids dangling pointers).
 *
 * Thread safety: ui_lite rendering is single-threaded (UITaskPost), no
 * locking required.
 */
class BlitCache {
public:
    static constexpr uint32_t DEFAULT_MAX_BYTES = 4 * 1024 * 1024; // 4MB

    static BlitCache& GetInstance();

    /*
     * Look up cache (path only needs to be valid during the call;
     * cache holds an internal copy).
     * Hit: returns RenderableBuffer (caller invokes BlitTo to render).
     * Miss: returns nullptr (caller renders normally, then calls Put).
     */
    RenderableBuffer* Get(const char* path, int16_t width, int16_t height,
        uint8_t opacity, uint8_t resizeMode,
        uint8_t blurLevel, uint8_t algorithm);

    /*
     * Insert into cache (called after first render).
     * BlitCache takes ownership of buffer (deleted on LRU eviction).
     */
    void Put(const char* path, int16_t width, int16_t height,
        uint8_t opacity, uint8_t resizeMode,
        uint8_t blurLevel, uint8_t algorithm, RenderableBuffer* buffer);

    /* Clear all cache entries */
    void Clear();

    /* Set memory limit in bytes */
    void SetMaxBytes(uint32_t maxBytes)
    {
        maxBytes_ = maxBytes;
    }

    /* Current total cache memory in bytes */
    uint32_t GetTotalBytes() const
    {
        return totalBytes_;
    }

    /* Current cache entry count */
    uint16_t GetEntryCount() const
    {
        return count_;
    }

private:
    BlitCache();
    ~BlitCache();
    BlitCache(const BlitCache&) = delete;
    BlitCache& operator=(const BlitCache&) = delete;

    struct Entry {
        RenderableBuffer* buffer;
        uint32_t lastUsed_; // LRU clock, higher means more recent
    };

    /* Fixed-size hash table (avoids dynamic allocation), linear probing */
    static constexpr uint16_t MAX_ENTRIES = 32;
    static constexpr uint32_t KEY_EMPTY = 0;
    static constexpr uint32_t FNV_OFFSET_BASIS = 2166136261;
    static constexpr uint32_t FNV_PRIME = 16777619;

    struct Slot {
        uint32_t key;      // composite hash
        char* path;        // path copy (owned by BlitCache, freed on RemoveSlot)
        int16_t width;
        int16_t height;
        uint8_t opacity;
        uint8_t resizeMode;
        uint8_t blurLevel;
        uint8_t algorithm;
        Entry entry;
    };

    uint32_t HashKey(const char* path, int16_t width, int16_t height,
        uint8_t opacity, uint8_t resizeMode,
        uint8_t blurLevel, uint8_t algorithm) const;
    int16_t FindSlot(const char* path, int16_t width, int16_t height,
        uint8_t opacity, uint8_t resizeMode,
        uint8_t blurLevel, uint8_t algorithm) const;
    int16_t FindEmptySlot() const;
    void EvictLRU();
    void RemoveSlot(int16_t index);

    Slot slots_[MAX_ENTRIES];
    uint32_t maxBytes_;
    uint32_t totalBytes_;
    uint16_t count_;
    uint32_t clock_;
};

} // namespace OHOS
#endif // GRAPHIC_LITE_BLIT_CACHE_H
