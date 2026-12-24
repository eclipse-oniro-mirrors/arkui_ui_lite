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

#include "components/ui_xcomponent_view.h"
#include "components/ui_xcomponent_def.h"
#include "draw/draw_utils.h"
#include "engines/gfx/gfx_engine_manager.h"
#include "gfx_utils/graphic_frame.h"
#include "gfx_utils/graphic_log.h"

#include <cstdint>

namespace OHOS {

namespace {
class BufferGuard {
public:
    BufferGuard(Surface *surface, SurfaceBuffer *buffer) : surface_(surface), buffer_(buffer) {}

    ~BufferGuard()
    {
        if ((surface_ != nullptr) && (buffer_ != nullptr)) {
            surface_->ReleaseBuffer(buffer_);
        }
    }

    void Dismiss()
    {
        buffer_ = nullptr;
    }

private:
    Surface *surface_ { nullptr };
    SurfaceBuffer *buffer_ { nullptr };
};

/*
 * YUV420SP blending needs an engine with hardware composition support
 * (e.g. the mini platform RenderEngine SpecialBlit). The software blit path
 * (SoftEngine::Blit -> DrawUtils::BlendWithSoftWare, also inherited by
 * Hi3516GfxEngine on master) has no YUV branch and cannot render it.
 */
bool IsYuvBlitSupported()
{
    return XCOMPONENT_YUV_BLIT_SUPPORTED != 0;
}

/*
 * Whether the compositor stacks the UI (OSD) over a VO video layer
 * (e.g. hi3516 linux products). There the invalid (no-frame) state must
 * keep the UI pixels at alpha-0 — a blended style fill cannot punch
 * through an opaque parent, so the video layer would stay hidden.
 */
bool IsVoDirectCompositor()
{
    return XCOMPONENT_VO_DIRECT_COMPOSITOR != 0;
}

/*
 * Convert frame-level format (GraphicFrameFormat) and surface pixel format
 * (ImagePixelFormat) to the ColorMode used by the Blit engine.
 * The frame format is authoritative for YUV/encoded streams; for RGB the
 * actual surface pixel format is used instead of assuming ARGB8888.
 */
ColorMode FormatToColorMode(uint32_t frameFormat, uint32_t surfaceFormat)
{
    if (frameFormat == GRAPHIC_FRAME_FORMAT_NV12 || frameFormat == GRAPHIC_FRAME_FORMAT_NV21) {
        return YUV420SP;
    }
    if (frameFormat == GRAPHIC_FRAME_FORMAT_JPEG || frameFormat == GRAPHIC_FRAME_FORMAT_H264) {
        /* H264/JPEG encoded streams cannot be Blit directly */
        return UNKNOWN;
    }

    switch (surfaceFormat) {
        case IMAGE_PIXEL_FORMAT_RGB565:
            return RGB565;
        case IMAGE_PIXEL_FORMAT_ARGB1555:
            return ARGB1555;
        case IMAGE_PIXEL_FORMAT_RGB888:
            return RGB888;
        case IMAGE_PIXEL_FORMAT_ARGB8888:
            return ARGB8888;
        case IMAGE_PIXEL_FORMAT_NV12:
        case IMAGE_PIXEL_FORMAT_NV21:
            return YUV420SP;
        default:
            return ARGB8888;
    }
}

void FrameToBufferInfo(const GraphicFrame &frame, BufferInfo &bufferInfo, const Rect &srcRect,
    uint32_t surfaceFormat)
{
    /* chunk[0] = Y 平面（YUV）或整帧（ARGB） */
    const GraphicFrameChunk &chunk0 = frame.chunks[0];
    ColorMode colorMode = FormatToColorMode(static_cast<uint32_t>(frame.format), surfaceFormat);

    bufferInfo.rect = srcRect;
    bufferInfo.width = static_cast<uint16_t>(frame.width);
    bufferInfo.height = static_cast<uint16_t>(frame.height);
    bufferInfo.mode = colorMode;
    bufferInfo.phyAddr = reinterpret_cast<void *>(static_cast<uintptr_t>(chunk0.phyAddr));
    bufferInfo.virAddr = chunk0.virAddr;
    bufferInfo.stride = static_cast<uint32_t>(chunk0.stride);

    /* YUV 的 UV 平面偏移由具体引擎处理；当前软绘引擎只使用 virAddr/stride。 */
    if (colorMode != YUV420SP) {
        BaseGfxEngine::GetInstance()->AdjustLineStride(bufferInfo);
    }
}
} // namespace

UIXComponentView::UIXComponentView()
{
    surface_.reset(Surface::CreateSurface());
    if (surface_ == nullptr) {
        GRAPHIC_LOGE("UIXComponentView: create surface failed");
        return;
    }
    surface_->SetQueueSize(XCOMPONENT_DEFAULT_QUEUE_SIZE);
    surface_->SetUsage(BUFFER_CONSUMER_USAGE_HARDWARE);
    if (IsValidXComponentSize(GetWidth(), GetHeight())) {
        surface_->SetWidthAndHeight(GetWidth(), GetHeight());
    }

    surfaceId_ = surface_->GetSurfaceId();
    if (surfaceId_ == 0) {
        GRAPHIC_LOGE("UIXComponentView: get surface id failed");
        surface_.reset();
        return;
    }
    listener_ = std::make_shared<ConsumerListener>(this);
    if (listener_ == nullptr) {
        GRAPHIC_LOGE("UIXComponentView: create listener failed");
        surfaceId_ = 0;
        surface_.reset();
        return;
    }
    surface_->RegisterConsumerListener(*listener_);
    UpdateSurfaceRegion();
    std::lock_guard<std::mutex> lock(mutex_);
    UpdateSurfaceCacheLocked();
}

UIXComponentView::~UIXComponentView()
{
    FireDestroy();
    StopConsumption();
    if (surface_ != nullptr) {
        surface_->UnregisterConsumerListener();
    }
    listener_ = nullptr;
    surface_.reset();
    surfaceId_ = 0;
}

void UIXComponentView::StopConsumption()
{
    std::lock_guard<std::mutex> lock(mutex_);
    isStarted_ = false;
    if ((surface_ != nullptr) && (currentBuffer_ != nullptr)) {
        surface_->ReleaseBuffer(currentBuffer_);
    }
    currentBuffer_ = nullptr;
}

void UIXComponentView::UpdateSurfaceCacheLocked()
{
    if (surface_ == nullptr) {
        surfaceWidth_ = 0;
        surfaceHeight_ = 0;
        return;
    }
    surfaceWidth_ = static_cast<int32_t>(surface_->GetWidth());
    surfaceHeight_ = static_cast<int32_t>(surface_->GetHeight());
}

void UIXComponentView::ConsumerListener::OnBufferAvailable()
{
    if (view_ != nullptr) {
        view_->NotifyFrameAvailable();
    }
}

void UIXComponentView::NotifyFrameAvailable()
{
    FrameAvailableCallback callback = nullptr;
    void *data = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!isStarted_) {
            return;
        }
        callback = frameCallback_;
        data = frameCallbackData_;
    }
    if (callback != nullptr) {
        callback(data);
        return;
    }
    Invalidate();
}

void UIXComponentView::RegisterLoadCallback(XComponentEventCallback callback, void *data)
{
    std::lock_guard<std::mutex> lock(mutex_);
    loadCallback_ = callback;
    loadCallbackData_ = data;
}

void UIXComponentView::RegisterDestroyCallback(XComponentEventCallback callback, void *data)
{
    std::lock_guard<std::mutex> lock(mutex_);
    destroyCallback_ = callback;
    destroyCallbackData_ = data;
}

void UIXComponentView::RegisterFrameAvailableCallback(FrameAvailableCallback callback, void *data)
{
    std::lock_guard<std::mutex> lock(mutex_);
    frameCallback_ = callback;
    frameCallbackData_ = data;
}

void UIXComponentView::FireLoad()
{
    XComponentEventCallback callback = nullptr;
    void *data = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (loadFired_ || loadCallback_ == nullptr) {
            return;
        }
        loadFired_ = true;
        callback = loadCallback_;
        data = loadCallbackData_;
        loadCallback_ = nullptr;
        loadCallbackData_ = nullptr;
    }
    callback(data);
}

void UIXComponentView::FireDestroy()
{
    XComponentEventCallback callback = nullptr;
    void *data = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (destroyFired_ || destroyCallback_ == nullptr) {
            return;
        }
        destroyFired_ = true;
        callback = destroyCallback_;
        data = destroyCallbackData_;
        destroyCallback_ = nullptr;
        destroyCallbackData_ = nullptr;
    }
    callback(data);
}

int32_t UIXComponentView::SetSurfaceSize(int32_t width, int32_t height)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if ((surface_ == nullptr) || !IsValidXComponentSize(width, height)) {
        GRAPHIC_LOGE("UIXComponentView: invalid surface size %dx%d", width, height);
        return -1;
    }
    if ((surfaceWidth_ == width) && (surfaceHeight_ == height)) {
        return 0;
    }
    surface_->SetWidthAndHeight(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
    UpdateSurfaceCacheLocked();
    return 0;
}

int32_t UIXComponentView::SetQueueSize(uint8_t queueSize)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if ((surface_ == nullptr) || (queueSize == 0) || (queueSize > SURFACE_MAX_QUEUE_SIZE)) {
        GRAPHIC_LOGE("UIXComponentView: invalid queue size %u", static_cast<uint32_t>(queueSize));
        return -1;
    }
    surface_->SetQueueSize(queueSize);
    return 0;
}

void UIXComponentView::UpdateSurfaceRegion()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (surface_ == nullptr) {
        return;
    }
    const Rect &rect = GetRect();
    if (!IsValidXComponentSize(rect.GetWidth(), rect.GetHeight())) {
        return;
    }
    if ((surfaceWidth_ == rect.GetWidth()) && (surfaceHeight_ == rect.GetHeight())) {
        return;
    }
    surface_->SetWidthAndHeight(static_cast<uint32_t>(rect.GetWidth()), static_cast<uint32_t>(rect.GetHeight()));
    UpdateSurfaceCacheLocked();
}

void UIXComponentView::SetPosition(int16_t x, int16_t y, int16_t width, int16_t height)
{
    UIView::SetPosition(x, y, width, height);
    UpdateSurfaceRegion();
}

void UIXComponentView::Resize(int16_t width, int16_t height)
{
    UIView::Resize(width, height);
    UpdateSurfaceRegion();
}

void UIXComponentView::SetWidth(int16_t width)
{
    UIView::SetWidth(width);
    UpdateSurfaceRegion();
}

void UIXComponentView::SetHeight(int16_t height)
{
    UIView::SetHeight(height);
    UpdateSurfaceRegion();
}

bool UIXComponentView::OnPreDraw(Rect &invalidatedArea) const
{
    (void)invalidatedArea;
    return false;
}

void UIXComponentView::OnDraw(BufferInfo &gfxDstBuffer, const Rect &invalidatedArea)
{
    Draw(gfxDstBuffer, invalidatedArea);
}

void UIXComponentView::DrawInvalidState(BufferInfo &gfxDstBuffer, const Rect &invalidatedArea)
{
    /*
     * Invalid (no-frame) state:
     * - VO-direct compositor platforms: write alpha-0 directly
     *   (DrawTranspantArea bypasses blending) so the video layer shows through;
     * - other platforms: draw the view style background.
     */
    if (IsVoDirectCompositor()) {
        DrawUtils::GetInstance()->DrawTranspantArea(gfxDstBuffer, GetRect(), invalidatedArea);
    } else {
        UIView::OnDraw(gfxDstBuffer, invalidatedArea);
    }
}

void UIXComponentView::UpdateCurrentBufferLocked()
{
    SurfaceBuffer *buffer = (surface_ == nullptr) ? nullptr : surface_->AcquireBuffer();
    if (buffer != nullptr) {
        if (currentBuffer_ != nullptr) {
            surface_->ReleaseBuffer(currentBuffer_);
        }
        currentBuffer_ = buffer;
    }
}

bool UIXComponentView::SkipFrameLocked(GraphicFrame &frame, uint32_t frameFmt)
{
    /* H264/JPEG encoded streams cannot be rendered via Blit */
    if (frameFmt == GRAPHIC_FRAME_FORMAT_H264 || frameFmt == GRAPHIC_FRAME_FORMAT_JPEG) {
        return true;
    }

    /* legacy frames may miss virAddr/width/height/stride; fall back to the
     * buffer and Surface configuration */
    if (frame.chunks[0].virAddr == nullptr) {
        frame.chunks[0].virAddr = currentBuffer_->GetVirAddr();
    }
    if (frame.width == 0) {
        frame.width = surface_->GetWidth();
    }
    if (frame.height == 0) {
        frame.height = surface_->GetHeight();
    }
    if (frame.chunks[0].stride == 0) {
        frame.chunks[0].stride = surface_->GetStride();
    }
    if ((frame.chunks[0].virAddr == nullptr) || (frame.width == 0) || (frame.height == 0) ||
        (frame.chunks[0].stride == 0)) {
        GRAPHIC_LOGE("UIXComponentView: invalid frame geometry %ux%u, stride=%u",
            static_cast<uint32_t>(frame.width), static_cast<uint32_t>(frame.height), frame.chunks[0].stride);
        return true;
    }

    /* YUV frames need a hardware-capable engine; the software blit path (also
     * inherited by Hi3516GfxEngine on master) has no YUV branch and cannot
     * render them. Judge by the resolved color mode, which covers both
     * frame-level YUV formats and the surface-format fallback path. */
    ColorMode resolvedMode = FormatToColorMode(frameFmt, surface_->GetFormat());
    if (resolvedMode == YUV420SP && !IsYuvBlitSupported()) {
        GRAPHIC_LOGW("UIXComponentView: current engine does not support YUV blit, skip frame");
        return true;
    }
    return false;
}

bool UIXComponentView::CalcClipArea(const Rect &invalidatedArea, const GraphicFrame &frame, Rect &maskedArea)
{
    Rect viewRect = GetRect();
    Rect frameArea(viewRect.GetLeft(), viewRect.GetTop(),
        static_cast<int16_t>(viewRect.GetLeft() + static_cast<int16_t>(frame.width) - 1),
        static_cast<int16_t>(viewRect.GetTop() + static_cast<int16_t>(frame.height) - 1));
    maskedArea = Rect(invalidatedArea);
    return maskedArea.Intersect(maskedArea, viewRect) && maskedArea.Intersect(maskedArea, frameArea);
}

void UIXComponentView::BlitFrameLocked(BufferInfo &gfxDstBuffer, const Rect &maskedArea,
    const GraphicFrame &frame)
{
    Rect viewRect = GetRect();
    /* 软绘 Blit 使用 src.rect 的宽高作为绘制区域，这里必须用实际裁剪后的尺寸 */
    Rect srcRect = { static_cast<int16_t>(maskedArea.GetLeft() - viewRect.GetLeft()),
                     static_cast<int16_t>(maskedArea.GetTop() - viewRect.GetTop()),
                     static_cast<int16_t>(maskedArea.GetRight() - viewRect.GetLeft()),
                     static_cast<int16_t>(maskedArea.GetBottom() - viewRect.GetTop()) };
    BufferInfo srcBufferInfo = {};
    FrameToBufferInfo(frame, srcBufferInfo, srcRect, surface_->GetFormat());

    BlendOption option;
    option.opacity = OPA_OPAQUE;
    option.mode = (srcBufferInfo.mode == YUV420SP) ? BLEND_SRC : BLEND_SRC_OVER;
    Point dstPoint = { maskedArea.GetX(), maskedArea.GetY() };
    BaseGfxEngine::GetInstance()->Blit(gfxDstBuffer, dstPoint, srcBufferInfo, maskedArea, option);
}

void UIXComponentView::Draw(BufferInfo &gfxDstBuffer, const Rect &invalidatedArea)
{
    // The lock protects currentBuffer_ lifetime as well; Draw, the size
    // setters and Stop all run on the UI thread, so a contending thread is
    // only the producer-side NotifyFrameAvailable (back-pressure, not a UI
    // stall). Current surface_lite AcquireBuffer/ReleaseBuffer do not invoke
    // IBufferConsumerListener::OnBufferAvailable (only producer EnqueueBuffer
    // and BufferQueue::AttachBuffer do), so holding mutex_ here cannot
    // re-enter this view.
    std::lock_guard<std::mutex> lock(mutex_);
    if ((surface_ == nullptr) || !isStarted_) {
        DrawInvalidState(gfxDstBuffer, invalidatedArea);
        return;
    }

    UpdateCurrentBufferLocked();
    if (currentBuffer_ == nullptr) {
        DrawInvalidState(gfxDstBuffer, invalidatedArea);
        return;
    }

    BufferGuard guard(surface_.get(), currentBuffer_);

    GraphicFrame frame = {};
    int32_t ret = currentBuffer_->GetFrame(frame);
    if ((ret != 0) || (frame.chunkCount == 0)) {
        GRAPHIC_LOGE("UIXComponentView: GetFrame failed, ret=%d, chunkCount=%u",
            ret, static_cast<uint32_t>(frame.chunkCount));
        currentBuffer_ = nullptr;
        DrawInvalidState(gfxDstBuffer, invalidatedArea);
        return;
    }

    const uint32_t frameFmt = static_cast<uint32_t>(frame.format);
    if (SkipFrameLocked(frame, frameFmt)) {
        guard.Dismiss();
        return;
    }

    Rect maskedArea;
    if (!CalcClipArea(invalidatedArea, frame, maskedArea)) {
        guard.Dismiss();
        return;
    }

    BlitFrameLocked(gfxDstBuffer, maskedArea, frame);
    guard.Dismiss();
}

} // namespace OHOS
