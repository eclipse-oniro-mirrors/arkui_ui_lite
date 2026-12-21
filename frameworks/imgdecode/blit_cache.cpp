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

#if defined(ENABLE_BLIT_CACHE) && (ENABLE_BLIT_CACHE == 1)
#include "imgdecode/blit_cache.h"
#include <cstring>
#include "gfx_utils/mem_api.h"
#include "securec.h"

namespace OHOS {

/* ============================ CpuPixelBuffer ============================ */

CpuPixelBuffer::CpuPixelBuffer(uint8_t* data, int16_t width, int16_t height)
    : data_(data), width_(width), height_(height)
{
}

CpuPixelBuffer::~CpuPixelBuffer()
{
    if (data_ != nullptr) {
        UIFree(data_);
        data_ = nullptr;
    }
}

void CpuPixelBuffer::BlitTo(BufferInfo& dst, const Rect& pos, const Rect& mask)
{
    if ((data_ == nullptr) || (dst.virAddr == nullptr)) {
        return;
    }

    /* Valid region = cached content screen position ∩ repaint area ∩ framebuffer bounds */
    Rect clip;
    clip.Intersect(pos, mask);
    Rect fbRect(0, 0, dst.rect.GetWidth() - 1, dst.rect.GetHeight() - 1);
    clip.Intersect(clip, fbRect);
    if ((clip.GetWidth() <= 0) || (clip.GetHeight() <= 0)) {
        return;
    }

    /*
     * Row-level memcpy: copy pre-rendered pixels to the framebuffer.
     * Source buffer is tightly packed (stride = width * 4), cache content
     * origin maps to screen position pos top-left, clip region maps back
     * to in-cache coordinates. ARM NEON auto-vectorizes memcpy.
     */
    uint8_t* dstBase = static_cast<uint8_t*>(dst.virAddr);
    uint32_t dstStride = dst.stride;
    uint32_t srcStride = static_cast<uint32_t>(width_) * BYTES_PER_PIXEL;

    int16_t srcX = clip.GetLeft() - pos.GetLeft();
    int16_t srcY = clip.GetTop() - pos.GetTop();
    uint32_t copyBytes = static_cast<uint32_t>(clip.GetWidth()) * BYTES_PER_PIXEL;

    const uint8_t* src = data_ + static_cast<uint32_t>(srcY) * srcStride +
                          static_cast<uint32_t>(srcX) * BYTES_PER_PIXEL;
    uint8_t* dstRow = dstBase + static_cast<uint32_t>(clip.GetTop()) * dstStride +
                       static_cast<uint32_t>(clip.GetLeft()) * BYTES_PER_PIXEL;

    for (int16_t row = 0; row < clip.GetHeight(); row++) {
        if (memcpy_s(dstRow, copyBytes, src, copyBytes) != EOK) {
            return;
        }
        src += srcStride;
        dstRow += dstStride;
    }
}

/* ============================== BlitCache ============================== */

BlitCache& BlitCache::GetInstance()
{
    static BlitCache instance;
    return instance;
}

BlitCache::BlitCache() : maxBytes_(DEFAULT_MAX_BYTES), totalBytes_(0), count_(0), clock_(0)
{
    for (uint16_t i = 0; i < MAX_ENTRIES; i++) {
        slots_[i].key = KEY_EMPTY;
        slots_[i].path = nullptr;
        slots_[i].entry.buffer = nullptr;
        slots_[i].entry.lastUsed_ = 0;
    }
}

BlitCache::~BlitCache()
{
    Clear();
}

uint32_t BlitCache::HashKey(const char* path, int16_t width, int16_t height,
    uint8_t opacity, uint8_t resizeMode,
    uint8_t blurLevel, uint8_t algorithm) const
{
    if (path == nullptr) {
        return KEY_EMPTY;
    }
    /* FNV-1a style hash: path string + geometry/attribute parameters */
    uint32_t hash = FNV_OFFSET_BASIS;
    while (*path != '\0') {
        hash ^= static_cast<uint32_t>(static_cast<uint8_t>(*path));
        hash *= FNV_PRIME;
        path++;
    }
    hash ^= static_cast<uint32_t>(static_cast<uint16_t>(width));
    hash *= FNV_PRIME;
    hash ^= static_cast<uint32_t>(static_cast<uint16_t>(height));
    hash *= FNV_PRIME;
    hash ^= static_cast<uint32_t>(opacity);
    hash *= FNV_PRIME;
    hash ^= static_cast<uint32_t>(resizeMode);
    hash *= FNV_PRIME;
    hash ^= static_cast<uint32_t>(blurLevel);
    hash *= FNV_PRIME;
    hash ^= static_cast<uint32_t>(algorithm);
    hash *= FNV_PRIME;
    /* Avoid collision with KEY_EMPTY */
    return (hash == KEY_EMPTY) ? 1 : hash;
}

int16_t BlitCache::FindSlot(const char* path, int16_t width, int16_t height,
    uint8_t opacity, uint8_t resizeMode,
    uint8_t blurLevel, uint8_t algorithm) const
{
    uint32_t key = HashKey(path, width, height, opacity, resizeMode, blurLevel, algorithm);
    for (uint16_t i = 0; i < MAX_ENTRIES; i++) {
        if (slots_[i].key == key && slots_[i].path != nullptr &&
            strcmp(slots_[i].path, path) == 0 &&
            slots_[i].width == width && slots_[i].height == height &&
            slots_[i].opacity == opacity && slots_[i].resizeMode == resizeMode &&
            slots_[i].blurLevel == blurLevel && slots_[i].algorithm == algorithm) {
            return static_cast<int16_t>(i);
        }
    }
    return -1;
}

int16_t BlitCache::FindEmptySlot() const
{
    for (uint16_t i = 0; i < MAX_ENTRIES; i++) {
        if (slots_[i].key == KEY_EMPTY) {
            return static_cast<int16_t>(i);
        }
    }
    return -1;
}

void BlitCache::RemoveSlot(int16_t index)
{
    if ((index < 0) || (index >= MAX_ENTRIES) || slots_[index].key == KEY_EMPTY) {
        return;
    }
    if (slots_[index].entry.buffer != nullptr) {
        totalBytes_ -= slots_[index].entry.buffer->GetSizeInBytes();
        delete slots_[index].entry.buffer;
        slots_[index].entry.buffer = nullptr;
    }
    if (slots_[index].path != nullptr) {
        UIFree(slots_[index].path);
        slots_[index].path = nullptr;
    }
    slots_[index].key = KEY_EMPTY;
    slots_[index].entry.lastUsed_ = 0;
    if (count_ > 0) {
        count_--;
    }
}

void BlitCache::EvictLRU()
{
    /* Find and evict the non-empty slot with the smallest lastUsed_ */
    int16_t oldest = -1;
    uint32_t minUsed = 0xFFFFFFFF;
    for (uint16_t i = 0; i < MAX_ENTRIES; i++) {
        if (slots_[i].key != KEY_EMPTY && slots_[i].entry.lastUsed_ < minUsed) {
            minUsed = slots_[i].entry.lastUsed_;
            oldest = static_cast<int16_t>(i);
        }
    }
    if (oldest >= 0) {
        RemoveSlot(oldest);
    }
}

RenderableBuffer* BlitCache::Get(const char* path, int16_t width, int16_t height,
    uint8_t opacity, uint8_t resizeMode,
    uint8_t blurLevel, uint8_t algorithm)
{
    if (path == nullptr) {
        return nullptr;
    }
    int16_t index = FindSlot(path, width, height, opacity, resizeMode, blurLevel, algorithm);
    if (index < 0) {
        return nullptr;
    }
    clock_++;
    slots_[index].entry.lastUsed_ = clock_;
    return slots_[index].entry.buffer;
}

void BlitCache::Put(const char* path, int16_t width, int16_t height,
    uint8_t opacity, uint8_t resizeMode,
    uint8_t blurLevel, uint8_t algorithm, RenderableBuffer* buffer)
{
    if ((path == nullptr) || (buffer == nullptr)) {
        delete buffer;
        return;
    }

    /* path copy: caller (Image::path_) may free the original pointer on SetSrc/destruction */
    size_t pathLen = strlen(path) + 1;
    char* pathCopy = static_cast<char*>(UIMalloc(static_cast<uint32_t>(pathLen)));
    if (pathCopy == nullptr) {
        delete buffer; // cannot build key, discard cache entry
        return;
    }
    if (strcpy_s(pathCopy, pathLen, path) != EOK) {
        UIFree(pathCopy);
        delete buffer;
        return;
    }

    /* Replace if already exists */
    int16_t index = FindSlot(path, width, height, opacity, resizeMode, blurLevel, algorithm);
    if (index >= 0) {
        RemoveSlot(index);
    }

    /* Find empty slot; evict LRU if no slot or quota exceeded */
    index = FindEmptySlot();
    while (index < 0 || totalBytes_ + buffer->GetSizeInBytes() > maxBytes_) {
        if (count_ == 0) {
            /* Quota insufficient for a single entry, free without caching */
            if (totalBytes_ + buffer->GetSizeInBytes() > maxBytes_) {
                UIFree(pathCopy);
                delete buffer;
                return;
            }
            break;
        }
        EvictLRU();
        index = FindEmptySlot();
    }

    slots_[index].key = HashKey(path, width, height, opacity, resizeMode, blurLevel, algorithm);
    slots_[index].path = pathCopy;
    slots_[index].width = width;
    slots_[index].height = height;
    slots_[index].opacity = opacity;
    slots_[index].resizeMode = resizeMode;
    slots_[index].blurLevel = blurLevel;
    slots_[index].algorithm = algorithm;
    slots_[index].entry.buffer = buffer;
    clock_++;
    slots_[index].entry.lastUsed_ = clock_;
    totalBytes_ += buffer->GetSizeInBytes();
    count_++;
}

void BlitCache::Clear()
{
    for (uint16_t i = 0; i < MAX_ENTRIES; i++) {
        RemoveSlot(static_cast<int16_t>(i));
    }
    totalBytes_ = 0;
    count_ = 0;
    clock_ = 0;
}

} // namespace OHOS
#endif
