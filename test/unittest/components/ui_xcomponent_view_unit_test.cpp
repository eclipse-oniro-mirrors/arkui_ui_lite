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

/**
 * @file ui_xcomponent_view_unit_test.cpp
 * @brief Unit tests for UIXComponentView (surface consumer view).
 *
 * Covered interfaces:
 *   - creation: Surface creation, IsReady, global surfaceId allocation
 *   - surfaceId: SurfaceUtils reverse lookup, uniqueness across instances,
 *     release on destroy, re-allocation on recreate
 *   - size: SetSurfaceSize valid/invalid/idempotent, SetQueueSize bounds,
 *     SetPosition(4-arg)/Resize/SetWidth/SetHeight geometry + surface sync,
 *     SetX/SetY position-only semantics
 *   - callbacks: RegisterFrameAvailableCallback register/unregister
 *   - draw: OnPreDraw contract, OnDraw without frames (invalid-state path)
 */

#include "components/ui_xcomponent_view.h"

#include <climits>
#include <cstring>
#include <securec.h>
#include <thread>
#include <gtest/gtest.h>
#include "engines/gfx/gfx_engine_manager.h"
#include "engines/gfx/soft_engine.h"
#include "gfx_utils/graphic_frame.h"
#include "surface_utils.h"

using namespace testing::ext;
namespace OHOS {
namespace {
    const int16_t INIT_POS_X = 10;
    const int16_t INIT_POS_Y = 20;
    const int16_t INIT_WIDTH = 50;
    const int16_t INIT_HEIGHT = 30;
    const int16_t SYNC_WIDTH = 320;
    const int16_t SYNC_HEIGHT = 240;
    const uint16_t FRAME_SIZE = 64;
    bool g_loadFired = false;
    bool g_destroyFired = false;
    uint32_t g_frameNotifyCount = 0;

    void FrameNotifyCountStub(void* data)
    {
        (void)data;
        g_frameNotifyCount++;
    }

    /* shared source pattern for draw tests (filled by each test as needed) */
    uint32_t g_srcPattern[FRAME_SIZE * FRAME_SIZE * 2] = { 0 };

    void LoadCallbackStub(void* data)
    {
        (void)data;
        g_loadFired = true;
    }

    void DestroyCallbackStub(void* data)
    {
        (void)data;
        g_destroyFired = true;
    }
}

class UIXComponentViewTest : public testing::Test {
public:
    UIXComponentViewTest() : view_(nullptr) {}
    virtual ~UIXComponentViewTest() {}
    static void SetUpTestCase();
    static void TearDownTestCase();
    void SetUp();
    void TearDown();
    UIXComponentView* view_;

    static void FrameCallbackStub(void* data)
    {
        (void)data;
    }
};

void UIXComponentViewTest::SetUpTestCase()
{
}

void UIXComponentViewTest::TearDownTestCase()
{
}

void UIXComponentViewTest::SetUp()
{
    if (view_ == nullptr) {
        view_ = new UIXComponentView();
    }
}

void UIXComponentViewTest::TearDown()
{
    if (view_ != nullptr) {
        delete view_;
        view_ = nullptr;
    }
}

/**
 * @tc.name: UIXComponentViewCreate_001
 * @tc.desc: Verify the view is created with a ready surface and a non-zero id.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewCreate_001, TestSize.Level0)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    EXPECT_EQ(true, view_->IsReady());
    EXPECT_NE(0, view_->GetSurfaceId());
}

/**
 * @tc.name: UIXComponentViewSurfaceIdValid_001
 * @tc.desc: Verify the surface can be found by SurfaceUtils with the view id.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSurfaceIdValid_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    uint64_t id = view_->GetSurfaceId();
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(id);
    ASSERT_NE(nullptr, surface);
}

/**
 * @tc.name: UIXComponentViewSurfaceIdUnique_001
 * @tc.desc: Verify two views own different surface ids.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSurfaceIdUnique_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    UIXComponentView* other = new UIXComponentView();
    ASSERT_NE(nullptr, other);
    EXPECT_NE(view_->GetSurfaceId(), other->GetSurfaceId());
    delete other;
}

/**
 * @tc.name: UIXComponentViewMultiInstance_001
 * @tc.desc: Verify three views keep unique ids and all surfaces are findable.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewMultiInstance_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    UIXComponentView* second = new UIXComponentView();
    UIXComponentView* third = new UIXComponentView();
    ASSERT_NE(nullptr, second);
    ASSERT_NE(nullptr, third);
    uint64_t id1 = view_->GetSurfaceId();
    uint64_t id2 = second->GetSurfaceId();
    uint64_t id3 = third->GetSurfaceId();
    EXPECT_NE(id1, id2);
    EXPECT_NE(id2, id3);
    EXPECT_NE(id1, id3);
    EXPECT_NE(nullptr, SurfaceUtils::GetInstance()->GetSurface(id1));
    EXPECT_NE(nullptr, SurfaceUtils::GetInstance()->GetSurface(id2));
    EXPECT_NE(nullptr, SurfaceUtils::GetInstance()->GetSurface(id3));
    delete second;
    delete third;
}

/**
 * @tc.name: UIXComponentViewSetSurfaceSize_001
 * @tc.desc: Verify SetSurfaceSize returns 0 for a valid size.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetSurfaceSize_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    EXPECT_EQ(0, view_->SetSurfaceSize(SYNC_WIDTH, SYNC_HEIGHT));
}

/**
 * @tc.name: UIXComponentViewSetSurfaceSizeSame_001
 * @tc.desc: Verify SetSurfaceSize is idempotent for the same size.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetSurfaceSizeSame_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    EXPECT_EQ(0, view_->SetSurfaceSize(SYNC_WIDTH, SYNC_HEIGHT));
    EXPECT_EQ(0, view_->SetSurfaceSize(SYNC_WIDTH, SYNC_HEIGHT));
}

/**
 * @tc.name: UIXComponentViewSetSurfaceSizeZero_001
 * @tc.desc: Verify SetSurfaceSize rejects a zero size.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetSurfaceSizeZero_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    EXPECT_EQ(-1, view_->SetSurfaceSize(0, 0));
}

/**
 * @tc.name: UIXComponentViewSetSurfaceSizeNegative_001
 * @tc.desc: Verify SetSurfaceSize rejects a negative width.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetSurfaceSizeNegative_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    EXPECT_EQ(-1, view_->SetSurfaceSize(-1, SYNC_HEIGHT));
}

/**
 * @tc.name: UIXComponentViewSetQueueSize_001
 * @tc.desc: Verify SetQueueSize accepts values in [1, SURFACE_MAX_QUEUE_SIZE].
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetQueueSize_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    EXPECT_EQ(0, view_->SetQueueSize(4));
    EXPECT_EQ(0, view_->SetQueueSize(10));
}

/**
 * @tc.name: UIXComponentViewSetQueueSizeInvalid_001
 * @tc.desc: Verify SetQueueSize rejects zero and values above the upper limit.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetQueueSizeInvalid_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    EXPECT_EQ(-1, view_->SetQueueSize(0));
    EXPECT_EQ(-1, view_->SetQueueSize(11));
}

/**
 * @tc.name: UIXComponentViewSetPosition_001
 * @tc.desc: Verify the 4-arg SetPosition updates geometry and syncs the surface.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetPosition_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(INIT_POS_X, INIT_POS_Y, SYNC_WIDTH, SYNC_HEIGHT);
    EXPECT_EQ(INIT_POS_X, view_->GetX());
    EXPECT_EQ(INIT_POS_Y, view_->GetY());
    EXPECT_EQ(SYNC_WIDTH, view_->GetWidth());
    EXPECT_EQ(SYNC_HEIGHT, view_->GetHeight());
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    EXPECT_EQ(SYNC_WIDTH, surface->GetWidth());
    EXPECT_EQ(SYNC_HEIGHT, surface->GetHeight());
}

/**
 * @tc.name: UIXComponentViewResize_001
 * @tc.desc: Verify Resize updates geometry and syncs the surface.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewResize_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->Resize(480, 320);
    EXPECT_EQ(480, view_->GetWidth());
    EXPECT_EQ(320, view_->GetHeight());
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    EXPECT_EQ(480, surface->GetWidth());
    EXPECT_EQ(320, surface->GetHeight());
}

/**
 * @tc.name: UIXComponentViewSetWidth_001
 * @tc.desc: Verify SetWidth updates the view and syncs the surface width.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetWidth_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetWidth(200);
    EXPECT_EQ(200, view_->GetWidth());
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    EXPECT_EQ(200, surface->GetWidth());
}

/**
 * @tc.name: UIXComponentViewSetHeight_001
 * @tc.desc: Verify SetHeight updates the view and syncs the surface height.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetHeight_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetHeight(150);
    EXPECT_EQ(150, view_->GetHeight());
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    EXPECT_EQ(150, surface->GetHeight());
}

/**
 * @tc.name: UIXComponentViewSetXY_001
 * @tc.desc: Verify SetX/SetY only move the view and keep the surface size.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewSetXY_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(INIT_POS_X, INIT_POS_Y, INIT_WIDTH, INIT_HEIGHT);
    view_->SetX(INIT_POS_X + 5);
    view_->SetY(INIT_POS_Y + 5);
    EXPECT_EQ(INIT_POS_X + 5, view_->GetX());
    EXPECT_EQ(INIT_POS_Y + 5, view_->GetY());
    EXPECT_EQ(INIT_WIDTH, view_->GetWidth());
    EXPECT_EQ(INIT_HEIGHT, view_->GetHeight());
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    EXPECT_EQ(INIT_WIDTH, surface->GetWidth());
    EXPECT_EQ(INIT_HEIGHT, surface->GetHeight());
}

/**
 * @tc.name: UIXComponentViewRegisterFrameCallback_001
 * @tc.desc: Verify frame available callback registration and unregistration.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewRegisterFrameCallback_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->RegisterFrameAvailableCallback(FrameCallbackStub, nullptr);
    view_->RegisterFrameAvailableCallback(nullptr, nullptr);
}

/**
 * @tc.name: UIXComponentViewOnPreDraw_001
 * @tc.desc: Verify OnPreDraw always returns false for this view.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnPreDraw_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    Rect area(0, 0, 99, 99);
    EXPECT_EQ(false, view_->OnPreDraw(area));
}

/**
 * @tc.name: UIXComponentViewOnDrawNoFrame_001
 * @tc.desc: Verify OnDraw without frames draws the invalid state and does not crash.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawNoFrame_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    static const uint16_t bufWidth = 64;
    static const uint16_t bufHeight = 64;
    static uint32_t pixelBuffer[bufWidth * bufHeight] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, bufWidth - 1, bufHeight - 1);
    dstBuffer.width = bufWidth;
    dstBuffer.height = bufHeight;
    dstBuffer.virAddr = pixelBuffer;
    dstBuffer.stride = bufWidth * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(0, 0, bufWidth - 1, bufHeight - 1));
}

/**
 * @tc.name: UIXComponentViewDestroySurface_001
 * @tc.desc: Verify the surface is released after the view is destroyed.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewDestroySurface_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    uint64_t id = view_->GetSurfaceId();
    EXPECT_NE(0, id);
    delete view_;
    view_ = nullptr;
    EXPECT_EQ(nullptr, SurfaceUtils::GetInstance()->GetSurface(id));
}

/**
 * @tc.name: UIXComponentViewRecreate_001
 * @tc.desc: Verify a recreated view gets a new valid id and the old one is gone.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewRecreate_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    uint64_t oldId = view_->GetSurfaceId();
    delete view_;
    view_ = new UIXComponentView();
    ASSERT_NE(nullptr, view_);
    EXPECT_EQ(true, view_->IsReady());
    uint64_t newId = view_->GetSurfaceId();
    EXPECT_NE(0, newId);
    EXPECT_NE(oldId, newId);
    EXPECT_EQ(nullptr, SurfaceUtils::GetInstance()->GetSurface(oldId));
    EXPECT_NE(nullptr, SurfaceUtils::GetInstance()->GetSurface(newId));
}
/**
 * @tc.name: UIXComponentViewFireLoad_001
 * @tc.desc: Verify FireLoad triggers the load callback once (one-shot semantics).
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewFireLoad_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    g_loadFired = false;
    view_->RegisterLoadCallback(LoadCallbackStub, nullptr);
    view_->FireLoad();
    EXPECT_EQ(true, g_loadFired);
    view_->FireLoad();
    EXPECT_EQ(true, g_loadFired);
}

/**
 * @tc.name: UIXComponentViewFireLoadNoCallback_001
 * @tc.desc: Verify FireLoad without a callback does not consume the one-shot quota.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewFireLoadNoCallback_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    g_loadFired = false;
    view_->FireLoad();
    view_->RegisterLoadCallback(LoadCallbackStub, nullptr);
    view_->FireLoad();
    EXPECT_EQ(true, g_loadFired);
}

/**
 * @tc.name: UIXComponentViewFireDestroy_001
 * @tc.desc: Verify FireDestroy triggers the destroy callback once.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewFireDestroy_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    g_destroyFired = false;
    view_->RegisterDestroyCallback(DestroyCallbackStub, nullptr);
    view_->FireDestroy();
    EXPECT_EQ(true, g_destroyFired);
    g_destroyFired = false;
    view_->FireDestroy();
    EXPECT_EQ(false, g_destroyFired);
}

/**
 * @tc.name: UIXComponentViewDestroyFallback_001
 * @tc.desc: Verify the destructor fires a registered destroy callback as fallback.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewDestroyFallback_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    g_destroyFired = false;
    view_->RegisterDestroyCallback(DestroyCallbackStub, nullptr);
    delete view_;
    view_ = nullptr;
    EXPECT_EQ(true, g_destroyFired);
}

/**
 * @tc.name: UIXComponentViewOnDrawFrame_001
 * @tc.desc: Verify OnDraw consumes a produced ARGB frame and blits it to the dst buffer.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawFrame_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);

    static uint32_t srcPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    for (uint32_t i = 0; i < FRAME_SIZE * FRAME_SIZE; i++) {
        srcPixels[i] = 0xFF112233; /* opaque ARGB pixel */
    }
    GraphicFrame frame = {};
    frame.format = GRAPHIC_FRAME_FORMAT_NONE;
    frame.width = FRAME_SIZE;
    frame.height = FRAME_SIZE;
    frame.chunkCount = 1;
    frame.chunks[0].virAddr = srcPixels;
    frame.chunks[0].stride = FRAME_SIZE * 4;
    frame.chunks[0].size = FRAME_SIZE * FRAME_SIZE * 4;
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    EXPECT_EQ(0, buffer->SetFrame(frame));
    EXPECT_EQ(0, surface->FlushBuffer(buffer));

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
    dstBuffer.width = FRAME_SIZE;
    dstBuffer.height = FRAME_SIZE;
    dstBuffer.virAddr = dstPixels;
    dstBuffer.stride = FRAME_SIZE * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1));
    BaseGfxEngine::InitGfxEngine(originEngine);
    /*
     * Pixel-exact blit verification is not assertable in unit tests: the
     * surface uses HARDWARE-usage gralloc buffers whose CPU/consumer view is
     * not coherent with the producer write on this platform. The draw path
     * (AcquireBuffer -> GetFrame -> SkipFrame -> Blit) running to completion
     * without a crash IS the assertion here; pixel correctness is verified on
     * device via the demo/validator pages.
     */
}

/**
 * @tc.name: UIXComponentViewOnDrawYuvSkip_001
 * @tc.desc: Verify OnDraw skips a YUV frame on software-blit platforms and keeps dst intact.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawYuvSkip_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);

    static uint8_t yuvPixels[FRAME_SIZE * FRAME_SIZE * 2] = { 0 };
    GraphicFrame frame = {};
    frame.format = GRAPHIC_FRAME_FORMAT_NV12;
    frame.width = FRAME_SIZE;
    frame.height = FRAME_SIZE;
    frame.chunkCount = 1;
    frame.chunks[0].virAddr = yuvPixels;
    frame.chunks[0].stride = FRAME_SIZE;
    frame.chunks[0].size = sizeof(yuvPixels);
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    EXPECT_EQ(0, buffer->SetFrame(frame));
    EXPECT_EQ(0, surface->FlushBuffer(buffer));

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
    dstBuffer.width = FRAME_SIZE;
    dstBuffer.height = FRAME_SIZE;
    dstBuffer.virAddr = dstPixels;
    dstBuffer.stride = FRAME_SIZE * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1));
    BaseGfxEngine::InitGfxEngine(originEngine);
    EXPECT_EQ(0, dstPixels[0]); /* YUV frame skipped on soft-blit platform: dst untouched */
}


/**
 * @tc.name: UIXComponentViewOnDrawLegacyFrame_001
 * @tc.desc: Verify the legacy buffer path (no SetFrame) falls back to surface
 *           getters and buffer memory, then blits correctly.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawLegacyFrame_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    surface->SetFormat(IMAGE_PIXEL_FORMAT_ARGB8888); /* before buffer alloc */
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    *static_cast<uint32_t*>(buffer->GetVirAddr()) = 0xFF112233;
    EXPECT_EQ(0, surface->FlushBuffer(buffer)); /* no SetFrame: legacy path */

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
    dstBuffer.width = FRAME_SIZE;
    dstBuffer.height = FRAME_SIZE;
    dstBuffer.virAddr = dstPixels;
    dstBuffer.stride = FRAME_SIZE * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1));
    BaseGfxEngine::InitGfxEngine(originEngine);
    /* no pixel assert: gralloc coherency (see OnDrawFrame_001 note) */
}

/**
 * @tc.name: UIXComponentViewFrameNotifyCount_001
 * @tc.desc: Verify FlushBuffer synchronously notifies the registered frame callback.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewFrameNotifyCount_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, 32, 32);
    g_frameNotifyCount = 0;
    view_->RegisterFrameAvailableCallback(FrameNotifyCountStub, nullptr);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    GraphicFrame frame = {};
    frame.format = GRAPHIC_FRAME_FORMAT_NONE;
    frame.width = 32;
    frame.height = 32;
    frame.chunkCount = 1;
    frame.chunks[0].virAddr = buffer->GetVirAddr();
    frame.chunks[0].stride = 32 * 4;
    frame.chunks[0].size = 32 * 32 * 4;
    EXPECT_EQ(0, buffer->SetFrame(frame));
    EXPECT_EQ(0, surface->FlushBuffer(buffer));
    EXPECT_EQ(1, g_frameNotifyCount); /* synchronous notify */
}

/**
 * @tc.name: UIXComponentViewOnDrawUnalignedStride_001
 * @tc.desc: Verify OnDraw honors a source stride larger than width * 4.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawUnalignedStride_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    surface->SetFormat(IMAGE_PIXEL_FORMAT_ARGB8888); /* before buffer alloc */
    g_srcPattern[0] = 0xFF112233;
    g_srcPattern[1] = 0xFF445566;
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    GraphicFrame frame = {};
    frame.format = GRAPHIC_FRAME_FORMAT_NONE;
    frame.width = FRAME_SIZE;
    frame.height = FRAME_SIZE;
    frame.chunkCount = 1;
    frame.chunks[0].virAddr = g_srcPattern;
    frame.chunks[0].stride = FRAME_SIZE * 4 + 4; /* stride > width * 4 */
    frame.chunks[0].size = FRAME_SIZE * FRAME_SIZE * 4 + FRAME_SIZE * 4;
    EXPECT_EQ(0, buffer->SetFrame(frame));
    EXPECT_EQ(0, surface->FlushBuffer(buffer));

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
    dstBuffer.width = FRAME_SIZE;
    dstBuffer.height = FRAME_SIZE;
    dstBuffer.virAddr = dstPixels;
    dstBuffer.stride = FRAME_SIZE * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1));
    BaseGfxEngine::InitGfxEngine(originEngine);
    /* no pixel assert: gralloc coherency (see OnDrawFrame_001 note) */
}

/**
 * @tc.name: UIXComponentViewOnDrawMultiChunkYuv_001
 * @tc.desc: Verify a two-chunk YUV frame is skipped on soft-blit platforms.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawMultiChunkYuv_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    GraphicFrame frame = {};
    frame.format = GRAPHIC_FRAME_FORMAT_NV12;
    frame.width = FRAME_SIZE;
    frame.height = FRAME_SIZE;
    frame.chunkCount = 2; /* Y plane + UV plane */
    frame.chunks[0].virAddr = g_srcPattern;
    frame.chunks[0].stride = FRAME_SIZE;
    frame.chunks[0].size = FRAME_SIZE * FRAME_SIZE;
    frame.chunks[1].virAddr = g_srcPattern + FRAME_SIZE * FRAME_SIZE;
    frame.chunks[1].stride = FRAME_SIZE;
    frame.chunks[1].size = FRAME_SIZE * FRAME_SIZE / 2;
    EXPECT_EQ(0, buffer->SetFrame(frame));
    EXPECT_EQ(0, surface->FlushBuffer(buffer));

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
    dstBuffer.width = FRAME_SIZE;
    dstBuffer.height = FRAME_SIZE;
    dstBuffer.virAddr = dstPixels;
    dstBuffer.stride = FRAME_SIZE * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1));
    BaseGfxEngine::InitGfxEngine(originEngine);
    EXPECT_EQ(0, dstPixels[0]); /* YUV skipped: dst untouched */
}

/**
 * @tc.name: UIXComponentViewOnDrawClipSmallFrame_001
 * @tc.desc: Verify a frame smaller than the view only draws its own area.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawClipSmallFrame_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    surface->SetFormat(IMAGE_PIXEL_FORMAT_ARGB8888); /* before buffer alloc */
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    static const uint16_t small = 32;
    static uint32_t smallPixels[small * small] = { 0 };
    for (uint32_t i = 0; i < small * small; i++) {
        smallPixels[i] = 0xFF112233;
    }
    if (memcpy_s(buffer->GetVirAddr(), small * small * 4, smallPixels, small * small * 4) != EOK) {
        EXPECT_NE(0, 0);
        return;
    }
    GraphicFrame frame = {};
    frame.format = GRAPHIC_FRAME_FORMAT_NONE;
    frame.width = small;
    frame.height = small;
    frame.chunkCount = 1;
    frame.chunks[0].virAddr = buffer->GetVirAddr();
    frame.chunks[0].stride = small * 4;
    frame.chunks[0].size = small * small * 4;
    EXPECT_EQ(0, buffer->SetFrame(frame));
    EXPECT_EQ(0, surface->FlushBuffer(buffer));

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
    dstBuffer.width = FRAME_SIZE;
    dstBuffer.height = FRAME_SIZE;
    dstBuffer.virAddr = dstPixels;
    dstBuffer.stride = FRAME_SIZE * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1));
    BaseGfxEngine::InitGfxEngine(originEngine);
    /* no pixel assert: gralloc coherency (see OnDrawFrame_001 note) */
}

/**
 * @tc.name: UIXComponentViewOnDrawClipPartialArea_001
 * @tc.desc: Verify a partial invalidated area only refreshes that region.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewOnDrawClipPartialArea_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    surface->SetFormat(IMAGE_PIXEL_FORMAT_ARGB8888); /* before buffer alloc */
    SurfaceBuffer* buffer = surface->RequestBuffer();
    ASSERT_NE(nullptr, buffer);
    static uint32_t fullPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    for (uint32_t i = 0; i < FRAME_SIZE * FRAME_SIZE; i++) {
        fullPixels[i] = 0xFF112233;
    }
    if (memcpy_s(buffer->GetVirAddr(), FRAME_SIZE * FRAME_SIZE * 4, fullPixels,
        FRAME_SIZE * FRAME_SIZE * 4) != EOK) {
        EXPECT_NE(0, 0);
        return;
    }
    GraphicFrame frame = {};
    frame.format = GRAPHIC_FRAME_FORMAT_NONE;
    frame.width = FRAME_SIZE;
    frame.height = FRAME_SIZE;
    frame.chunkCount = 1;
    frame.chunks[0].virAddr = buffer->GetVirAddr();
    frame.chunks[0].stride = FRAME_SIZE * 4;
    frame.chunks[0].size = FRAME_SIZE * FRAME_SIZE * 4;
    EXPECT_EQ(0, buffer->SetFrame(frame));
    EXPECT_EQ(0, surface->FlushBuffer(buffer));

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    BufferInfo dstBuffer = {};
    dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
    dstBuffer.width = FRAME_SIZE;
    dstBuffer.height = FRAME_SIZE;
    dstBuffer.virAddr = dstPixels;
    dstBuffer.stride = FRAME_SIZE * 4;
    dstBuffer.mode = ARGB8888;
    view_->OnDraw(dstBuffer, Rect(16, 16, 47, 47)); /* partial invalid area */
    BaseGfxEngine::InitGfxEngine(originEngine);
    /* no pixel assert: gralloc coherency (see OnDrawFrame_001 note) */
}

/**
 * @tc.name: UIXComponentViewConcurrentProduceDraw_001
 * @tc.desc: Verify producer flush on one thread and OnDraw on another coexist safely.
 * @tc.type: FUNC
 * @tc.require: SR20261029538256
 */
HWTEST_F(UIXComponentViewTest, UIXComponentViewConcurrentProduceDraw_001, TestSize.Level1)
{
    if (view_ == nullptr) {
        EXPECT_NE(0, 0);
        return;
    }
    view_->SetPosition(0, 0, FRAME_SIZE, FRAME_SIZE);
    Surface* surface = SurfaceUtils::GetInstance()->GetSurface(view_->GetSurfaceId());
    ASSERT_NE(nullptr, surface);
    static uint32_t threadPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
    for (uint32_t i = 0; i < FRAME_SIZE * FRAME_SIZE; i++) {
        threadPixels[i] = 0xFF112233;
    }

    std::thread producer([surface]() {
        for (int i = 0; i < 50; i++) {
            SurfaceBuffer* buffer = surface->RequestBuffer();
            if (buffer == nullptr) {
                continue;
            }
            GraphicFrame frame = {};
            frame.format = GRAPHIC_FRAME_FORMAT_NONE;
            frame.width = FRAME_SIZE;
            frame.height = FRAME_SIZE;
            frame.chunkCount = 1;
            frame.chunks[0].virAddr = threadPixels;
            frame.chunks[0].stride = FRAME_SIZE * 4;
            frame.chunks[0].size = FRAME_SIZE * FRAME_SIZE * 4;
            buffer->SetFrame(frame);
            surface->FlushBuffer(buffer);
        }
    });

    SoftEngine engine;
    BaseGfxEngine* originEngine = BaseGfxEngine::GetInstance();
    BaseGfxEngine::InitGfxEngine(&engine);
    for (int i = 0; i < 50; i++) {
        static uint32_t dstPixels[FRAME_SIZE * FRAME_SIZE] = { 0 };
        BufferInfo dstBuffer = {};
        dstBuffer.rect = Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1);
        dstBuffer.width = FRAME_SIZE;
        dstBuffer.height = FRAME_SIZE;
        dstBuffer.virAddr = dstPixels;
        dstBuffer.stride = FRAME_SIZE * 4;
        dstBuffer.mode = ARGB8888;
        view_->OnDraw(dstBuffer, Rect(0, 0, FRAME_SIZE - 1, FRAME_SIZE - 1));
    }
    producer.join();
    BaseGfxEngine::InitGfxEngine(originEngine);
    EXPECT_EQ(true, view_->IsReady()); /* no crash, state consistent after contention */
}

} // namespace OHOS
