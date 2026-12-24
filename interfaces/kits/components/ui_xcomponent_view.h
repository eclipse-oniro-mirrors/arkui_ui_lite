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

#ifndef GRAPHIC_LITE_UI_XCOMPONENT_VIEW_H
#define GRAPHIC_LITE_UI_XCOMPONENT_VIEW_H

#include "components/ui_view.h"
#include <memory>
#include <mutex>

#include "surface.h"

#include <cstdint>

namespace OHOS {

class UIXComponentView : public UIView {
public:
    using XComponentEventCallback = void (*)(void *data);
    using FrameAvailableCallback = void (*)(void *data);

    UIXComponentView();
    ~UIXComponentView() override;

    uint64_t GetSurfaceId() const
    {
        return surfaceId_;
    }

    bool IsReady() const
    {
        return surface_ != nullptr && surfaceId_ != 0;
    }

    void RegisterLoadCallback(XComponentEventCallback callback, void *data);
    void RegisterDestroyCallback(XComponentEventCallback callback, void *data);
    void RegisterFrameAvailableCallback(FrameAvailableCallback callback, void *data);
    void FireLoad();
    void FireDestroy();

    int32_t SetSurfaceSize(int32_t width, int32_t height);
    int32_t SetQueueSize(uint8_t queueSize);
    void SetPosition(int16_t x, int16_t y, int16_t width, int16_t height) override;
    void Resize(int16_t width, int16_t height) override;
    void SetWidth(int16_t width) override;
    void SetHeight(int16_t height) override;

    bool OnPreDraw(Rect &invalidatedArea) const override;
    void OnDraw(BufferInfo &gfxDstBuffer, const Rect &invalidatedArea) override;

private:
    class ConsumerListener final : public IBufferConsumerListener {
    public:
        explicit ConsumerListener(UIXComponentView *view) : view_(view) {}

        void OnBufferAvailable() override;

    private:
        UIXComponentView *view_ { nullptr };
    };

    void NotifyFrameAvailable();
    void StopConsumption();
    void UpdateSurfaceCacheLocked();
    void UpdateSurfaceRegion();
    void Draw(BufferInfo &gfxDstBuffer, const Rect &invalidatedArea);
    void DrawInvalidState(BufferInfo &gfxDstBuffer, const Rect &invalidatedArea);
    void UpdateCurrentBufferLocked();
    bool SkipFrameLocked(GraphicFrame &frame, uint32_t frameFmt);
    bool CalcClipArea(const Rect &invalidatedArea, const GraphicFrame &frame, Rect &maskedArea);
    void BlitFrameLocked(BufferInfo &gfxDstBuffer, const Rect &maskedArea, const GraphicFrame &frame);

    mutable std::mutex mutex_;
    std::unique_ptr<Surface> surface_;
    std::shared_ptr<ConsumerListener> listener_;
    SurfaceBuffer *currentBuffer_ { nullptr };
    uint64_t surfaceId_ { 0 };
    bool isStarted_ { true };
    int32_t surfaceWidth_ { 0 };
    int32_t surfaceHeight_ { 0 };
    XComponentEventCallback loadCallback_ { nullptr };
    void *loadCallbackData_ { nullptr };
    XComponentEventCallback destroyCallback_ { nullptr };
    void *destroyCallbackData_ { nullptr };
    FrameAvailableCallback frameCallback_ { nullptr };
    void *frameCallbackData_ { nullptr };
    bool loadFired_ { false };
    bool destroyFired_ { false };
};

} // namespace OHOS

#endif // GRAPHIC_LITE_UI_XCOMPONENT_VIEW_H
