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

#include "imgdecode/blit_cache.h"
#include <cstdlib>
#include <cstring>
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
        free(data_);
        data_ = nullptr;
    }
}

void CpuPixelBuffer::BlitTo(BufferInfo& dst, const Rect& pos, const Rect& mask)
{
    if ((data_ == nullptr) || (dst.virAddr == nullptr)) {
        return;
    }

    /* 有效区域 = 缓存内容屏幕位置 ∩ 重绘区域 ∩ framebuffer 边界 */
    Rect clip;
    clip.Intersect(pos, mask);
    Rect fbRect(0, 0, dst.rect.GetWidth() - 1, dst.rect.GetHeight() - 1);
    clip.Intersect(clip, fbRect);
    if ((clip.GetWidth() <= 0) || (clip.GetHeight() <= 0)) {
        return;
    }

    /*
     * 行级 memcpy：将预渲染像素拷贝到 framebuffer。
     * 源 buffer 紧凑存储（stride = width * 4），缓存内容起点对应
     * 屏幕坐标 pos 左上角，clip 区域映射回缓存内坐标。
     * ARM NEON 下 memcpy 自动向量化，接近理论带宽。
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
    /* FNV-1a 风格哈希：path 字符串 + 几何/属性参数 */
    uint32_t hash = 2166136261; // FNV offset basis
    while (*path != '\0') {
        hash ^= static_cast<uint32_t>(static_cast<uint8_t>(*path));
        hash *= 16777619; // FNV prime
        path++;
    }
    hash ^= static_cast<uint32_t>(static_cast<uint16_t>(width));
    hash *= 16777619;
    hash ^= static_cast<uint32_t>(static_cast<uint16_t>(height));
    hash *= 16777619;
    hash ^= static_cast<uint32_t>(opacity);
    hash *= 16777619;
    hash ^= static_cast<uint32_t>(resizeMode);
    hash *= 16777619;
    hash ^= static_cast<uint32_t>(blurLevel);
    hash *= 16777619;
    hash ^= static_cast<uint32_t>(algorithm);
    hash *= 16777619;
    /* 避免与 KEY_EMPTY 冲突 */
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
        free(slots_[index].path);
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
    /* 找到 lastUsed_ 最小的非空槽位并淘汰 */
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
        return;
    }

    /* path 副本：调用方（Image::path_）可能在 SetSrc/析构时释放原指针 */
    size_t pathLen = strlen(path) + 1;
    char* pathCopy = static_cast<char*>(malloc(pathLen));
    if (pathCopy == nullptr) {
        delete buffer; // 无法建 key，放弃缓存
        return;
    }
    if (strcpy_s(pathCopy, pathLen, path) != EOK) {
        free(pathCopy);
        delete buffer;
        return;
    }

    /* 已存在则替换 */
    int16_t index = FindSlot(path, width, height, opacity, resizeMode, blurLevel, algorithm);
    if (index >= 0) {
        RemoveSlot(index);
    }

    /* 找空槽；无空槽或超配额则 LRU 淘汰 */
    index = FindEmptySlot();
    while (index < 0 || totalBytes_ + buffer->GetSizeInBytes() > maxBytes_) {
        if (count_ == 0) {
            /* 配额不足以容纳单个条目，直接释放不缓存 */
            if (totalBytes_ + buffer->GetSizeInBytes() > maxBytes_) {
                free(pathCopy);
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
