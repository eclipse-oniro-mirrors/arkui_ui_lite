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
 * BlitCache — 位图搬运缓存
 *
 * 缓存"可渲染的最终形态"（已缩放、已混合的 ARGB8888 像素），
 * 后续渲染退化为纯 NEON memcpy，跳过缩放插值和 alpha 混合。
 *
 * 设计参考 L2 ImageCache（缓存 RSImage），在纯 CPU 渲染下
 * 用预渲染像素替代 GPU 纹理。缓存管理层与渲染后端解耦，
 * 未来支持 GPU/TDE 时只需新增 RenderableBuffer 子类。
 *
 * 架构分层：
 * ┌─────────────────────────────────────┐
 * │ UIImageView::OnDraw（调用方）        │
 * │   查缓存 → 命中则 blit               │
 * │   未命中 → 正常渲染 + 写缓存          │
 * ├─────────────────────────────────────┤
 * │ BlitCache（缓存管理层 — 通用）       │
 * │   key = (path, size, opa, mode)      │
 * │   LRU 管理、全局共享、跨组件复用      │
 * ├─────────────────────────────────────┤
 * │ RenderableBuffer（后端 — 可替换）     │
 * │   CPU：ARGB8888 → NEON memcpy        │
 * │   GPU：纹理 → 纹理绑定+GPU 合成      │
 * │   TDE：物理地址 → TDE DMA Blit      │
 * └─────────────────────────────────────┘
 */

/*
 * 渲染后端抽象接口。
 * 子类持有具体后端资源（CPU 像素 / GPU 纹理 / TDE 物理地址），
 * 并实现 BlitTo 将内容搬运到目标 framebuffer。
 */
class RenderableBuffer {
public:
    virtual ~RenderableBuffer() = default;

    /*
     * 将缓存内容搬运到 framebuffer。
     * dst: framebuffer 信息
     * pos: 缓存内容在屏幕上的位置（首次渲染时的 contentRect）
     * mask: 本次重绘的有效区域（invalidatedArea），blit 裁剪到该区域
     */
    virtual void BlitTo(BufferInfo& dst, const Rect& pos, const Rect& mask) = 0;

    /* 缓存内容占用的内存大小（字节），用于 LRU 内存配额管理 */
    virtual uint32_t GetSizeInBytes() const = 0;
};

/*
 * CPU 渲染后端：持有预渲染的 ARGB8888 像素数据。
 * BlitTo 使用行级 memcpy（自动应用 NEON 优化）。
 */
class CpuPixelBuffer : public RenderableBuffer {
public:
    CpuPixelBuffer(uint8_t* data, int16_t width, int16_t height);
    ~CpuPixelBuffer() override;

    void BlitTo(BufferInfo& dst, const Rect& pos, const Rect& mask) override;
    uint32_t GetSizeInBytes() const override
    {
        return static_cast<uint32_t>(width_) * height_ * BYTES_PER_PIXEL;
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
 * BlitCache — 全局共享的位图搬运缓存。
 *
 * Key: (path, width, height, opacity, resizeMode, blurLevel, algorithm)
 * Value: RenderableBuffer（渲染后端相关的可渲染对象）
 *
 * 所有影响渲染输出的属性（缩放尺寸、不透明度、填充模式、模糊等级、
 * 插值算法）全部纳入 key——参考 L2 RSImage::IsEqual 把 imageFit_/
 * imageRepeat_/scale_/radius_ 全部纳入相等性判断的设计。
 *
 * LRU 淘汰策略：总内存超过 maxBytes 时淘汰最久未使用的条目。
 *
 * 注意：BlitCache 持有 path 字符串的独立副本（malloc 拷贝），
 * 调用方的 Image::path_ 释放后缓存条目仍有效（避免悬垂指针）。
 *
 * 线程安全：ui_lite 渲染在单线程（UITaskPost），无需加锁。
 */
class BlitCache {
public:
    static constexpr uint32_t DEFAULT_MAX_BYTES = 4 * 1024 * 1024; // 4MB

    static BlitCache& GetInstance();

    /*
     * 查找缓存（path 参数只需调用期间有效，缓存内部持有副本）。
     * 命中返回 RenderableBuffer（调用方调用 BlitTo 完成渲染），
     * 未命中返回 nullptr（调用方走正常渲染后调 Put 写入缓存）。
     */
    RenderableBuffer* Get(const char* path, int16_t width, int16_t height,
        uint8_t opacity, uint8_t resizeMode,
        uint8_t blurLevel, uint8_t algorithm);

    /*
     * 写入缓存（首次渲染后调用）。
     * BlitCache 接管 buffer 的所有权（LRU 淘汰时 delete）。
     */
    void Put(const char* path, int16_t width, int16_t height,
        uint8_t opacity, uint8_t resizeMode,
        uint8_t blurLevel, uint8_t algorithm, RenderableBuffer* buffer);

    /* 清空全部缓存 */
    void Clear();

    /* 设置内存上限（字节） */
    void SetMaxBytes(uint32_t maxBytes)
    {
        maxBytes_ = maxBytes;
    }

    /* 当前缓存总内存（字节） */
    uint32_t GetTotalBytes() const
    {
        return totalBytes_;
    }

    /* 当前缓存条目数 */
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
        uint32_t lastUsed_; // LRU 时钟，越大越新
    };

    /* 固定大小哈希表（避免动态分配），线性探测 */
    static constexpr uint16_t MAX_ENTRIES = 32;
    static constexpr uint32_t KEY_EMPTY = 0;
    static constexpr uint32_t FNV_OFFSET_BASIS = 2166136261;
    static constexpr uint32_t FNV_PRIME = 16777619;

    struct Slot {
        uint32_t key;      // 组合哈希
        char* path;        // path 副本（BlitCache 所有，RemoveSlot 时 free）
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
