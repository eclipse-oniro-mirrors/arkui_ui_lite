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
 * @file oh_ui_media_capi.cpp
 * @brief Video component C API implementation.
 *
 * Uses the shared MEDIA state slot (oh_ui_capi_internal.h) to wrap UIVideo.
 *
 * Feature gates:
 * - ENABLE_VIDEO_COMPONENT (mirrors ui_lite_enable_video_component_config).
 * When a feature is off, the corresponding Create returns NULL / APIs return
 * OH_UI_ERR_INVALID_PARAM.
 */

#include "oh_ui_capi_internal.h"

#include "oh_ui_video.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

#include "securec.h"

/* ===== Video feature includes ===== */
#if defined(ENABLE_VIDEO_COMPONENT) && ENABLE_VIDEO_COMPONENT
#include "components/ui_video.h"
#endif

/* ===========================================================================
 * G-14: Video
 * ===========================================================================
 */

#if defined(ENABLE_VIDEO_COMPONENT) && ENABLE_VIDEO_COMPONENT

namespace {

/* Adapter: bridges UIVideo::VideoPlayerListener (C++) to the C
 * OH_UI_VideoEventListener (no userData, D ABI). */
class VideoEventAdapter : public OHOS::UIVideo::VideoPlayerListener {
public:
    explicit VideoEventAdapter(OH_UI_ViewHandle *handle) : handle_(handle) {}

    void SetListener(const OH_UI_VideoEventListener *listener)
    {
        if (listener == nullptr) {
            cb_ = OH_UI_VideoEventListener{};
        } else {
            cb_ = *listener;
        }
    }

    /* Detach: suppress all future dispatch (called from BeforeDelete). After
     * Detach the adapter never touches the handle, so late media callbacks
     * during player teardown cannot UAF the freed handle. */
    void Detach()
    {
        handle_ = nullptr;
        cb_ = OH_UI_VideoEventListener{};
    }

    void OnPlaybackComplete() override
    {
        if (handle_ != nullptr && cb_.onComplete != nullptr) {
            cb_.onComplete(handle_);
        }
    }

    void OnError(int32_t errorType, int32_t errorCode) override
    {
        if (handle_ != nullptr && cb_.onError != nullptr) {
            cb_.onError(handle_, errorType, errorCode);
        }
    }

private:
    OH_UI_ViewHandle *handle_;
    OH_UI_VideoEventListener cb_{};
};

class VideoMediaState : public OHOS::UiCapi::ViewState {
public:
    VideoMediaState(OH_UI_ViewHandle *handle, OHOS::UIVideo *video)
        : handle_(handle), video_(video) {}

    ~VideoMediaState() override
    {
        delete[] srcCopy_;
        delete adapter_;
    }

    /* Store a fresh deep copy of the source path (UIVideo::SetSrc borrows). */
    bool SetSrcCopy(const char *path)
    {
        if (path == nullptr) {
            return false;
        }
        size_t len = std::strlen(path);
        char *copy = new (std::nothrow) char[len + 1];
        if (copy == nullptr) {
            return false;
        }
        if (memcpy_s(copy, len + 1, path, len + 1) != EOK) {
            delete[] copy;
            return false;
        }
        if (srcCopy_ != nullptr) {
            delete[] srcCopy_;
        }
        srcCopy_ = copy;
        return true;
    }

    const char *SrcCopy() const { return srcCopy_; }

    /* Lazily create the adapter and register it on the UIVideo. */
    VideoEventAdapter *EnsureAdapter()
    {
        if (adapter_ == nullptr) {
            adapter_ = new (std::nothrow) VideoEventAdapter(handle_);
            if (adapter_ == nullptr) {
                return nullptr;
            }
            video_->SetVideoPlayerListener(adapter_);
        }
        return adapter_;
    }

    VideoEventAdapter *Adapter() { return adapter_; }
    OHOS::UIVideo *Video() { return video_; }

protected:
    void BeforeDelete() override
    {
        /* Suppress callbacks and detach from the UIVideo before the native
         * view is destroyed. The UIVideo destructor releases the player;
         * detaching here ensures no late callback reaches the adapter. */
        if (adapter_ != nullptr) {
            adapter_->Detach();
        }
        if (video_ != nullptr) {
            video_->SetVideoPlayerListener(nullptr);
        }
        handle_ = nullptr;
    }

private:
    OH_UI_ViewHandle *handle_;
    OHOS::UIVideo *video_;
    VideoEventAdapter *adapter_ = nullptr;
    char *srcCopy_ = nullptr;
};

static VideoMediaState *AsVideoState(OH_UI_ViewHandle *video)
{
    return static_cast<VideoMediaState *>(
        OHOS::UiCapi::GetState(video, OHOS::UiCapi::StateSlot::MEDIA));
}

static OHOS::UIVideo *AsVideo(OH_UI_ViewHandle *video)
{
    VideoMediaState *st = AsVideoState(video);
    return st != nullptr ? st->Video() : nullptr;
}

} /* namespace */

OH_UI_ViewHandle *OH_UI_Video_Create(void)
{
    OHOS::UIVideo *v = new (std::nothrow) OHOS::UIVideo();
    if (v == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *h = OHOS::UiCapi::AdoptView(v);
    if (h == nullptr) {
        return nullptr; /* AdoptView freed v on failure */
    }
    auto *state = new (std::nothrow) VideoMediaState(h, v);
    if (state == nullptr) {
        OH_UI_View_Delete(h);
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(h, OHOS::UiCapi::StateSlot::MEDIA, state)) {
        delete state;
        OH_UI_View_Delete(h);
        return nullptr;
    }
    return h;
}

OH_UI_ErrCode OH_UI_Video_SetSource(OH_UI_ViewHandle *video, const char *path)
{
    VideoMediaState *st = AsVideoState(video);
    if (st == nullptr || path == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (!st->SetSrcCopy(path)) {
        return OH_UI_ERR_NO_MEMORY;
    }
    OHOS::UIVideo *v = st->Video();
    VideoEventAdapter *adapter = st->Adapter();
    // Prepare creates the native listener after it succeeds. Report source
    // failures here so a registered listener also sees synchronous errors.
    v->SetVideoPlayerListener(nullptr);
    bool ready = v->SetSrc(st->SrcCopy()) && v->Prepare();
    v->SetVideoPlayerListener(adapter);
    if (!ready) {
        if (adapter != nullptr) {
            adapter->OnError(OHOS::Media::PlayerCallback::PLAYER_ERROR_UNKNOWN, OH_UI_ERR_INVALID_PARAM);
        }
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Video_Play(OH_UI_ViewHandle *video)
{
    OHOS::UIVideo *v = AsVideo(video);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return v->Play() ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_Pause(OH_UI_ViewHandle *video)
{
    OHOS::UIVideo *v = AsVideo(video);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return v->Pause() ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_Stop(OH_UI_ViewHandle *video)
{
    OHOS::UIVideo *v = AsVideo(video);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return v->Stop() ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_GetCurrentTime(OH_UI_ViewHandle *video, int64 *ms)
{
    OHOS::UIVideo *v = AsVideo(video);
    if (v == nullptr || ms == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    int64_t time = 0;
    if (!v->GetCurrentTime(time)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *ms = static_cast<int64>(time);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Video_GetDuration(OH_UI_ViewHandle *video, int64 *ms)
{
    OHOS::UIVideo *v = AsVideo(video);
    if (v == nullptr || ms == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    int64_t dur = 0;
    if (!v->GetDuration(dur)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *ms = static_cast<int64>(dur);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Video_SetVolume(OH_UI_ViewHandle *video, float left, float right)
{
    OHOS::UIVideo *v = AsVideo(video);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Clamp to [0.0, 1.0]; return OK after clamping (plan recommendation). */
    if (left < 0.0f) {
        left = 0.0f;
    } else if (left > 1.0f) {
        left = 1.0f;
    }
    if (right < 0.0f) {
        right = 0.0f;
    } else if (right > 1.0f) {
        right = 1.0f;
    }
    return v->SetVolume(left, right) ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_SetEventListener(OH_UI_ViewHandle *video, const OH_UI_VideoEventListener *listener)
{
    VideoMediaState *st = AsVideoState(video);
    if (st == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (listener == nullptr) {
        /* Clear: if no adapter was created, nothing to do. */
        if (st->Adapter() != nullptr) {
            st->Adapter()->SetListener(nullptr);
        }
        return OH_UI_ERR_OK;
    }
    VideoEventAdapter *adapter = st->EnsureAdapter();
    if (adapter == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    adapter->SetListener(listener);
    return OH_UI_ERR_OK;
}

#else /* !ENABLE_VIDEO_COMPONENT */

OH_UI_ViewHandle *OH_UI_Video_Create(void)
{
    return nullptr;
}

OH_UI_ErrCode OH_UI_Video_SetSource(OH_UI_ViewHandle *video, const char *path)
{
    (void)video;
    (void)path;
    return OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_Play(OH_UI_ViewHandle *video)
{
    (void)video;
    return OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_Pause(OH_UI_ViewHandle *video)
{
    (void)video;
    return OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_Stop(OH_UI_ViewHandle *video)
{
    (void)video;
    return OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_GetCurrentTime(OH_UI_ViewHandle *video, int64 *ms)
{
    (void)video;
    (void)ms;
    return OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_GetDuration(OH_UI_ViewHandle *video, int64 *ms)
{
    (void)video;
    (void)ms;
    return OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_SetVolume(OH_UI_ViewHandle *video, float left, float right)
{
    (void)video;
    (void)left;
    (void)right;
    return OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Video_SetEventListener(OH_UI_ViewHandle *video, const OH_UI_VideoEventListener *listener)
{
    (void)video;
    (void)listener;
    return OH_UI_ERR_INVALID_PARAM;
}

#endif /* ENABLE_VIDEO_COMPONENT */
